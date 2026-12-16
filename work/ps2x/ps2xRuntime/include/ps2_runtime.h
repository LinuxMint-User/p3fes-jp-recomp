#ifndef PS2_RUNTIME_H
#define PS2_RUNTIME_H

#include <cstring>
#include <cstdint>
#include <vector>
#include <string>
#include <string_view>
#include <functional>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX instructions
#include <smmintrin.h> // For SSE4.1 instructions
#endif
#include <atomic>
#include <array>
#include <mutex>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "ps2_context.h"
#include "ps2_log.h"
#include "runtime/ps2_address.h"
#include "runtime/ps2_memory.h" // PS2Memory 按值持有；同时提供 PS2_RAM_SIZE / PS2_RAM_MASK
#include "ps2x/iop/iop_types.h"

// 这些类型只以指针/引用出现在接口里；完整定义由 ps2_runtime_impl.h 提供给运行时内部。
class GS;
class VU1Interpreter;
class PS2AudioBackend;
class PSPadBackend;
class PS2RomDevice;
class PS2Vfs;

namespace ps2x::iop
{
    class HostServices;
    class IopHeap;
}

class PS2IopHostAdapter;
class PS2IopTransport;
class EeScheduler;
struct EeEvent;

// PS2Exception 与 R5900Context 定义已移到 ps2_context.h（见顶部 include）。

inline constexpr uint32_t PS2_PATH_WATCH_ADDR = 0x01EFFFA0u;
inline constexpr uint32_t PS2_PATH_WATCH_BYTES = 0x200u;

inline uint32_t ps2PathWatchPhysAddr()
{
    return PS2_PATH_WATCH_ADDR & PS2_RAM_MASK;
}

inline uint8_t ps2PathWatchExtractByteFromWrite(uint32_t writeAddr, uint32_t watchAddr, uint64_t valueLo, uint64_t valueHi)
{
    const uint32_t byteIndex = watchAddr - writeAddr;
    if (byteIndex < 8u)
    {
        return static_cast<uint8_t>((valueLo >> (byteIndex * 8u)) & 0xFFu);
    }
    return static_cast<uint8_t>((valueHi >> ((byteIndex - 8u) * 8u)) & 0xFFu);
}

// [slotwatch] 影片槽位数组写入监视基址（定义在 ps2_runtime.cpp；0 表示关闭）。
extern uint32_t g_ps2SlotWatchBase;

