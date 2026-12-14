#include "ps2_runtime.h"
#include "ps2_runtime_impl.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_probe_stats.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "host_services.h"
#include "iop_heap.h"
#include "raylib.h"
#include "rlgl.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight,
                        bool uploadPixels)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        // 只在 vsync tick 前进时采样，帧边界由命令流里的 Present 标记。
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    // 直接上屏时不需要 CPU 成品帧，只要保留 latch（推进呈现批次）。
    if (!uploadPixels)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    // 诊断：按 tick 导出真正上屏的 RGBA 帧（/tmp/ps2x_frame_<tick>.rgba），
    // 用来离线看清"用户眼里的画面"，避免只靠文字描述猜图层。
    {
        static const std::string s_frameDumpSpec = []()
        {
            const char *value = std::getenv("PS2X_FRAME_DUMP");
            return value != nullptr ? std::string(value) : std::string();
        }();
        bool dumpFrame = false;
        if (!s_frameDumpSpec.empty())
        {
            size_t start = 0u;
            for (;;)
            {
                const size_t comma = s_frameDumpSpec.find(',', start);
                const std::string item = s_frameDumpSpec.substr(
                    start, (comma == std::string::npos) ? std::string::npos : comma - start);
                if (!item.empty() &&
                    std::strtoull(item.c_str(), nullptr, 0) == currentTick)
                {
                    dumpFrame = true;
                }
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
        }
        if (dumpFrame && width != 0u && height != 0u)
        {
            char path[64];
            std::snprintf(path, sizeof(path), "/tmp/ps2x_frame_%llu.rgba",
                          static_cast<unsigned long long>(currentTick));
            std::ofstream out(path, std::ios::binary);
            if (out)
            {
                out.write(reinterpret_cast<const char *>(s_scratch.data()),
                          static_cast<std::streamsize>(s_scratch.size()));
            }
            std::cout << "[frame:dump] tick=" << currentTick << " " << width << "x" << height
                      << " bytes=" << s_scratch.size() << " -> " << path << std::endl;
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    {
        static uint32_t s_frameProbeCount = 0u;
        const bool shouldLog = (s_frameProbeCount < 8u) ||
                               (currentTick != 0u && (currentTick % 120u) == 0u);
        if (shouldLog)
        {
            uint64_t nonZeroBytes = 0u;
            uint32_t sumBytes = 0u;
            for (const uint8_t value : s_scratch)
            {
                if (value != 0u)
                {
                    ++nonZeroBytes;
                    sumBytes += value;
                }
            }
            RUNTIME_LOG("[frame:probe] idx=" << s_frameProbeCount
                                             << " tick=" << currentTick
                                             << " dfbp=" << displayFbp
                                             << " sfbp=" << sourceFbp
                                             << " size=" << width << "x" << height
                                             << " bytes=" << s_scratch.size()
                                             << " nonzero=" << nonZeroBytes
                                             << " sum=0x" << std::hex << sumBytes << std::dec
                                             << std::endl);
        }

        if (currentTick != 0u && (currentTick % 30u) == 0u &&
            !s_scratch.empty() && width != 0u && height != 0u)
        {
            static uint32_t s_frameDumpCount = 0u;
            if (s_frameDumpCount < 60u)
            {
                Image dumpImage{};
                dumpImage.data = s_scratch.data();
                dumpImage.width = static_cast<int>(width);
                dumpImage.height = static_cast<int>(height);
                dumpImage.mipmaps = 1;
                dumpImage.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                const std::string dumpPath = "/tmp/ps2x_frame_" + std::to_string(currentTick) + ".png";
                ExportImage(dumpImage, dumpPath.c_str());
                RUNTIME_LOG("[frame:dump] tick=" << currentTick << " path=" << dumpPath << std::endl);
                ++s_frameDumpCount;
            }
        }

        ++s_frameProbeCount;
    }

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_gs = std::make_unique<GS>();
    m_vu0 = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU0);
    m_vu1 = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
    m_audioBackend = std::make_unique<PS2AudioBackend>();
    m_padBackend = std::make_unique<PSPadBackend>();
    m_romDevice = std::make_unique<PS2RomDevice>();
    m_vfs = std::make_unique<PS2Vfs>();

    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopHeap = std::make_unique<ps2x::iop::IopHeap>();
    m_hostServices = std::make_unique<ps2x::iop::HostServices>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_hostServices.reset();
        m_iopHeap.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend->stopAll();
        m_audioBackend->setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend->setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    (void)arguments;
    (void)argumentSize;
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_hostServices->loadModule(path);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    (void)arguments;
    (void)argumentSize;
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_hostServices->loadModuleBuffer(guestAddress);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_hostServices->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_hostServices->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_hostServices && m_hostServices->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_hostServices->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_hostServices->onSifTransfer(transfer);
}

void PS2Runtime::resetIop()
{
    m_hostServices->reset();
    m_iopHeap->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_hostServices->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopHeap ? m_iopHeap->allocate(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopHeap && m_iopHeap->free(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopHeap && m_iopHeap->read(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopHeap && m_iopHeap->write(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopHeap && m_iopHeap->zero(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopHeap && m_iopHeap->isRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs->init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs->processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1->state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1->state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1->execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   *m_gs, &m_memory, startPC, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1->state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1->state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1->state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1->state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1->resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  *m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1->state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1->state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0->reset();
    m_vu1->reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }

        // 路线 B / M0：记忆卡走宿主文件，不再经过 IOP 的 mc2man/sio2man。
        ps2_stubs::installMemoryCardSectorHooks(*this);
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        // ESC 用作 ○ 键别名，不要让 raylib 把它当退出键
        SetExitKey(KEY_NULL);
        InitAudioDevice();
        m_audioBackend->setAudioReady(IsAudioDeviceReady());
#endif
        // 宿主呈现帧率只影响画面刷新，不再作为游戏节拍源（VBlank 已按真实时间推进）。
        // PS2X_HOST_FPS 可覆盖，用于压测“只掉帧不减速”。
        {
            const char *fpsEnv = std::getenv("PS2X_HOST_FPS");
            const long parsed = (fpsEnv != nullptr) ? std::strtol(fpsEnv, nullptr, 10) : 0;
            SetTargetFPS((parsed >= 1 && parsed <= 240) ? static_cast<int>(parsed) : 60);
        }
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice->configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_hostServices->reset();
    m_iopHeap->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

std::string PS2Runtime::recentDispatchTrace() const
{
    return formatDispatchHistory();
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    if (address == 0x193B20u || address == 0x198660u || address == 0x5202A0u ||
        address == 0x560800u || address == 0x560848u || address == 0x560B70u ||
        address == 0x560BE8u || address == 0x560C08u ||
        address == 0x560E00u || address == 0x55A810u)
    {
        static std::atomic<uint32_t> s_bootTraceCount{0u};
        if (s_bootTraceCount.fetch_add(1u, std::memory_order_relaxed) < 256u)
        {
            RUNTIME_LOG("[boot:trace] enter=0x" << std::hex << address
                                                << " sp=0x" << m_debugSp.load(std::memory_order_relaxed)
                                                << " ra=0x" << m_debugRa.load(std::memory_order_relaxed)
                                                << std::dec << std::endl);
        }
    }

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    // [PROBE] PS2X_STOP_ON_MISSING=1：一遇到缺失函数就请求停止。
    // 用它作为"内容断点"，替代靠估摸时间手动关窗。
    static const bool s_stopOnMissing = []()
    {
        const char *value = std::getenv("PS2X_STOP_ON_MISSING");
        return value != nullptr && value[0] == '1';
    }();

    if (policy == MissingFunctionPolicy::Stop || s_stopOnMissing)
    {
        // [PROBE] 停止前扫描主存里所有指向代码段的 4 字节值，落盘供批量补 entry_points。
        // 虚表是运行时构造的，静态扫不到；这里有 rdram 就能一次拿全。
        if (s_stopOnMissing && rdram != nullptr)
        {
            if (FILE *fp = std::fopen("/tmp/entry_scan.txt", "w"))
            {
                for (uint32_t off = 0u; off + 4u <= 0x2000000u; off += 4u)
                {
                    uint32_t value = 0u;
                    std::memcpy(&value, rdram + off, sizeof(value));
                    if (value >= 0x100000u && value < 0x7CFE00u)
                    {
                        std::fprintf(fp, "%08x\n", value);
                    }
                }
                std::fclose(fp);
                std::printf("[probe] entry scan written to /tmp/entry_scan.txt\n");
            }
        }
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    // [PROBE] PS2X_GS_TEX0PROBE=1：记录淡入层贴图路径上的调用边（源 pc → 目标 pc 与实参），用于定位
    //   sub_004F0ED0(a0,a1,a2,a3) 的 node+4（VRAM 字节地址/4）来源以及 0x4D7780/0x4F1B20/0x4F1C10 的调用者。
    if ((targetPc == 0x004F0ED0u || targetPc == 0x004D7780u || targetPc == 0x004F1B20u || targetPc == 0x004F1C10u) &&
        std::getenv("PS2X_GS_TEX0PROBE") != nullptr)
    {
        static std::atomic<uint32_t> s_callCounts[4]{};
        const int idx = (targetPc == 0x004F0ED0u) ? 0 : (targetPc == 0x004D7780u) ? 1 : (targetPc == 0x004F1B20u) ? 2 : 3;
        const uint32_t n = s_callCounts[idx].fetch_add(1u, std::memory_order_relaxed);
        if (n < 30u)
        {
            std::printf("[callprobe] n=%u src=0x%08x target=0x%08x ra=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x sp=0x%08x\n",
                        n, sourcePc, targetPc,
                        static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)),
                        static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0)),
                        static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0)),
                        static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0)),
                        static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0)),
                        static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0)));
            std::fflush(stdout);
        }
    }
    // [mvprobe] C-204：场地移动方向的两个角度（只读，PS2X_MOVE_PROBE=1 门控）
    //   0x1E0F78 调用前 f12=f21：相机偏航角（来自 [[0x7D0050]+4]+0x10 矩阵 + atan2）
    //   0x1E0F90 调用前 f12=f23：摇杆方向角（0x1B0460 -> atan2 变体）
    // 每类独立计数，前 12 次全打，之后每 25 次一条（避免与两跳交替采样混淆）。
    {
        static const bool mvProbeEnabled = std::getenv("PS2X_MOVE_PROBE") != nullptr;
        if (mvProbeEnabled)
        {
            if (sourcePc == 0x1E0F78u)
            {
                static uint32_t s_n21 = 0;
                if (s_n21 < 12u || (s_n21 % 25u) == 0u)
                {
                    const uint32_t mAddr = (GPR_U32(ctx, 29) + 0xC0u) & 0x01FFFFFFu;
                    float m[8];
                    std::memcpy(m, rdram + mAddr, sizeof(m));
                    RUNTIME_LOG("[mv] f21(camYaw)=" << ctx->f[12] << " n=" << s_n21
                                << " pre=" << m[0] << "," << m[1] << "," << m[2] << "," << m[3]
                                << "," << m[4] << "," << m[5] << "," << m[6] << "," << m[7] << std::endl);
                }
                ++s_n21;
            }
            else if (sourcePc == 0x1E0F90u)
            {
                static uint32_t s_n23 = 0;
                if (s_n23 < 12u || (s_n23 % 25u) == 0u)
                {
                    const uint32_t mAddr = (GPR_U32(ctx, 29) + 0xC0u) & 0x01FFFFFFu;
                    float m[8];
                    std::memcpy(m, rdram + mAddr, sizeof(m));
                    RUNTIME_LOG("[mv] f23(stick)=" << ctx->f[12] << " n=" << s_n23
                                << " post=" << m[0] << "," << m[1] << "," << m[2] << "," << m[3]
                                << "," << m[4] << "," << m[5] << "," << m[6] << "," << m[7] << std::endl);
                }
                ++s_n23;
            }
            else if (sourcePc == 0x1E0FA8u)
            {
                // 第二次 0x4C3DA0 之后的最终位移基（送给 0x1ADB80 的那块）
                static uint32_t s_nFin = 0;
                if (s_nFin < 12u || (s_nFin % 25u) == 0u)
                {
                    const uint32_t mAddr = (GPR_U32(ctx, 29) + 0xC0u) & 0x01FFFFFFu;
                    float m[8];
                    std::memcpy(m, rdram + mAddr, sizeof(m));
                    RUNTIME_LOG("[mv] basis(final)=" << m[0] << "," << m[1] << "," << m[2] << "," << m[3]
                                << "," << m[4] << "," << m[5] << "," << m[6] << "," << m[7]
                                << " yawSum=" << ctx->f[13] << " n=" << s_nFin << std::endl);
                    // 角色 unit 节点位置：[ctx+0x54] -> [+0x3C] -> [+0x10] -> +0x30(y/z=+0x34/+0x38)
                    auto rd32 = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
                    auto rdF = [&](uint32_t a) { float v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
                    const uint32_t unitData = rd32(GPR_U32(ctx, 17) + 0x54u);
                    const uint32_t node = rd32(rd32(unitData + 0x3Cu) + 0x10u);
                    if (unitData && node)
                    {
                        RUNTIME_LOG("[mv] pos=" << rdF(node + 0x30u) << "," << rdF(node + 0x34u) << "," << rdF(node + 0x38u)
                                    << " node=0x" << std::hex << node << std::dec << std::endl);
                    }
                }
                ++s_nFin;
            }
        }
    }
    // [hitprobe] C-209/C-210：场地地面/碰撞查询链是否被调用（只读，PS2X_HIT_PROBE=1 门控）
    //   判读：actor/upd4/colUpd 全 0 → 玩家更新没接碰撞；
    //         colQ/colEnt/colSet/tri 有计数 → 查询在跑，转查“返回无地面/结果未用”；
    //         hbn 全 0 → HBN 碰撞数据没装载；
    //         reg350>0 而 regFC0/reg870=0 → 槽位注册被 unit+0xD8 bit0x1000 拦住（C-210）。
    {
        static const bool hitProbeEnabled = std::getenv("PS2X_HIT_PROBE") != nullptr;
        if (hitProbeEnabled)
        {
            static uint32_t s_actor = 0, s_upd4 = 0, s_colUpd = 0, s_colQ = 0;
            static uint32_t s_colEnt = 0, s_colSet = 0, s_tri = 0;
            static uint32_t s_hbnA = 0, s_hbnB = 0, s_hbnC = 0;
            static uint32_t s_mvSet = 0, s_mvBasis = 0, s_mvSpd = 0, s_srcCol = 0;
            static uint32_t s_reg350 = 0, s_regFC0 = 0, s_reg590 = 0, s_regE70 = 0, s_reg870 = 0;
            static uint32_t s_colCb = 0, s_colTgt = 0, s_colF4 = 0, s_3184 = 0, s_3133 = 0, s_314c = 0, s_31d5 = 0;
            static uint32_t s_logTri = 0, s_logHbn = 0, s_logUpd = 0, s_logReg = 0, s_logFC0 = 0, s_log350 = 0, s_logJr = 0, s_dump = 0;
            switch (targetPc)
            {
            case 0x1CEB00u: ++s_actor;  break; // 场地 actor 更新（0x1CEE98 -> 0x317630）
            case 0x317630u: ++s_upd4;   break; // 碰撞管理器：更新 4 个碰撞源
            case 0x311380u: ++s_colUpd; break; // 单个碰撞源更新管线
            case 0x31E170u: ++s_colQ;   break; // -> 0x1EDBA0（命中查询起点）
            case 0x1EDBA0u: ++s_colEnt; break; // -> 0x1EE480 / 0x1EED30
            case 0x1EED30u: ++s_colSet; break; // -> 0x1E9020
            case 0x1E9020u: ++s_tri;    break; // 三角网场景查询主体
            case 0x1E6E50u: ++s_hbnA;   break; // HBN 加载（field/data）
            case 0x1E7430u: ++s_hbnB;   break; // HBN 装载
            case 0x1E7610u: ++s_hbnC;   break; // HBN 加载（field/pack）
            case 0x1E1730u: ++s_mvSet;   break; // 移动参数写入
            case 0x1ADB80u: ++s_mvBasis; break; // 位移基写入
            case 0x1AE060u: ++s_mvSpd;   break; // 动画速度写入
            case 0x317350u: ++s_reg350; break; // 单元碰撞装载入口（读 unit+0xD8 & 0x1000）
            case 0x316FC0u: ++s_regFC0; break; // 写 manager+i*0x74+0x11C 槽
            case 0x316590u: ++s_reg590; break; // 取碰撞源（0x317350 调）
            case 0x316E70u: ++s_regE70; break; // 另一条注册入口
            case 0x319870u: ++s_reg870; break; // 另一条注册入口（写 +0x11C）
            case 0x31D8C0u: ++s_colCb;  break; // 0x317630 内调
            case 0x31DCA0u: ++s_colTgt; break; // 0x317630 内调
            case 0x31F4C0u: ++s_colF4;  break; // 0x317630 内调
            case 0x3184B0u: ++s_3184;   break; // 0x317630 内：单元第 i 个碰撞条目是否存在
            case 0x313390u: ++s_3133;   break; // 0x317630 内：碰撞条目解算
            case 0x314C30u: ++s_314c;   break; // 0x317630 内：收尾
            case 0x31D5B0u: ++s_31d5;   break; // 创建 mgr+0x3F4 动态碰撞目标
            default: break;
            }
            if (sourcePc == 0x1CEE98u) ++s_srcCol;
            if (targetPc == 0x1E9020u && s_logTri < 6u)
            {
                RUNTIME_LOG("[hit] query" << s_logTri
                            << " a0=0x" << std::hex << GPR_U32(ctx, 4)
                            << " a1=0x" << GPR_U32(ctx, 5)
                            << " ra=0x" << sourcePc << std::dec << std::endl);
                ++s_logTri;
            }
            if (targetPc == 0x317630u && s_logUpd < 4u)
            {
                RUNTIME_LOG("[hit] upd4#" << s_logUpd << " mgr=0x" << std::hex << GPR_U32(ctx, 4)
                            << " ra=0x" << sourcePc << std::dec << std::endl);
                ++s_logUpd;
            }
            if (targetPc == 0x317350u && s_log350 < 6u)
            {
                auto rd16p = [&](uint32_t a) { uint16_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 2); return (uint32_t)v; };
                auto rd32p = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
                const uint32_t u = GPR_U32(ctx, 4);
                RUNTIME_LOG("[hit] reg350 unit=0x" << std::hex << u
                            << " d8=0x" << rd16p(u + 0xD8u)
                            << " d4=0x" << rd16p(u + 0xD4u)
                            << " d6=0x" << rd16p(u + 0xD6u)
                            << " uDC=0x" << rd32p(u + 0xDCu) << std::dec << std::endl);
                ++s_log350;
            }
            if (targetPc == 0x316FC0u && s_logFC0 < 8u)
            {
                auto rd32p = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
                const uint32_t m = GPR_U32(ctx, 5);
                const uint32_t d = rd32p(GPR_U32(ctx, 4) + 0xDCu);
                RUNTIME_LOG("[hit] regFC0 unit=0x" << std::hex << GPR_U32(ctx, 4)
                            << " mgr=0x" << m
                            << " uDC=0x" << d
                            << " uDC14=0x" << rd32p(d + 0x14u)
                            << " m3F4=0x" << rd32p(m + 0x3F4u)
                            << " mgr11C=0x" << rd32p(m + 0x11Cu) << std::dec << std::endl);
                ++s_logFC0;
            }
            if (sourcePc == 0x31716Cu && s_logJr < 4u)
            {
                auto rd32p = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
                RUNTIME_LOG("[hit] jr962078 tgt=0x" << std::hex << targetPc
                            << " heap=0x" << rd32p(0x7849F0u)
                            << " a0=0x" << GPR_U32(ctx, 4)
                            << " size=0x" << GPR_U32(ctx, 5) << std::dec << std::endl);
                ++s_logJr;
            }
            if (targetPc == 0x319870u && s_logReg < 6u)
            {
                auto rd32p = [&](uint32_t a) { uint32_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
                auto rd16p = [&](uint32_t a) { uint16_t v; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 2); return (uint32_t)v; };
                const uint32_t u = GPR_U32(ctx, 4);
                RUNTIME_LOG("[hit] reg870 unit=0x" << std::hex << u
                            << " d8=0x" << rd16p(u + 0xD8u)
                            << " uDC=0x" << rd32p(u + 0xDCu)
                            << " u1E8=0x" << rd32p(u + 0x1E8u)
                            << " u3F4=0x" << rd32p(u + 0x3F4u)
                            << " a1=0x" << GPR_U32(ctx, 5) << " ra=0x" << sourcePc << std::dec << std::endl);
                ++s_logReg;
            }
            if ((targetPc == 0x1E6E50u || targetPc == 0x1E7430u || targetPc == 0x1E7610u) && s_logHbn < 6u)
            {
                RUNTIME_LOG("[hit] hbnload tgt=0x" << std::hex << targetPc
                            << " a0=0x" << GPR_U32(ctx, 4)
                            << " a1=0x" << GPR_U32(ctx, 5)
                            << " ra=0x" << sourcePc << std::dec << std::endl);
                ++s_logHbn;
            }
            if ((++s_dump % 1000000u) == 0u)
            {
                RUNTIME_LOG("[hit] actor=" << s_actor << " upd4=" << s_upd4
                            << " colUpd=" << s_colUpd << " colQ=" << s_colQ
                            << " colEnt=" << s_colEnt << " colSet=" << s_colSet
                            << " tri=" << s_tri
                            << " hbn=" << s_hbnA << "/" << s_hbnB << "/" << s_hbnC
                            << " reg=" << s_reg350 << "/" << s_regFC0 << "/" << s_reg590
                            << "/" << s_regE70 << "/" << s_reg870
                            << " cb=" << s_colCb << "/" << s_colTgt << "/" << s_colF4
                            << " q=" << s_3184 << "/" << s_3133 << "/" << s_314c << "/" << s_31d5
                            << " mv=" << s_mvSet << "/" << s_mvBasis << "/" << s_mvSpd
                            << " srcCol=" << s_srcCol << std::endl);
            }
        }
    }
    // [mvprobe] 电影播放关键阶段调用计数（临时埋点）
    {
        static uint32_t s_seq = 0, s_dec = 0, s_pic = 0, s_init = 0, s_disp = 0;
        static uint32_t s_cbA = 0, s_cbB = 0, s_stream = 0;
        static uint32_t s_c80 = 0, s_c3a8 = 0, s_c0a8 = 0, s_gpic = 0, s_graw = 0;
        // 0x592880 内部逐调用点计数：定位 267 次执行停在 0x5928E0..0x592940 的哪一跳。
        static uint32_t s_j1 = 0, s_j2 = 0, s_j3 = 0, s_j4 = 0, s_j5 = 0, s_j6 = 0, s_j7 = 0;
        switch (sourcePc)
        {
        case 0x5928D8u: ++s_j1; break; // -> 0x592B38
        case 0x5928F4u: ++s_j2; break; // -> 0x592E40
        case 0x592904u: ++s_j3; break; // -> 0x593390
        case 0x59290Cu: ++s_j4; break; // -> 0x592EC8
        case 0x592914u: ++s_j5; break; // -> 0x59BFA8
        case 0x592928u: ++s_j6; break; // -> 0x563A10
        case 0x592940u: ++s_j7; break; // -> 0x595F90
        default: break;
        }
        switch (targetPc)
        {
        case 0x590408u: ++s_seq; break;
        case 0x592880u: ++s_dec; break;
        case 0x595F90u: ++s_pic; break;
        case 0x595838u: ++s_init; break;
        case 0x595A60u: ++s_cbA; break;
        case 0x595B68u: ++s_cbB; break;
        case 0x5623C0u: ++s_stream; break;
        // 解码链逐跳计数：0x595F90 -> 0x579C80 -> 0x5953A8 -> 0x5950A8 -> GetPicture
        case 0x579C80u: ++s_c80; break;
        case 0x5953A8u: ++s_c3a8; break;
        case 0x5950A8u: ++s_c0a8; break;
        case 0x501708u: ++s_gpic; break;
        case 0x501750u: ++s_graw; break;
        default: break;
        }
        if ((++s_disp % 3000000u) == 0u)
        {
            RUNTIME_LOG("[mvprobe] seq=" << s_seq << " dec=" << s_dec
                        << " pic=" << s_pic << " init=" << s_init
                        << " cbA=" << s_cbA << " cbB=" << s_cbB
                        << " stream=" << s_stream
                        << " c80=" << s_c80 << " c3a8=" << s_c3a8
                        << " c0a8=" << s_c0a8 << " gpic=" << s_gpic
                        << " graw=" << s_graw
                        << " j=" << s_j1 << "/" << s_j2 << "/" << s_j3 << "/"
                        << s_j4 << "/" << s_j5 << "/" << s_j6 << "/" << s_j7
                        << std::endl);
        }
    }
    // [sjtrace] "向流对象要数据"调用链探针（只读）
    // 0x553258(模块回调体) -> 0x554BA8 -> 0x554770 -> 0x5547C0 -> 0x5551D8
    //   -> 0x54BB38 -> 0x54BBD8 -> 0x54BC28 -> 0x54BC70 -> 0x54BCD8 -> 0x54BE30([rdreq])
    {
        static const uint32_t kSjTrace[] = {
            0x553258u, 0x554BA8u, 0x554770u, 0x5547C0u, 0x5551D8u,
            0x54BB38u, 0x54BBD8u, 0x54BC28u, 0x54BC70u, 0x54BCD8u,
            0x547BA0u, 0x562F88u, 0x547BF8u, 0x5491D8u, 0x57C3F0u, 0x55E7E8u, 0x554438u
        };
        constexpr unsigned kNSjTrace = sizeof(kSjTrace) / sizeof(kSjTrace[0]);
        for (unsigned i = 0; i < kNSjTrace; ++i)
        {
            if (targetPc != kSjTrace[i]) continue;
            static uint32_t s_cnt[kNSjTrace] = {0};
            const uint32_t n = s_cnt[i]++;
            if (n < 12u || (n % 4000u) == 0u)
            {
                RUNTIME_LOG("[sjtrace] f=0x" << std::hex << targetPc
                            << " n=" << std::dec << n
                            << " a0=0x" << std::hex << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0))
                            << " a1=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0))
                            << " a2=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0))
                            << " a3=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0))
                            << " ra=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0))
                            << std::endl);
            }
            break;
        }
    }
    // [mvst] 电影播放器流状态机 0x596910 入口探针（只读）
    if (targetPc == 0x596910u)
    {
        static uint32_t s_n = 0u;
        static uint32_t s_last48 = 0xFFFFFFFFu;
        ++s_n;
        const uint32_t objNow = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
        const uint32_t now48 = Load32(rdram, ctx, objNow + 0x48u);
        if (s_n <= 20u || now48 != s_last48 || (s_n % 200000u) == 0u)
        {
            s_last48 = now48;
            const uint32_t obj = objNow;
            const uint32_t a44 = Load32(rdram, ctx, obj + 0x44u);
            const uint32_t a48 = now48;
            const uint32_t a4c = Load32(rdram, ctx, obj + 0x4Cu);
            const uint32_t base = obj + 0x1F30u;
            const uint32_t c5w0 = Load32(rdram, ctx, base + 5u * 0x44u);
            const uint32_t c6w0 = Load32(rdram, ctx, base + 6u * 0x44u);
            const uint32_t c6w1 = Load32(rdram, ctx, base + 6u * 0x44u + 4u);
            const uint32_t c7w0 = Load32(rdram, ctx, base + 7u * 0x44u);
            const uint32_t c7w1 = Load32(rdram, ctx, base + 7u * 0x44u + 4u);
            RUNTIME_LOG("[mvst] n=" << std::dec << s_n
                        << " obj=0x" << std::hex << obj
                        << " s44=" << std::dec << a44
                        << " s48=" << a48
                        << " s4c=" << a4c
                        << " c5w0=" << c5w0
                        << " c6=" << c6w0 << "/" << c6w1
                        << " c7=" << c7w0 << "/" << c7w1
                        << std::endl);
        }
    }
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    RecompiledFunction targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    // [PROBE] TODO(remove) PS2X_VU0_PROBE=1：VU0 微程序启动次数（vcallms/vcallmsr/VIF0）。
    // 判读：3D 场景中若恒为 0，说明相机不走 VU0 微程序，只可能走 EE 侧 VU0 宏模式。
    static const bool vu0Probe = std::getenv("PS2X_VU0_PROBE") != nullptr;
    if (vu0Probe)
    {
        static std::atomic<uint64_t> s_runs{0};
        const uint64_t n = s_runs.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 8u || (n % 300u) == 0u)
        {
            RUNTIME_LOG("[vu0mp] n=" << n << " start=0x" << std::hex << (address & ~0x7u) << std::dec << std::endl);
        }
    }

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0->reset();
    copyVu0ContextToState(ctx, m_vu0->state());
    m_vu0->execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  *m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0->state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