inline void ps2TraceGuestWrite(uint8_t *rdram,
                               uint32_t guestAddr,
                               uint32_t size,
                               uint64_t valueLo,
                               uint64_t valueHi,
                               const char *op,
                               const R5900Context *ctx)
{
    (void)rdram;
    (void)valueHi;
    // [slotwatch] 影片槽位数组的写入监视：由 MPEG 侧首次调用时设置基址（0 = 关闭）。
    if (g_ps2SlotWatchBase != 0u && guestAddr >= g_ps2SlotWatchBase &&
        guestAddr < g_ps2SlotWatchBase + 0x2A0u)
    {
        static std::atomic<uint32_t> s_slotHits{0u};
        if (s_slotHits.fetch_add(1u, std::memory_order_relaxed) < 4000u)
        {
            RUNTIME_LOG("[slotwatch] " << op
                                       << " addr=0x" << std::hex << guestAddr
                                       << " val=0x" << valueLo
                                       << " pc=0x" << (ctx != nullptr ? static_cast<uint32_t>(ctx->pc) : 0u)
                                       << " ra=0x" << (ctx != nullptr ? static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)) : 0u)
                                       << std::dec << std::endl);
        }
    }
    // [PROBE] C-306/C-311：按 BITBLTBUF 头值抓写入者（用户已同意改本头并全量重编）。
    // TODO(remove): C-306/C-311 一次性探针，判定后删除。
    // C-311：PS2X_GS_VALWATCH 现在直接是目标 BITBLTBUF 64 位值（0/空=关；旧值 "1" 仍映射到 cloud 0x00042c6000040000）。
    static const uint64_t s_valueWatchTarget = []() -> uint64_t
    {
        const char *env = std::getenv("PS2X_GS_VALWATCH");
        if (env == nullptr)
        {
            return 0ull;
        }
        if (env[0] == '1' && env[1] == '\0')
        {
            return 0x00042c6000040000ull;
        }
        return static_cast<uint64_t>(std::strtoull(env, nullptr, 0));
    }();
    if (s_valueWatchTarget != 0ull)
    {
        const uint32_t targetHigh32 = static_cast<uint32_t>(s_valueWatchTarget >> 32);
        const bool fullMatch = (valueLo == s_valueWatchTarget) || (valueHi == s_valueWatchTarget);
        const bool halfMatch = (targetHigh32 != 0u) &&
                               ((valueLo == targetHigh32) || ((valueLo >> 32) == targetHigh32) ||
                                (valueHi == targetHigh32) || ((valueHi >> 32) == targetHigh32));
        if (fullMatch || halfMatch)
        {
            static std::atomic<uint32_t> s_valueWatchHits{0u};
            const uint32_t n = s_valueWatchHits.fetch_add(1u, std::memory_order_relaxed);
            if (n < 64u)
            {
                RUNTIME_LOG("[valwatch] " << op
                                           << " addr=0x" << std::hex << guestAddr
                                           << " size=" << std::dec << size
                                           << " vlo=0x" << std::hex << valueLo
                                           << " vhi=0x" << valueHi
                                           << " pc=0x" << (ctx != nullptr ? static_cast<uint32_t>(ctx->pc) : 0u)
                                           << " ra=0x" << (ctx != nullptr ? static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)) : 0u)
                                           << std::dec << std::endl);
            }
        }
    }
    static uint32_t s_watchAddrs[4] = {0u, 0u, 0u, 0u};    static uint32_t s_watchCount = 0u;
    static std::atomic<uint32_t> s_watchHits{0u};
    static const bool s_watchEnabled = []()
    {
        const char *env = std::getenv("PS2X_WATCH");
        if (env == nullptr)
        {
            return false;
        }
        char buffer[256];
        std::strncpy(buffer, env, sizeof(buffer) - 1u);
        buffer[sizeof(buffer) - 1u] = '\0';
        char *cursor = buffer;
        while (cursor != nullptr && s_watchCount < 4u)
        {
            char *comma = std::strchr(cursor, ',');
            if (comma != nullptr)
            {
                *comma = '\0';
            }
            s_watchAddrs[s_watchCount++] = static_cast<uint32_t>(std::strtoul(cursor, nullptr, 0));
            cursor = (comma != nullptr) ? comma + 1 : nullptr;
        }
        return true;
    }();
    if (!s_watchEnabled)
    {
        return;
    }
    for (uint32_t i = 0u; i < s_watchCount; ++i)
    {
        const uint32_t watch = s_watchAddrs[i];
        if (guestAddr <= watch && watch < guestAddr + size)
        {
            const uint32_t n = s_watchHits.fetch_add(1u, std::memory_order_relaxed);
            if (n < 2000000u)
            {
                RUNTIME_LOG("[watch] " << op
                                       << " addr=0x" << std::hex << guestAddr
                                       << " val=0x" << valueLo
                                       << " pc=0x" << (ctx != nullptr ? static_cast<uint32_t>(ctx->pc) : 0u)
                                       << " ra=0x" << (ctx != nullptr ? static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)) : 0u)
                                       << std::dec << std::endl);
            }
            return;
        }
    }
}

inline void ps2TraceGuestRangeWrite(uint8_t *rdram,
                                    uint32_t guestAddr,
                                    uint32_t size,
                                    const char *op,
                                    const R5900Context *ctx)
{
    (void)rdram;
    (void)guestAddr;
    (void)size;
    (void)op;
    (void)ctx;
    // TODO we dont need this anymore so on next release it will be deleted
}

class PS2Runtime
{
public:
    struct IoPaths
    {
        std::filesystem::path elfPath;
        std::filesystem::path elfDirectory;
        std::filesystem::path hostRoot;
        std::filesystem::path cdRoot;
        std::filesystem::path mcRoot;
        std::filesystem::path cdImage;
    };

    PS2Runtime();
    ~PS2Runtime();