// [slotwatch] 影片槽位数组写入监视基址；由 MPEG 侧首次调用时设置，0 = 关闭。
uint32_t g_ps2SlotWatchBase = 0u;

// [PROBE] PS2X_GS_TEX0PROBE=1：定位目标 TEX0（淡入 T8 512×512，tbp 0x2B00..0x3B00）由哪段 guest 代码写入。
// 流程：Store32/64 收到 DMAC/GIF MMIO 写（0x10008000..0x1000A100）时记录当前 guest ctx；gs_frontend 命中
// TEX0 时调 ps2Tex0ProbeNote 打印该 ctx 并在 RDRAM 里扫描该 64 位值所在 guest 地址，再把 g_ps2SlotWatchBase
// 挂到该地址附近，由现有 [slotwatch] 日志给出真正写入该包地址的 pc/ra。
static uint8_t *s_tex0ProbeRdram = nullptr;
static uint32_t s_tex0ProbeKickPc = 0u;
static uint32_t s_tex0ProbeKickRa = 0u;
static uint32_t s_tex0ProbeKickSp = 0u;
static uint32_t s_tex0ProbeKickA[4] = {0u, 0u, 0u, 0u};
static uint32_t s_tex0ProbeStoreAddr = 0u;
static uint32_t s_tex0ProbeStoreVal = 0u;
static uint32_t s_tex0ProbeKickHit = 0u;
static uint64_t s_tex0ProbeRaw = 0u;
static std::atomic<uint32_t> s_tex0ProbeHits{0u};
static uint32_t s_tex0ProbeGp = 0u;
static bool s_tex0ProbeBaseLocked = false;