    bool initialize(const char *title = "PS2 Game");
    bool syncCoreSubsystems();
    bool loadELF(const std::string &elfPath);
    void run();

    [[nodiscard]] ps2x::iop::ModuleLoadResult loadIopModule(std::string_view path, const void *arguments = nullptr, uint32_t argumentSize = 0);
    [[nodiscard]] ps2x::iop::ModuleLoadResult loadIopModuleBuffer(uint32_t guestAddress, const void *arguments = nullptr, uint32_t argumentSize = 0);
    [[nodiscard]] bool stopIopModule(int32_t moduleId, int32_t *result = nullptr);
    [[nodiscard]] ps2x::iop::DebugSnapshot iopDebugSnapshot() const;
    [[nodiscard]] std::string recentDispatchTrace() const;
    uint32_t allocateIopMemory(uint32_t size, uint32_t alignment = 16u);
    bool freeIopMemory(uint32_t address);
    bool readIopMemory(uint32_t address, void *destination, size_t size) const;
    bool writeIopMemory(uint32_t address, const void *source, size_t size);
    bool zeroIopMemory(uint32_t address, size_t size);
    bool isIopMemoryRange(uint32_t address, size_t size) const;

    using DebugUiCallback = void (*)(PS2Runtime &runtime, void *userData);
    void setDebugUiCallbacks(DebugUiCallback initCallback,
                             DebugUiCallback drawCallback,
                             DebugUiCallback shutdownCallback,
                             void *userData);

    using RecompiledFunction = void (*)(uint8_t *, R5900Context *, PS2Runtime *);

    enum class GuestBranchKind
    {
        DirectJump,
        DirectCall,
        IndirectJump,
        IndirectCall,
        Return,
    };

    enum class MissingFunctionPolicy : uint32_t
    {
        // Strict mode for tests/CI: log the bad target and request the runtime to stop.
        Stop = 0,

        // Debug mode: log once, leave ctx->pc on the bad target, and let the caller unwind.
        ContinueToTarget = 1,

        // Debug mode: same as ContinueToTarget, but triggers a debugger break once on MSVC.
        BreakOnce = 2,

        // Escape hatch only: skip missing calls by returning to fallthrough (it can hide guest bugs)
        SkipCallDebug = 3,
    };

    bool replaceFunction(uint32_t address, RecompiledFunction func);
    // TODO remove this later need to update all tests
    bool registerFunction(uint32_t address, RecompiledFunction func);
    RecompiledFunction lookupFunction(uint32_t address);
    bool hasFunction(uint32_t address) const;
    bool dispatchGuestBranch(uint8_t *rdram,
                             R5900Context *ctx,
                             uint32_t targetPc,
                             uint32_t sourcePc,
                             uint32_t fallthroughPc,
                             GuestBranchKind kind,
                             const char *debugName);
    void reportMissingFunction(uint8_t *rdram,
                               R5900Context *ctx,
                               uint32_t targetPc,
                               uint32_t sourcePc,
                               GuestBranchKind kind,
                               const char *debugName);
    void setMissingFunctionPolicy(MissingFunctionPolicy policy);
    MissingFunctionPolicy missingFunctionPolicy() const;
    void resetMissingFunctionReportOnce();

    static const IoPaths &getIoPaths();
    static void setIoPaths(const IoPaths &paths);
    static void configureIoPathsFromElf(const std::string &elfPath);

    void SignalException(R5900Context *ctx, PS2Exception exception);

    void executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address);
    void vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address);