static bool ps2Tex0ProbeEnabled()
{
    static const bool enabled = []()
    {
        const char *v = std::getenv("PS2X_GS_TEX0PROBE");
        if (v != nullptr && v[0] == '1')
        {
            // R195：固定监视 VRAM 分配记录表 [0x780CD4]（0x9b1300 起，12B/项），抓分配器写入者 pc/ra。
            g_ps2SlotWatchBase = 0x9b1300u;
            s_tex0ProbeBaseLocked = true;
            return true;
        }
        return false;
    }();
    return enabled;
}

static void ps2Tex0ProbeCaptureStore(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if (!ps2Tex0ProbeEnabled() || ctx == nullptr)
        return;
    if (vaddr < 0x10008000u || vaddr >= 0x1000A100u)
        return;
    s_tex0ProbeRdram = rdram;
    s_tex0ProbeGp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    s_tex0ProbeKickPc = static_cast<uint32_t>(ctx->pc);
    s_tex0ProbeKickRa = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    s_tex0ProbeKickSp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    s_tex0ProbeKickA[0] = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    s_tex0ProbeKickA[1] = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    s_tex0ProbeKickA[2] = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    s_tex0ProbeKickA[3] = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    s_tex0ProbeStoreAddr = vaddr;
    s_tex0ProbeStoreVal = value;
}

void ps2Tex0ProbeNote(uint64_t raw)
{
    if (!ps2Tex0ProbeEnabled())
        return;
    s_tex0ProbeRaw = raw;
    s_tex0ProbeKickHit = 1u;
    const uint32_t n = s_tex0ProbeHits.fetch_add(1u, std::memory_order_relaxed);
    if (n >= 40u)
        return;
    std::printf("[tex0pc] #%u store=0x%08x:%08x pc=0x%08x ra=0x%08x sp=0x%08x "
                "a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x raw=%016llx\n",
                n, s_tex0ProbeStoreAddr, s_tex0ProbeStoreVal, s_tex0ProbeKickPc, s_tex0ProbeKickRa,
                s_tex0ProbeKickSp, s_tex0ProbeKickA[0], s_tex0ProbeKickA[1], s_tex0ProbeKickA[2],
                s_tex0ProbeKickA[3], static_cast<unsigned long long>(raw));
    if (n == 0u && s_tex0ProbeRdram != nullptr)
    {
        const uint32_t gp = s_tex0ProbeGp;
        uint32_t k = 0u;
        if (gp >= 0x41a8u && gp - 0x41a8u + 4u <= PS2_RAM_SIZE)
            std::memcpy(&k, s_tex0ProbeRdram + (gp - 0x41a8u), 4u);
        std::printf("[tex0kdump] gp=0x%08x [gp-0x41a8]=0x%08x\n", gp, k);
        for (uint32_t off = 0x136e120u; off < 0x136e1c8u; off += 32u)
        {
            std::printf("[tex0kdump] %08x:", off);
            for (uint32_t i = 0u; i < 7u; ++i)
            {
                uint32_t w = 0u;
                std::memcpy(&w, s_tex0ProbeRdram + off + i * 4u, 4u);
                std::printf(" %08x", w);
            }
            std::printf("\n");
        }
        // [PROBE] R194：node+4 来源表（[0x780CC4] 索引、[0x780CD4] 表指针，每项 12B，s0 = [+4]+[+8]）
        auto rd32p = [&](uint32_t a) -> uint32_t
        {
            uint32_t w = 0u;
            const uint32_t p = a & 0x01FFFFFFu;
            if (p + 4u <= PS2_RAM_SIZE)
                std::memcpy(&w, s_tex0ProbeRdram + p, 4u);
            return w;
        };
        const uint32_t idx = rd32p(0x780CC4u);
        const uint32_t tbl = rd32p(0x780CD4u);
        std::printf("[tex0tbl] cc4=0x%08x cd4=0x%08x cd8=0x%08x cdc=0x%08x cec=0x%08x\n",
                    idx, tbl, rd32p(0x780CD8u), rd32p(0x780CDCu), rd32p(0x780CECu));
        if (tbl != 0u && idx != 0xFFFFFFFFu && idx < 64u)
        {
            for (uint32_t i = 0u; i <= idx && i < 16u; ++i)
            {
                const uint32_t e = tbl + i * 12u;
                std::printf("[tex0tbl] e[%u] +0=%08x +4=%08x +8=%08x\n", i, rd32p(e), rd32p(e + 4u), rd32p(e + 8u));
            }
        }
    }
    if (n < 4u && s_tex0ProbeRdram != nullptr)
    {
        uint32_t found = 0u;
        uint32_t foundHeap = 0u;
        uint32_t foundCount = 0u;
        for (uint32_t off = 0u; off + 8u <= PS2_RAM_SIZE; off += 4u)
        {
            uint64_t v = 0u;
            std::memcpy(&v, s_tex0ProbeRdram + off, 8u);
            if (v != raw)
                continue;
            ++foundCount;
            if (foundCount <= 4u)
            {
                uint64_t prev = 0u;
                uint64_t next = 0u;
                if (off >= 8u)
                    std::memcpy(&prev, s_tex0ProbeRdram + off - 8u, 8u);
                if (off + 16u <= PS2_RAM_SIZE)
                    std::memcpy(&next, s_tex0ProbeRdram + off + 8u, 8u);
                std::printf("[tex0pkt] guest=0x%08x prev64=%016llx next64=%016llx\n", off,
                            static_cast<unsigned long long>(prev), static_cast<unsigned long long>(next));
            }
            if (found == 0u)
                found = off;
            // 优先挂 heap 区（0x01000000..0x02000000）里的常驻缓冲/模板，它在后续帧会被重写。
            if (foundHeap == 0u && off >= 0x01000000u && off < 0x02000000u)
                foundHeap = off;
        }
        const uint32_t armAt = (foundHeap != 0u) ? foundHeap : found;
        if (armAt != 0u && !s_tex0ProbeBaseLocked)
        {
            const uint32_t newBase = (armAt > 0x40u) ? (armAt - 0x40u) : armAt;
            const bool changed = (newBase != g_ps2SlotWatchBase);
            g_ps2SlotWatchBase = newBase;
            std::printf("[tex0pkt] matches=%u armed slotwatch base=0x%08x%s\n", foundCount, newBase,
                        changed ? "" : " (same)");
        }
    }
    std::fflush(stdout);
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    ps2Tex0ProbeCaptureStore(rdram, ctx, vaddr, value);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    // [PROBE] PS2X_GS_TEX0PROBE=1（见 ps2Tex0ProbeNote 注释）
    static const bool s_tex0ProbeEnabled = []()
    {
        const char *v = std::getenv("PS2X_GS_TEX0PROBE");
        return v != nullptr && v[0] == '1';
    }();
    auto probeReg = [&](int gpr) -> uint32_t
    {
        return (ctx != nullptr) ? static_cast<uint32_t>(_mm_extract_epi32(ctx->r[gpr], 0)) : 0u;
    };
    const auto probeBeginKick = [&]()
    {
        if (!s_tex0ProbeEnabled)
            return;
        s_tex0ProbeKickPc = (ctx != nullptr) ? static_cast<uint32_t>(ctx->pc) : 0u;
        s_tex0ProbeKickRa = probeReg(31);
        s_tex0ProbeKickSp = probeReg(29);
        s_tex0ProbeKickA[0] = probeReg(4);
        s_tex0ProbeKickA[1] = probeReg(5);
        s_tex0ProbeKickA[2] = probeReg(6);
        s_tex0ProbeKickA[3] = probeReg(7);
        s_tex0ProbeStoreAddr = tadr;
        s_tex0ProbeKickHit = 0u;
        s_tex0ProbeRaw = 0u;
    };
    const auto probeEndKick = [&]()
    {
        if (!s_tex0ProbeEnabled || s_tex0ProbeKickHit == 0u)
            return;
        const uint64_t want = s_tex0ProbeRaw;
        const uint32_t phys = tadr & 0x1FFFFFFFu;
        if (rdram == nullptr || phys >= PS2_RAM_SIZE)
            return;
        const uint32_t avail = static_cast<uint32_t>(PS2_RAM_SIZE - phys);
        const uint32_t maxLen = (avail < 0x40000u) ? avail : 0x40000u;
        uint32_t foundGuest = 0u;
        for (uint32_t off = 0u; off + 8u <= maxLen; off += 4u)
        {
            uint64_t v = 0u;
            std::memcpy(&v, rdram + phys + off, 8u);
            if (v != want)
                continue;
            const uint32_t gaddr = tadr + off;
            uint64_t prev = 0u;
            uint64_t next = 0u;
            if (off >= 8u)
                std::memcpy(&prev, rdram + phys + off - 8u, 8u);
            if (off + 16u <= maxLen)
                std::memcpy(&next, rdram + phys + off + 8u, 8u);
            std::printf("[tex0pkt] guest=0x%08x (tadr+0x%x) prev64=%016llx next64=%016llx\n",
                        gaddr, off, static_cast<unsigned long long>(prev),
                        static_cast<unsigned long long>(next));
            if (foundGuest == 0u)
                foundGuest = gaddr;
        }
        if (foundGuest != 0u)
        {
            g_ps2SlotWatchBase = (foundGuest > 0x40u) ? (foundGuest - 0x40u) : foundGuest;
            std::printf("[tex0pkt] armed slotwatch base=0x%08x\n", g_ps2SlotWatchBase);
        }
        std::fflush(stdout);
    };

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    probeBeginKick();
    if (m_memory.tryProcessNativeGifImageUploadChain(*m_gs, tadr, chcr))
    {
        probeEndKick();
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(*m_gs, tadr, chcr))
    {
        probeEndKick();
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    probeEndKick();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkpointDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        {
            static auto s_lastSample = std::chrono::steady_clock::now();
            static uint64_t s_lastCycle = 0;
            const auto now = std::chrono::steady_clock::now();
            if (now - s_lastSample >= std::chrono::seconds(5))
            {
                s_lastSample = now;
                const auto snap = m_eeScheduler->snapshot();
                uint32_t runningPc = 0u;
                for (const EeThreadSnapshot &threadSnapshot : snap.threads)
                {
                    if (threadSnapshot.id == snap.runningThreadId)
                    {
                        runningPc = threadSnapshot.pc;
                        break;
                    }
                }
                RUNTIME_LOG("[ee:sample] cycle=" << snap.eeCycle
                                                 << " delta=" << (snap.eeCycle - s_lastCycle)
                                                 << " tick=" << m_eeScheduler->currentVSyncTick()
                                                 << " running=" << snap.runningThreadId
                                                 << " pc=0x" << std::hex << runningPc << std::dec
                                                 << " gifPkts=" << m_memory.gifCopyCount()
                                                 << " dma=" << m_memory.dmaStartCount()
                                                 << " vif=" << m_memory.vifWriteCount()
                                                 << " gsw=" << m_memory.gsWriteCount()
                                                 << std::endl);
                {
                    const uint8_t *ram = m_memory.getRDRAM();
                    if (ram)
                    {
                        const auto word = [ram](uint32_t address) -> uint32_t
                        {
                            uint32_t value = 0u;
                            std::memcpy(&value, ram + (address & PS2_RAM_MASK), sizeof(value));
                            return value;
                        };
                        const auto dump = [&](uint32_t base, uint32_t count, const char *tag)
                        {
                            std::ostringstream line;
                            line << "[ee:sample-" << tag << "] 0x" << std::hex << base;
                            for (uint32_t i = 0u; i < count; ++i)
                            {
                                line << " " << std::hex << word(base + i * 4u);
                            }
                            RUNTIME_LOG(line.str() << std::dec << std::endl);
                        };
                        dump(0x7AE760u, 16u, "job0");
                        dump(0x7AE7A0u, 16u, "job1");
                        dump(0x7AE7E0u, 16u, "job2");
                        dump(0x794F98u, 24u, "dev0");
                        dump(0x794FF8u, 24u, "dev1");
                        dump(0x795058u, 24u, "dev2");
                        dump(0x7950B8u, 24u, "dev3");
                        dump(0x7AE820u, 24u, "slot3");
                        dump(0x7AE728u, 12u, "vtab");
                        dump(0x7AE980u, 32u, "pkt");
                        RUNTIME_LOG("[ee:sample-pktptr] 0x7AD140=0x" << std::hex << word(0x7AD140u) << std::dec << std::endl);
                        {
                            uint32_t busy = 0u;
                            uint32_t firstBusy = 0xFFFFFFFFu;
                            for (uint32_t i = 0u; i < 256u; ++i)
                            {
                                if (word(0x7AE760u + i * 0x40u + 4u) != 0u)
                                {
                                    ++busy;
                                    if (firstBusy == 0xFFFFFFFFu)
                                        firstBusy = i;
                                }
                            }
                            RUNTIME_LOG("[ee:queue] busy=" << busy
                                        << " firstBusy=" << firstBusy
                                        << " flag0=0x" << std::hex << word(0x78A1B8u)
                                        << " flags=0x" << word(0x78A1C8u) << "," << word(0x78A1D8u)
                                        << "," << word(0x78A1E8u) << "," << word(0x78A1F8u)
                                        << "," << word(0x78A208u)
                                        << std::dec << std::endl);
                            {
                                std::ostringstream slots;
                                slots << "[ee:slots]";
                                uint32_t shown = 0u;
                                for (uint32_t i = 0u; i < 256u && shown < 8u; ++i)
                                {
                                    const uint32_t base = 0x7AE760u + i * 0x40u;
                                    if (word(base + 4u) == 0u)
                                        continue;
                                    slots << " #" << std::dec << i
                                          << ":st=" << word(base + 4u)
                                          << ",cur=0x" << std::hex << word(base + 0x10u)
                                          << ",buf=0x" << word(base + 0x1Cu)
                                          << ",off=0x" << word(base + 0x20u)
                                          << ",len=0x" << word(base + 0x24u)
                                          << ",f28=0x" << word(base + 0x28u)
                                          << ",f30=0x" << word(base + 0x30u)
                                          << ",f34=0x" << word(base + 0x34u);
                                    {
                                        const uint32_t buf = word(base + 0x1Cu);
                                        uint32_t bytes = 0u;
                                        for (uint32_t k = 0u; k < 64u; ++k)
                                        {
                                            if (word(buf + k) != 0u)
                                                ++bytes;
                                        }
                                        slots << ",nz64=" << std::dec << bytes;
                                    }
                                    ++shown;
                                }
                                RUNTIME_LOG(slots.str() << std::dec << std::endl);
                            }
                        }
                        dump(0x786500u, 24u, "hnd");
                        dump(0x7C8850u, 16u, "ring");
                        dump(0x786F00u, 16u, "stag");
                        dump(0x78A100u, 40u, "sjg0");
                        dump(0x78A1A0u, 24u, "sjg1");
                    }
                }
                for (const EeThreadSnapshot &threadSnapshot : snap.threads)
                {
                    RUNTIME_LOG("[ee:sample-t] id=" << threadSnapshot.id
                                                    << " st=" << static_cast<uint32_t>(threadSnapshot.status)
                                                    << " wait=" << static_cast<uint32_t>(threadSnapshot.waitReason)
                                                    << " waitId=" << threadSnapshot.waitId
                                                    << " pc=0x" << std::hex << threadSnapshot.pc
                                                    << " entry=0x" << threadSnapshot.entry << std::dec
                                                    << " v0=0x" << std::hex << threadSnapshot.gpr2
                                                    << " s1=0x" << threadSnapshot.gpr17 << std::dec
                                                    << std::endl);
                    // [PROBE] 主线程落在 0x5108D0-0x5108F4 等场循环时，打印循环变量与全局值。
                    if (threadSnapshot.pc >= 0x5108D0u && threadSnapshot.pc <= 0x5108F4u)
                    {
                        uint32_t tbl[2] = {0u, 0u};
                        if (const uint8_t *probeRam = m_memory.getRDRAM())
                        {
                            std::memcpy(tbl, probeRam + 0x78268Cu, sizeof(tbl));
                        }
                        RUNTIME_LOG("[ee:waitloop] id=" << threadSnapshot.id
                                                        << " pc=0x" << std::hex << threadSnapshot.pc
                                                        << " v0=0x" << threadSnapshot.gpr2
                                                        << " s1=0x" << threadSnapshot.gpr17
                                                        << " g268C=" << tbl[0] << "," << tbl[1]
                                                        << std::dec << std::endl);
                    }
                }
                s_lastCycle = snap.eeCycle;
            }
        }
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                uint32_t bootStructAddress = 0u;
                uint32_t bootMainFunction = 0u;
                {
                    const uint8_t *ramPointer = m_memory.getRDRAM();
                    auto readGuestWord = [ramPointer](uint32_t address, uint32_t &out) -> bool
                    {
                        if (!ramPointer || (address & 3u) != 0u)
                            return false;
                        std::memcpy(&out, ramPointer + (address & PS2_RAM_MASK), sizeof(out));
                        return true;
                    };
                    if (readGuestWord(0x7849F0u, bootStructAddress) && bootStructAddress != 0u)
                    {
                        (void)readGuestWord(bootStructAddress + 0x3Cu, bootMainFunction);
                    }
                }

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " boot=0x" << bootStructAddress
                                               << " main=0x" << bootMainFunction
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << " eeCycle=" << eeSnapshot.eeCycle
                                               << " running=" << eeSnapshot.runningThreadId
                                               << std::endl);

                for (const EeThreadSnapshot &threadSnapshot : eeSnapshot.threads)
                {
                    RUNTIME_LOG("[ee:thread] id=" << threadSnapshot.id
                                                  << " status=" << static_cast<uint32_t>(threadSnapshot.status)
                                                  << " wait=" << static_cast<uint32_t>(threadSnapshot.waitReason)
                                                  << " waitId=" << threadSnapshot.waitId
                                                  << " pc=0x" << std::hex << threadSnapshot.pc
                                                  << " entry=0x" << threadSnapshot.entry
                                                  << std::dec
                                                  << " prio=" << threadSnapshot.currentPriority
                                                  << " depth=" << threadSnapshot.invocationDepth
                                                  << " wakeups=" << threadSnapshot.wakeupCount
                                                  << std::endl);
                }

                for (const EeSemaphoreSnapshot &semaphoreSnapshot : eeSnapshot.semaphores)
                {
                    if (semaphoreSnapshot.waiters != 0u)
                    {
                        RUNTIME_LOG("[ee:sem] id=" << semaphoreSnapshot.id
                                                   << " count=" << semaphoreSnapshot.count
                                                   << " max=" << semaphoreSnapshot.maxCount
                                                   << " waiters=" << semaphoreSnapshot.waiters
                                                   << std::endl);
                    }
                }

                for (const EeEventFlagSnapshot &flagSnapshot : eeSnapshot.eventFlags)
                {
                    if (flagSnapshot.waiters != 0u)
                    {
                        RUNTIME_LOG("[ee:evflag] id=" << flagSnapshot.id
                                                      << " bits=0x" << std::hex << flagSnapshot.bits
                                                      << std::dec
                                                      << " waiters=" << flagSnapshot.waiters
                                                      << std::endl);
                    }
                }
            }
        });
        // 渲染线程先消费本帧命令（必须在 latch 之前，否则 GPU 渲染会落后一帧），
        // 之后再取 GL 成品视图；有 GL 帧时就不必再上传 CPU 成品帧。
        // [host-probe] 宿主循环分段计时：3D 里 flip/s 很低，需要知道时间花在哪一段。
        const auto hpStart = std::chrono::steady_clock::now();
        ExecuteGsGpuPendingCommands();
        const auto hpExec = std::chrono::steady_clock::now();

        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        GsGpuPresentView gpuView{};
        const bool hasGpuView = CopyGsGpuPresentedTexture(gpuView);
        const auto hpCopy = std::chrono::steady_clock::now();
        UploadFrame(frameTex, this, presentWidth, presentHeight, !hasGpuView);
        const auto hpUpload = std::chrono::steady_clock::now();
        // 只在切换显示源时打一行：正常情况下整局只有少数几次（视频/标题等阶段边界），
        // 如果这里每帧都在 gl/cpu 之间来回，就是闪烁。
        static bool lastGpuSource = false;
        if (hasGpuView != lastGpuSource)
        {
            lastGpuSource = hasGpuView;
            RUNTIME_LOG("[gpu:display] source=" << (hasGpuView ? "gl" : "cpu") << std::endl);
        }

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(
            std::max<uint32_t>(1u, hasGpuView ? static_cast<uint32_t>(gpuView.width) : presentWidth));
        const float srcHeight = static_cast<float>(
            std::max<uint32_t>(1u, hasGpuView ? static_cast<uint32_t>(gpuView.height) : presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        const float scale = std::min(screenWidth / srcWidth, screenHeight / srcHeight);
        const float dstWidth = srcWidth * scale;
        const float dstHeight = srcHeight * scale;
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        if (hasGpuView)
        {
            Texture2D gpuTexture{};
            gpuTexture.id = gpuView.textureId;
            gpuTexture.width = gpuView.textureWidth;
            gpuTexture.height = gpuView.textureHeight;
            gpuTexture.mipmaps = 1;
            gpuTexture.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            // [PROBE] 每 N 帧把"即将上屏的那张纹理"读回落图，
            // 用于确认窗口拿到的纹理内容与绘制参数是否与预期一致。
            // C-246：改为 env 可调（默认仍是每 30 帧、前 10 张），否则启动阶段的黑帧会把名额用光。
            {
                static int displayDumpCount = 0;
                static int displayFrameCounter = 0;
                static const int dumpEvery = []
                {
                    const char *v = std::getenv("PS2X_GS_DISPLAY_DUMP_EVERY");
                    return (v != nullptr && v[0] != '\0') ? std::atoi(v) : 30;
                }();
                static const int dumpLimit = []
                {
                    const char *v = std::getenv("PS2X_GS_DISPLAY_DUMP_LIMIT");
                    return (v != nullptr && v[0] != '\0') ? std::atoi(v) : 10;
                }();
                static const int dumpFrom = []
                {
                    const char *v = std::getenv("PS2X_GS_DISPLAY_DUMP_FROM");
                    return (v != nullptr && v[0] != '\0') ? std::atoi(v) : 0;
                }();
                ++displayFrameCounter;
                if (dumpEvery > 0 && displayDumpCount < dumpLimit &&
                    displayFrameCounter >= dumpFrom && (displayFrameCounter % dumpEvery) == 0)
                {
                    Image shot = LoadImageFromTexture(gpuTexture);
                    if (shot.data != nullptr)
                    {
                        // 上屏纹理必须是完全不透明（alpha=255），否则窗口合成会把画面
                        // 变暗甚至整块吃掉。这里把 alpha 范围一并打出来，一次运行即可确认。
                        int alphaMin = 255;
                        int alphaMax = 0;
                        if (shot.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
                        {
                            const auto *px = static_cast<const unsigned char *>(shot.data);
                            const size_t pixelTotal = static_cast<size_t>(shot.width) * static_cast<size_t>(shot.height);
                            for (size_t i = 0u; i < pixelTotal; ++i)
                            {
                                const int a = px[i * 4u + 3u];
                                alphaMin = std::min(alphaMin, a);
                                alphaMax = std::max(alphaMax, a);
                            }
                        }
                        char shotPath[96];
                        std::snprintf(shotPath, sizeof(shotPath), "/tmp/ps2x_display_%d_f%d.png",
                                      displayDumpCount, displayFrameCounter);
                        ExportImage(shot, shotPath);
                        UnloadImage(shot);
                        RUNTIME_LOG("[gpu:display] dump=" << shotPath
                                                          << " tex=" << gpuView.textureId
                                                          << " view=" << gpuView.x << "," << gpuView.y
                                                          << " " << gpuView.width << "x" << gpuView.height
                                                          << " dst=" << dstRect.x << "," << dstRect.y
                                                          << " " << dstRect.width << "x" << dstRect.height
                                                          << " alpha=" << alphaMin << "," << alphaMax
                                                          << std::endl);
                        ++displayDumpCount;
                    }
                }
            }
            const Rectangle gpuSrcRect{
                static_cast<float>(gpuView.x),
                static_cast<float>(gpuView.y),
                srcWidth,
                srcHeight};
            // 显示缓冲是不透明的：CPU 路径会把 alpha 归一成 255，这里直接关混合。
            rlDisableColorBlend();
            DrawTexturePro(gpuTexture, gpuSrcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            rlEnableColorBlend();
        }
        else
        {
            const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
            DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        }
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();

        {
            // [host-probe] 每 2 秒汇总一次宿主循环各段耗时（单位 ms，窗口 2 秒）。
            static auto hpReportStart = std::chrono::steady_clock::now();
            static uint64_t hpFrames = 0u;
            static uint64_t hpExecNs = 0u;
            static uint64_t hpCopyNs = 0u;
            static uint64_t hpUploadNs = 0u;
            static uint64_t hpDrawNs = 0u;
            static uint64_t hpFrameNs = 0u;
            const auto hpEnd = std::chrono::steady_clock::now();
            const auto toNs = [](auto delta)
            {
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(delta).count());
            };
            ++hpFrames;
            hpExecNs += toNs(hpExec - hpStart);
            hpCopyNs += toNs(hpCopy - hpExec);
            hpUploadNs += toNs(hpUpload - hpCopy);
            hpDrawNs += toNs(hpEnd - hpUpload);
            hpFrameNs += toNs(hpEnd - hpStart);
            if (hpEnd - hpReportStart >= std::chrono::milliseconds(2000))
            {
                std::fprintf(stderr,
                             "[host] fps=%.1f exec=%llums copy=%llums upload=%llums draw=%llums frame=%llums\n",
                             static_cast<double>(hpFrames) * 0.5,
                             (unsigned long long)(hpExecNs / 1000000ull),
                             (unsigned long long)(hpCopyNs / 1000000ull),
                             (unsigned long long)(hpUploadNs / 1000000ull),
                             (unsigned long long)(hpDrawNs / 1000000ull),
                             (unsigned long long)(hpFrameNs / 1000000ull));
                std::fflush(stderr);
                hpReportStart = hpEnd;
                hpFrames = 0u;
                hpExecNs = 0u;
                hpCopyNs = 0u;
                hpUploadNs = 0u;
                hpDrawNs = 0u;
                hpFrameNs = 0u;
            }
        }

        {
            // [M2 3D 诊断] 每 2 秒打印 VIF1/VU1 增量，用来判断 3D 管线断在哪一段：
            // 没有 VIF1 数据 / 有数据但没有 MSCAL / 有 MSCAL 但没产出 XGKICK / XGKICK 已提交。
            static auto d3ReportStart = std::chrono::steady_clock::now();
            static VIFProbeStats prevVif{};
            static VU1ProbeStats prevVu{};
            const auto d3Now = std::chrono::steady_clock::now();
            if (d3Now - d3ReportStart >= std::chrono::milliseconds(2000))
            {
                const VIFProbeStats vif = getVIFProbeStats();
                const VU1ProbeStats vu = getVU1ProbeStats();
                // [PROBE] PS2X_VU1_DUMPCODE=1：抓到第一个大微程序时把 16KB 微内存落盘，
                // 用于和 PCSX2 存档里的 vu1MicroMem.bin 逐条对比，判断 MPG 上传是否完整。
                if (vu.codePairs >= 1800u && m_memory.getVU1Code() != nullptr)
                {
                    static bool s_vu1CodeDumped = false;
                    static const bool s_dumpVu1Code = std::getenv("PS2X_VU1_DUMPCODE") != nullptr;
                    if (s_dumpVu1Code && !s_vu1CodeDumped)
                    {
                        if (FILE *fp = std::fopen("/tmp/ps2x_vu1code.bin", "wb"))
                        {
                            std::fwrite(m_memory.getVU1Code(), 1u, PS2_VU1_CODE_SIZE, fp);
                            std::fclose(fp);
                            s_vu1CodeDumped = true;
                            RUNTIME_LOG("[3d:code] dump=/tmp/ps2x_vu1code.bin pairs=" << vu.codePairs);
                        }
                    }
                }
                extern std::atomic<uint64_t> g_gsPacketCount;
                extern std::atomic<uint64_t> g_gsVertexCount;
                extern std::atomic<uint64_t> g_gsLastVertexZ;
                static uint64_t prevGsPkt = 0u;
                static uint64_t prevGsVtx = 0u;
                const uint64_t gsPkt = g_gsPacketCount.load();
                const uint64_t gsVtx = g_gsVertexCount.load();
                std::fprintf(stderr,
                             "[3d] vif1B=%llu mscal=%llu mscnt=%llu mpg=%llu/%lluB dirB=%llu unpack=%llu"
                             " | vuins=%llu maxCyc=%llu xg=%llu xgB=%llu xgBad=%llu resv=%llu stallD=%llu stallT=%llu budget=%llu"
                             " | code=%08x/%u pc=%u top=%u"
                             " | gsPkt=%llu gsVtx=%llu gsZ=%llu\n",
                             static_cast<unsigned long long>(vif.bytes - prevVif.bytes),
                             static_cast<unsigned long long>(vif.mscal - prevVif.mscal),
                             static_cast<unsigned long long>(vif.mscnt - prevVif.mscnt),
                             static_cast<unsigned long long>(vif.mpg - prevVif.mpg),
                             static_cast<unsigned long long>(vif.mpgBytes - prevVif.mpgBytes),
                             static_cast<unsigned long long>(vif.directBytes - prevVif.directBytes),
                             static_cast<unsigned long long>(vif.unpack - prevVif.unpack),
                             static_cast<unsigned long long>(vu.instructions - prevVu.instructions),
                             static_cast<unsigned long long>(vu.maxCyclesPerKick),
                             static_cast<unsigned long long>(vu.xgkicks - prevVu.xgkicks),
                             static_cast<unsigned long long>(vu.xgkickBytes - prevVu.xgkickBytes),
                             static_cast<unsigned long long>(vu.xgkickAborts - prevVu.xgkickAborts),
                             static_cast<unsigned long long>(vu.reservedHits),
                             static_cast<unsigned long long>(vu.stallD),
                             static_cast<unsigned long long>(vu.stallT),
                             static_cast<unsigned long long>(vu.budgetHits),
                             vu.codeHash,
                             vu.codePairs,
                             vu.lastKickPc,
                             vu.lastKickTop,
                             static_cast<unsigned long long>(gsPkt - prevGsPkt),
                             static_cast<unsigned long long>(gsVtx - prevGsVtx),
                             static_cast<unsigned long long>(g_gsLastVertexZ.load()));
                prevGsPkt = gsPkt;
                prevGsVtx = gsVtx;

                std::fflush(stderr);
                prevVif = vif;
                prevVu = vu;
                d3ReportStart = d3Now;
            }
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