public:
    void handleSyscall(uint8_t *rdram, R5900Context *ctx);
    void handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId);
    void handleBreak(uint8_t *rdram, R5900Context *ctx);

    void handleTrap(uint8_t *rdram, R5900Context *ctx);
    void handleTLBR(uint8_t *rdram, R5900Context *ctx);
    void handleTLBWI(uint8_t *rdram, R5900Context *ctx);
    void handleTLBWR(uint8_t *rdram, R5900Context *ctx);
    void handleTLBP(uint8_t *rdram, R5900Context *ctx);
    void clearLLBit(R5900Context *ctx);
    void configureGuestHeap(uint32_t guestBase, uint32_t guestLimit = PS2_RAM_SIZE);
    uint32_t guestMalloc(uint32_t size, uint32_t alignment = 16u);
    uint32_t guestCalloc(uint32_t count, uint32_t size, uint32_t alignment = 16u);
    uint32_t guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment = 16u);
    void guestFree(uint32_t guestAddr);
    uint32_t guestHeapBase() const;
    uint32_t guestHeapEnd() const;
    uint32_t guestHeapLimit() const;
    uint32_t reserveAsyncCallbackStack(uint32_t size, uint32_t alignment = 16u);

    void drainCompletedDmacHandlers(uint8_t *rdram);

    void requestStop();
    bool isStopRequested() const;

    EeScheduler &eeScheduler();
    const EeScheduler &eeScheduler() const;
    void postEeEvent(EeEvent event);
    bool eeCheckpointDue(uint32_t cycles = 32u) noexcept;
    [[noreturn]] void eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc);

    struct EeExitHandlerRegistration
    {
        uint32_t function = 0;
        uint32_t argument = 0;
    };
    void addEeExitHandler(int threadId, uint32_t function, uint32_t argument);
    std::vector<EeExitHandlerRegistration> takeEeExitHandlers(int threadId);
    void removeEeExitHandlers(int threadId);
    bool findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const;
    void setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler);
    void initializeEeKernelState(uint8_t *rdram);

    uint8_t Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint16_t Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint32_t Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint64_t Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    __m128i Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);

    void Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value);
    void Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value);
    void Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value);
    void Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value);
    void Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value);
    void kickGifDmaChainFromMMIO(uint8_t *rdram,
                                 R5900Context *ctx,
                                 uint32_t dPcrValue,
                                 uint32_t dStatValue,
                                 uint32_t tadr,
                                 uint32_t chcr);

    static inline bool isSpecialAddress(uint32_t addr)
    {
        return Ps2IsSpecialAddress(addr);
    }

public:
    inline R5900Context &cpu() { return m_cpuContext; }
    inline const R5900Context &cpu() const { return m_cpuContext; }

    inline PS2Memory &memory() { return m_memory; }
    inline const PS2Memory &memory() const { return m_memory; }

    inline GS &gs() { return *m_gs; }
    inline const GS &gs() const { return *m_gs; }
    inline GifArbiter &gifArbiter() { return m_gifArbiter; }
    inline const GifArbiter &gifArbiter() const { return m_gifArbiter; }
    inline VU1Interpreter &vu0() { return *m_vu0; }
    inline const VU1Interpreter &vu0() const { return *m_vu0; }
    inline VU1Interpreter &vu1() { return *m_vu1; }
    inline const VU1Interpreter &vu1() const { return *m_vu1; }

    inline PS2AudioBackend &audioBackend() { return *m_audioBackend; }
    inline const PS2AudioBackend &audioBackend() const { return *m_audioBackend; }
    inline PSPadBackend &padBackend() { return *m_padBackend; }
    inline const PSPadBackend &padBackend() const { return *m_padBackend; }
    inline PS2RomDevice &romDevice() { return *m_romDevice; }
    inline const PS2RomDevice &romDevice() const { return *m_romDevice; }
    inline PS2Vfs &vfs() { return *m_vfs; }
    inline const PS2Vfs &vfs() const { return *m_vfs; }

    // 供 HLE 桩（如 sceSdRemote）按 SifCallRpc 的路径把命令转发给 IOP。
    [[nodiscard]] ps2x::iop::RpcResult forwardIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
    {
        return handleIopRpc(rdram, ctx, request);
    }

private:
    struct GuestHeapBlock
    {
        uint32_t addr = 0;
        uint32_t size = 0;
        bool free = true;
    };

    static uint32_t alignGuestHeapValue(uint32_t value, uint32_t alignment);
    static bool isGuestHeapAlignmentValid(uint32_t alignment);
    static uint32_t normalizeGuestHeapAlignment(uint32_t alignment);
    uint32_t clampGuestHeapBase(uint32_t guestBase) const;
    uint32_t clampGuestHeapLimit(uint32_t guestLimit) const;
    void resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit);
    void ensureGuestHeapInitializedLocked();
    int32_t findGuestHeapBlockIndexLocked(uint32_t guestAddr) const;
    uint32_t allocateGuestBlockLocked(uint32_t size, uint32_t alignment);
    void freeGuestBlockLocked(uint32_t guestAddr);
    void coalesceGuestHeapLocked();
    void HandleIntegerOverflow(R5900Context *ctx);

    [[nodiscard]] ps2x::iop::RpcAbi selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const;
    [[nodiscard]] bool canBindIopRpc(uint32_t sid) const noexcept;
    [[nodiscard]] ps2x::iop::RpcResult handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request);
    void notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer);
    void resetIop();

    friend class PS2IopTransport;
    friend class EeScheduler;

private:
    PS2Memory m_memory;
    GifArbiter m_gifArbiter;
    // 完整类型在 ps2_runtime_impl.h；指针成员避免把头文件的重依赖带进生成 TU。
    std::unique_ptr<GS> m_gs;
    std::unique_ptr<PS2IopHostAdapter> m_iopHost;
    std::unique_ptr<ps2x::iop::HostServices> m_hostServices;
    std::unique_ptr<ps2x::iop::IopHeap> m_iopHeap;
    std::unique_ptr<PS2AudioBackend> m_audioBackend;
    std::unique_ptr<PSPadBackend> m_padBackend;
    std::unique_ptr<PS2RomDevice> m_romDevice;
    std::unique_ptr<PS2Vfs> m_vfs;
    std::unique_ptr<VU1Interpreter> m_vu0;
    std::unique_ptr<VU1Interpreter> m_vu1;
    R5900Context m_cpuContext;
    std::unique_ptr<EeScheduler> m_eeScheduler;
    mutable std::mutex m_eeKernelStateMutex;
    std::unordered_map<int, std::vector<EeExitHandlerRegistration>> m_eeExitHandlers;
    std::unordered_map<uint32_t, uint32_t> m_eeSyscallOverrides;
    std::unordered_set<uint32_t> m_eeSyscallMirrorAddresses;
    mutable std::mutex m_guestHeapMutex;
    mutable std::mutex m_asyncCallbackStackMutex;
    std::vector<GuestHeapBlock> m_guestHeapBlocks;
    uint32_t m_guestHeapBase = 0x00100000u;
    uint32_t m_guestHeapEnd = 0x00100000u;
    uint32_t m_guestHeapLimit = PS2_RAM_SIZE;
    uint32_t m_guestHeapSuggestedBase = 0x00100000u;
    bool m_guestHeapConfigured = false;
    uint32_t m_asyncCallbackStackFloor = 0x01F00000u;
    uint32_t m_asyncCallbackStackTop = PS2_RAM_SIZE;

    std::atomic<uint32_t> m_missingFunctionPolicy{static_cast<uint32_t>(MissingFunctionPolicy::ContinueToTarget)};
    std::atomic<bool> m_missingFunctionReported{false};
    std::atomic<bool> m_stopRequested{false};
    DebugUiCallback m_debugUiInitCallback = nullptr;
    DebugUiCallback m_debugUiDrawCallback = nullptr;
    DebugUiCallback m_debugUiShutdownCallback = nullptr;
    void *m_debugUiUserData = nullptr;
    bool m_debugUiInitialized = false;

public:
    std::atomic<uint32_t> m_debugPc{0};
    std::atomic<uint32_t> m_debugRa{0};
    std::atomic<uint32_t> m_debugSp{0};
    std::atomic<uint32_t> m_debugGp{0};

private:
    struct LoadedModule
    {
        std::string name;
        uint32_t baseAddress;
        size_t size;
        bool active;
    };

    std::vector<LoadedModule> m_loadedModules;
    uint8_t *m_boundRdram = nullptr;
    uint8_t *m_boundGSVram = nullptr;
};

// Generated by ps2xRecomp in ps2xRuntime/src/runner/register_functions.cpp.
extern const uint32_t g_ps2RecompiledFunctionTableBase;
extern const uint32_t g_ps2RecompiledFunctionTableEnd;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];

#endif // PS2_RUNTIME_H
