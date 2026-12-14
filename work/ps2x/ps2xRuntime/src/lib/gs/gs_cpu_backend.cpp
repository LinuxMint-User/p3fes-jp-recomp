#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include "raylib.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace GSInternal;

namespace
{
    // [PROBE] 全屏图层用到的贴图基址（由 [fsq] 探针登记），用于精准 dump 解码结果。
    std::vector<uint32_t> &GsFullscreenLayerTbList()
    {
        static std::vector<uint32_t> list;
        return list;
    }

    // [PROBE] 每帧绘制统计：确认"同一帧是否同时往两个帧缓冲画"。
    struct GsFrameStats
    {
        uint64_t drawsFbp0 = 0u;
        uint64_t drawsFbp140 = 0u;
        uint64_t drawsOther = 0u;
        uint64_t fullscreenLayers = 0u;
        uint32_t lastFbp = 0xFFFFFFFFu;
    };

    GsFrameStats &GsFrameStatsRef()
    {
        static GsFrameStats stats;
        return stats;
    }

    // [PROBE] 定点像素合成追踪（只读）：PS2X_GS_TRACE="x,y;x,y" 打开，
    // 每隔若干帧把"该像素上每一次绘制的纹理采样 + 顶点色 + 输出色"按顺序打印出来，
    // 用于离线复算合成顺序，定位是"哪一层把画面盖花"。
    struct GsTracePoint
    {
        int x = 0;
        int y = 0;
    };

    const std::vector<GsTracePoint> &GsTracePoints()
    {
        static const std::vector<GsTracePoint> points = []
        {
            std::vector<GsTracePoint> result;
            const char *value = std::getenv("PS2X_GS_TRACE");
            if (value == nullptr || value[0] == '\0')
                return result;
            const std::string spec = value;
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t semi = spec.find(';', start);
                const std::string item = spec.substr(start, semi == std::string::npos ? std::string::npos : semi - start);
                const size_t comma = item.find(',');
                if (comma != std::string::npos)
                {
                    GsTracePoint point{};
                    point.x = std::atoi(item.substr(0, comma).c_str());
                    point.y = std::atoi(item.substr(comma + 1u).c_str());
                    result.push_back(point);
                }
                if (semi == std::string::npos)
                    break;
                start = semi + 1u;
            }
            return result;
        }();
        return points;
    }

    bool &GsTraceActive()
    {
        static bool active = false;
        return active;
    }

    uint64_t &GsPresentCount()
    {
        static uint64_t count = 0u;
        return count;
    }

    uint64_t &GsTraceLineBudget()
    {
        static uint64_t budget = 6000u;
        return budget;
    }

    inline bool isTracePixel(int x, int y)
    {
        if (!GsTraceActive() || GsTraceLineBudget() == 0u)
            return false;
        for (const GsTracePoint &p : GsTracePoints())
            if (p.x == x && p.y == y)
                return true;
        return false;
    }

    template <typename StateT>
    inline void traceSample(int x, int y, const StateT &state,
                            uint32_t tbp, uint8_t psm, int texW, int texH,
                            float u, float v, uint32_t texel,
                            uint8_t vr, uint8_t vg, uint8_t vb, uint8_t va,
                            uint8_t orr, uint8_t og, uint8_t ob, uint8_t oa)
    {
        if (!isTracePixel(x, y))
            return;
        --GsTraceLineBudget();
        const auto &ctx = state.context;
        std::printf("[tr] f=%llu px=(%d,%d) tbp=0x%04x psm=0x%02x tw=%d th=%d tbw=%u fbp=%u "
                    "cbp=0x%04x cpsm=0x%02x csm=%u csa=%u "
                    "uv=(%.2f,%.2f) tex=(%u,%u,%u,%u) vtx=(%u,%u,%u,%u) out=(%u,%u,%u,%u) "
                    "tme=%u abe=%u tcc=%u tfx=%u atst=0x%02x aref=%u fge=%u fog=%u alpha=0x%llx fix=%u\n",
                    (unsigned long long)GsPresentCount(), x, y, tbp, psm, texW, texH,
                    (unsigned)ctx.tex0.tbw, (unsigned)ctx.frame.fbp,
                    (unsigned)ctx.tex0.cbp, (unsigned)ctx.tex0.cpsm,
                    (unsigned)ctx.tex0.csm, (unsigned)ctx.tex0.csa,
                    u, v,
                    (unsigned)(texel & 0xFFu), (unsigned)((texel >> 8) & 0xFFu),
                    (unsigned)((texel >> 16) & 0xFFu), (unsigned)((texel >> 24) & 0xFFu),
                    (unsigned)vr, (unsigned)vg, (unsigned)vb, (unsigned)va,
                    (unsigned)orr, (unsigned)og, (unsigned)ob, (unsigned)oa,
                    (unsigned)state.prim.tme, (unsigned)state.prim.abe,
                    (unsigned)ctx.tex0.tcc, (unsigned)ctx.tex0.tfx,
                    (unsigned)(ctx.test & 0xFFu), (unsigned)((ctx.test >> 3) & 0xFFu),
                    (unsigned)state.prim.fge, (unsigned)va,
                    (unsigned long long)ctx.alpha,
                    (unsigned)((ctx.alpha >> 32) & 0xFFu));
        std::fflush(stdout);
    }

    // [PROBE] 每帧图元提交序号（Present 时清零），用于按区间二分屏蔽。
    uint64_t &GsFramePrimIndex()
    {
        static uint64_t index = 0u;
        return index;
    }

    // [PROBE] 抓取 3 帧的完整图层清单（第 0..330 个图元），用于离线定位乱画层。
    int &GsLayerCaptureFrames()
    {
        static int frames = 0;
        return frames;
    }

    // [EXPERIMENT] 定点抓取若干 vsync 的完整绘制列表（默认抓 5 个 tick）。
    bool shouldDumpDrawTick(uint64_t tick)
    {
        static const std::vector<uint64_t> ticks = []
        {
            std::vector<uint64_t> result;
            const char *value = std::getenv("PS2X_GS_DUMP_TICK");
            const std::string spec = (value != nullptr && value[0] != '\0') ? value : "560,800,900,950,1000,1050,1100,1200";
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!item.empty())
                    result.push_back(std::strtoull(item.c_str(), nullptr, 0));
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return result;
        }();
        return std::find(ticks.begin(), ticks.end(), tick) != ticks.end();
    }

    // [EXPERIMENT] PS2X_TEXCACHE=0 时绕过纹理页缓存（直接读 VRAM）。
    bool texturePageCacheEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_TEXCACHE");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [EXPERIMENT] PS2X_TEXDECODE=0 关闭纹理预解码缓存（回退到逐像素解码）。
    bool textureDecodeCacheEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_TEXDECODE");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [EXPERIMENT] PS2X_GS_POISON="addr:len[,addr:len]"：每帧把这些显存区间刷成 0xFF，
    // 用于二分"某块画面到底从显存哪里读数据"。
    void GsApplyPoison(uint8_t *vram, uint32_t size)
    {
        static const std::vector<std::pair<uint32_t, uint32_t>> ranges = []
        {
            std::vector<std::pair<uint32_t, uint32_t>> out;
            const char *value = std::getenv("PS2X_GS_POISON");
            if (value == nullptr || value[0] == '\0')
                return out;
            const std::string spec = value;
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                const size_t colon = item.find(':');
                if (colon != std::string::npos)
                {
                    const uint32_t addr = static_cast<uint32_t>(std::strtoul(item.substr(0, colon).c_str(), nullptr, 0));
                    const uint32_t len = static_cast<uint32_t>(std::strtoul(item.substr(colon + 1u).c_str(), nullptr, 0));
                    if (len > 0u)
                        out.emplace_back(addr & 0x3FFFFFu, len);
                }
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return out;
        }();
        if (ranges.empty() || vram == nullptr || size == 0u)
            return;
        for (const auto &r : ranges)
        {
            uint32_t offset = r.first % size;
            uint32_t remaining = r.second;
            while (remaining > 0u)
            {
                const uint32_t chunk = std::min<uint32_t>(remaining, size - offset);
                std::memset(vram + offset, 0xFF, chunk);
                remaining -= chunk;
                offset = 0u;
            }
        }
    }

    // [EXPERIMENT] PS2X_FBFAST=0 关闭帧缓冲算术寻址（回退到查表实现）。
    bool framebufferFastAddressEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_FBFAST");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [EXPERIMENT] PS2X_GS_PREFER=0：关闭"全屏贴图拷贝 → 首选显示源"的启发式
    // （这是模拟器自创的行为，硬件没有）。默认开启，保持原有表现。
    bool preferredDisplaySourceEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_GS_PREFER");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [EXPERIMENT] PS2X_GS_FBFALLBACK=0：关闭"显示缓冲全黑就换上下文里的帧缓冲"的回退。
    bool framebufferFallbackEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_GS_FBFALLBACK");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [EXPERIMENT] PS2X_GS_FIELD=0：关闭"按 vsync 奇偶猜场"的显示方式。
    bool fieldModeEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_GS_FIELD");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [EXPERIMENT] PS2X_GS_CLUTCACHE=0：关闭 CLUT 解析/展开缓存（每次都重新算）。
    bool clutCacheEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_GS_CLUTCACHE");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }();
        return enabled;
    }

    // [PROBE] PS2X_GS_TBPUSE=1：按帧统计每个被采样贴图（tbp + psm）被多少图元用到，
    // 每 60 帧打印一次。用途：找"由大量小图元拼出来的整屏图层"——
    // 这种层不会被 [fsq]（按整屏判定）识别，所以此前一直没出现在统计里。
    struct TbpUseEntry
    {
        uint32_t tbp = 0u;
        uint8_t psm = 0u;
        uint32_t count = 0u;
    };

    std::vector<TbpUseEntry> &TbpUseTable()
    {
        static std::vector<TbpUseEntry> table;
        return table;
    }

    bool tbpUseEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_GS_TBPUSE");
            return value != nullptr && value[0] == '1';
        }();
        return enabled;
    }

    void recordTbpUse(uint32_t tbp, uint8_t psm)
    {
        if (!tbpUseEnabled())
            return;
        std::vector<TbpUseEntry> &table = TbpUseTable();
        for (TbpUseEntry &entry : table)
        {
            if (entry.tbp == tbp && entry.psm == psm)
            {
                ++entry.count;
                return;
            }
        }
        table.push_back(TbpUseEntry{tbp, psm, 1u});
    }

    void dumpTbpUse()
    {
        if (!tbpUseEnabled())
            return;
        static uint64_t frames = 0u;
        if (++frames % 60ull != 0ull)
            return;

        std::vector<TbpUseEntry> &table = TbpUseTable();
        std::sort(table.begin(), table.end(), [](const TbpUseEntry &a, const TbpUseEntry &b)
                  { return a.count > b.count; });
        std::printf("[tbpuse] f=%llu unique=%zu:", (unsigned long long)GsPresentCount(), table.size());
        const size_t limit = std::min<size_t>(table.size(), 10u);
        for (size_t i = 0u; i < limit; ++i)
            std::printf(" %04x/psm%02x x%u", table[i].tbp, (unsigned)table[i].psm, table[i].count);
        std::printf("\n");
        std::fflush(stdout);
        table.clear();
    }

    // [EXPERIMENT] 启动时回显所有实验开关的实际取值。
    // 起因：曾出现过环境变量没传进进程、探针静默不打印，导致整轮实验白跑。
    void dumpExperimentEnv()
    {
        static bool dumped = false;
        if (dumped)
            return;
        dumped = true;

        struct EnvItem
        {
            const char *name;
            const char *fallback; // 变量未设置时代码实际采用的行为
        };
        static const EnvItem items[] = {
            {"PS2X_GS_PROBE", "off"},
            {"PS2X_GS_PAGEHASH", "off"},
            {"PS2X_GS_TRXCHK", "off"},
            {"PS2X_GS_TEXORDER", "off"},
            {"PS2X_GS_UPWATCH", "off"},
            {"PS2X_GS_TEX_REPLACE", "off"},
            {"PS2X_GS_TEX_REPLACE_MODE", "white"},
            {"PS2X_GS_POISON", "off"},
            {"PS2X_GS_SKIP_LAYER", "off"},
            {"PS2X_GS_DUMP_TICK", "default"},
            {"PS2X_GS_THREADS", "0"},
            {"PS2X_TEXCACHE", "on"},
            {"PS2X_TEXDECODE", "on"},
            {"PS2X_FBFAST", "on"},
            {"PS2X_GIF_NATIVE", "on"},
            {"PS2X_GS_PREFER", "on"},
            {"PS2X_GS_FBFALLBACK", "on"},
            {"PS2X_GS_FIELD", "on"},
            {"PS2X_GS_CLUTCACHE", "on"},
            {"PS2X_GS_FLUSHALWAYS", "off"},
            {"PS2X_GS_TBPUSE", "off"},
            {"PS2X_GS_UPBUF", "off"},
        };

        std::printf("[env] ---- 实验开关实际取值 ----\n");
        for (const EnvItem &item : items)
        {
            const char *value = std::getenv(item.name);
            if (value != nullptr && value[0] != '\0')
                std::printf("[env] %-26s = %s\n", item.name, value);
            else
                std::printf("[env] %-26s = (unset, default=%s)\n", item.name, item.fallback);
        }
        std::fflush(stdout);
    }

    // [EXPERIMENT] 行级并行光栅化线程池（默认关闭，PS2X_GS_THREADS=N 才启用）。
    // 注意：目前仍有竞态导致偶发崩溃，未达到可用状态；PSV 上最多 3 线程，
    // 因此优化重点放在单线程路径。
    // 同一图元内每个像素只被写一次，按行切分不改变任何像素结果，只改变执行顺序。
    class RasterPool
    {
    public:
        using RowFn = void (*)(void *, int, int);

        static RasterPool &Get()
        {
            static RasterPool instance;
            return instance;
        }

        int workers() const { return static_cast<int>(m_threads.size()); }

        template <typename Body>
        void Run(int yBegin, int yEnd, Body body)
        {
            struct Wrap
            {
                static void Call(void *p, int a, int b) { (*static_cast<Body *>(p))(a, b); }
            };
            Submit(&Wrap::Call, &body, yBegin, yEnd);
        }

        void Submit(RowFn fn, void *ctx, int yBegin, int yEnd)
        {
            const int total = yEnd - yBegin;
            if (m_threads.empty() || total < kMinRows)
            {
                fn(ctx, yBegin, yEnd);
                return;
            }

            const int parts = static_cast<int>(m_threads.size()) + 1;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_fn = fn;
                m_ctx = ctx;
                m_end = yEnd;
                m_chunk = std::max(1, (total + parts * 4 - 1) / (parts * 4));
                m_next.store(yBegin, std::memory_order_relaxed);
                m_busy.store(0, std::memory_order_relaxed);
                m_jobActive = true;
                ++m_generation;
            }
            m_cv.notify_all();

            DrainLocal(fn, ctx, m_chunk, m_end);

            // 等待"所有行都被取走"且"没有 worker 仍在写像素"。
            std::unique_lock<std::mutex> lock(m_mutex);
            m_doneCv.wait(lock, [this]
                          { return m_next.load(std::memory_order_acquire) >= m_end &&
                                   m_busy.load(std::memory_order_acquire) == 0; });
            // 关闸：此后才醒来的 worker 不允许再引用本轮的任务数据
            //（fn/ctx 指向调用方栈上的对象，提交返回后即失效）。
            m_jobActive = false;
        }

        ~RasterPool()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
                ++m_generation;
            }
            m_cv.notify_all();
            for (auto &t : m_threads)
                t.join();
        }

    private:
        static constexpr int kMinRows = 8;

        RasterPool()
        {
            // 默认关闭（0）；用 PS2X_GS_THREADS=N 打开。
            int count = 0;
            if (const char *value = std::getenv("PS2X_GS_THREADS"))
                count = std::atoi(value);
            count = std::max(0, std::min(count, 16));
            for (int i = 0; i < count; ++i)
                m_threads.emplace_back([this]
                                       { WorkerLoop(); });
        }

        void DrainLocal(RowFn fn, void *ctx, int chunk, int end)
        {
            for (;;)
            {
                const int start = m_next.fetch_add(chunk, std::memory_order_relaxed);
                if (start >= end)
                    break;
                fn(ctx, start, std::min(start + chunk, end));
            }
        }

        void WorkerLoop()
        {
            uint64_t seen = 0;
            for (;;)
            {
                RowFn fn = nullptr;
                void *ctx = nullptr;
                int chunk = 1;
                int end = 0;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_cv.wait(lock, [this, &seen]
                              { return m_stop || m_generation != seen; });
                    if (m_stop)
                        return;
                    seen = m_generation;
                    if (!m_jobActive)
                        continue; // 本轮已结束，任务数据可能已失效
                    fn = m_fn;
                    ctx = m_ctx;
                    chunk = m_chunk;
                    end = m_end;
                    m_busy.fetch_add(1, std::memory_order_relaxed);
                }
                DrainLocal(fn, ctx, chunk, end);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_busy.fetch_sub(1, std::memory_order_acq_rel) == 1)
                        m_doneCv.notify_all();
                }
            }
        }

        std::vector<std::thread> m_threads;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        std::condition_variable m_doneCv;
        bool m_stop = false;
        bool m_jobActive = false;
        uint64_t m_generation = 0;
        RowFn m_fn = nullptr;
        void *m_ctx = nullptr;
        int m_chunk = 1;
        int m_end = 0;
        std::atomic<int> m_next{0};
        std::atomic<int> m_busy{0};
    };

    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    // [EXPERIMENT] 光栅化像素量统计（仅 GS 线程写入）。
    uint64_t s_pixelCalls = 0u;
    uint64_t s_pixelsDrawn = 0u;
    uint64_t s_rasterIterations = 0u;
    // [EXPERIMENT] 预解码纹理因 wrap 越界而回退到 swizzle 路径的采样次数。
    std::atomic<uint64_t> s_decodedOob{0};

    // [EXPERIMENT] 按图元特性累计的 GS 提交耗时（纳秒）。
    struct GsProfileBuckets
    {
        uint64_t prims = 0u;
        uint64_t tex = 0u;
        uint64_t noTex = 0u;
        uint64_t abe = 0u;
        uint64_t fbmsk = 0u;
        uint64_t date = 0u;
        uint64_t zread = 0u;
        uint64_t fbRw = 0u;
        uint64_t sprite = 0u;
        uint64_t triangle = 0u;
        uint64_t other = 0u;
        uint64_t paletted = 0u;
        uint64_t linear = 0u;
    };

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        // alpha test 直接比较原始 8 位 alpha（0..255）与 AREF，不做任何缩放：
        // 0x80 = 1.0 只是显示混合的约定，alpha test 没有翻倍语义。
        const int alpha8 = static_cast<int>(alpha);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha8 < aref;
        case 3:
            return alpha8 <= aref;
        case 4:
            return alpha8 == aref;
        case 5:
            return alpha8 >= aref;
        case 6:
            return alpha8 > aref;
        case 7:
            return alpha8 != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    // [EXPERIMENT] 4 通道一次性插值：定长循环 + 无分支，便于编译器自动向量化
    //（x86 生成 SSE、ARM 生成 NEON，代码里不含任何平台相关指令）。
    // 每个通道的浮点表达式与原来的 lerpChannel 逐字相同，结果逐位一致。
    inline uint32_t lerpRgba(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, float fx, float fy)
    {
        const uint32_t taps[4] = {c00, c10, c01, c11};
        uint32_t result = 0u;
        for (int ch = 0; ch < 4; ++ch)
        {
            const int shift = ch * 8;
            const float v00 = static_cast<float>((taps[0] >> shift) & 0xFFu);
            const float v10 = static_cast<float>((taps[1] >> shift) & 0xFFu);
            const float v01 = static_cast<float>((taps[2] >> shift) & 0xFFu);
            const float v11 = static_cast<float>((taps[3] >> shift) & 0xFFu);
            const float top = v00 + (v10 - v00) * fx;
            const float bottom = v01 + (v11 - v01) * fx;
            const float value = top + (bottom - top) * fy;
            // 与 std::lround 逐位一致（通道值恒为非负）：截断后小数部分 >= 0.5 进位。
            int rounded = static_cast<int>(value);
            rounded += (value - static_cast<float>(rounded) >= 0.5f) ? 1 : 0;
            rounded = (rounded < 0) ? 0 : ((rounded > 255) ? 255 : rounded);
            result |= static_cast<uint32_t>(rounded) << shift;
        }
        return result;
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        const uint32_t magv = static_cast<uint32_t>((display64 >> 27) & 0x3u);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = (dh + 1u) / (magv + 1u);
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GsBackendCapabilities GSCpuBackend::Capabilities() const
{
    GsBackendCapabilities caps{};
    caps.name = "cpu";
    return caps;
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
    dumpExperimentEnv();
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_texturePageCache.Invalidate();
    InvalidateDecodedTextures();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_uploadPendingBytes = 0u;
    m_uploadBuffer.clear();
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    const auto submitStart = std::chrono::steady_clock::now();

    // [PROBE] 每帧绘制目标统计。
    {
        const uint32_t fbp = batch.state.context.frame.fbp;
        GsFrameStatsRef().lastFbp = fbp;
        if (fbp == 0u)
            ++GsFrameStatsRef().drawsFbp0;
        else if (fbp == 140u)
            ++GsFrameStatsRef().drawsFbp140;
        else
            ++GsFrameStatsRef().drawsOther;
    }

    // [PROBE] 大面积纹理图元诊断：打印纹理格式/地址，用于定位背景贴图错误。
    // PS2X_GS_PROBE=1 开启；只读，不影响渲染。
    {
        static const bool s_probe = []()
        {
            const char *value = std::getenv("PS2X_GS_PROBE");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        if (s_probe)
        {
            const auto &ctx = batch.state.context;
            const auto &tex = ctx.tex0;
            if (batch.state.prim.tme && tex.tw >= 8u && tex.th >= 8u)
            {
                static uint64_t s_probeCount = 0u;
                if ((s_probeCount++ % 60u) == 0u)
                {
                    std::printf("[gsprobe] n=%llu tbp=0x%04x tbw=%u tw=%u th=%u psm=0x%02x "
                                "cbp=0x%04x cpsm=0x%02x csa=%u tfx=%u tcc=%u "
                                "fbp=%u fbw=%u fpsm=%u test=0x%llx prim=%d tme=%d abe=%d verts=%u\n",
                                (unsigned long long)s_probeCount,
                                tex.tbp0, tex.tbw, tex.tw, tex.th, tex.psm,
                                tex.cbp, tex.cpsm, tex.csa, tex.tfx, tex.tcc,
                                ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm,
                                (unsigned long long)ctx.test,
                                (int)batch.state.prim.type, batch.state.prim.tme ? 1 : 0,
                                batch.state.prim.abe ? 1 : 0,
                                (unsigned)batch.vertexCount);
                    std::fflush(stdout);
                }
            }
            // [PROBE] 全屏图元（覆盖率 >70%）诊断：判断"整屏乱码遮罩"的来源。
            if (batch.vertexCount > 0u)
            {
                float minX = 1.0e9f, minY = 1.0e9f, maxX = -1.0e9f, maxY = -1.0e9f;
                float minS = 1.0e9f, minT = 1.0e9f, maxS = -1.0e9f, maxT = -1.0e9f;
                float minQ = 1.0e9f, maxQ = -1.0e9f;
                unsigned minU = 0xFFFFu, minV = 0xFFFFu, maxU = 0u, maxV = 0u;
                for (uint8_t i = 0u; i < batch.vertexCount; ++i)
                {
                    const GSVertex &vtx = batch.vertices[i];
                    minX = (vtx.x < minX) ? vtx.x : minX;
                    minY = (vtx.y < minY) ? vtx.y : minY;
                    maxX = (vtx.x > maxX) ? vtx.x : maxX;
                    maxY = (vtx.y > maxY) ? vtx.y : maxY;
                    minS = (vtx.s < minS) ? vtx.s : minS;
                    minT = (vtx.t < minT) ? vtx.t : minT;
                    maxS = (vtx.s > maxS) ? vtx.s : maxS;
                    maxT = (vtx.t > maxT) ? vtx.t : maxT;
                    minQ = (vtx.q < minQ) ? vtx.q : minQ;
                    maxQ = (vtx.q > maxQ) ? vtx.q : maxQ;
                    minU = (vtx.u < minU) ? vtx.u : minU;
                    minV = (vtx.v < minV) ? vtx.v : minV;
                    maxU = (vtx.u > maxU) ? vtx.u : maxU;
                    maxV = (vtx.v > maxV) ? vtx.v : maxV;
                }
                const float area = (maxX - minX) * (maxY - minY);
                // [PROBE] 跟踪指定贴图页的全部图元（不论面积），定位背景拼贴的真实来源。
                if (batch.state.context.tex0.tbp0 == 0x2bc0u)
                {
                    static int s_bgBudget = 30;
                    if (s_bgBudget > 0)
                    {
                        --s_bgBudget;
                        std::printf("[bg] pos=(%.0f,%.0f)-(%.0f,%.0f) area=%.0f st=(%.3f,%.3f)-(%.3f,%.3f) q=%.3f "
                                    "u=%u-%u v=%u-%u psm=0x%02x tw=%u th=%u verts=%u "
                                    "test=0x%08x atst=%u aref=%u abe=%u fba=%u tfx=%u tcc=%u "
                                    "vcol=(%u,%u,%u,%u) fbp=%u\n",
                                    minX, minY, maxX, maxY, area, minS, minT, maxS, maxT, minQ,
                                    minU, maxU, minV, maxV,
                                    batch.state.context.tex0.psm, batch.state.context.tex0.tw,
                                    batch.state.context.tex0.th, (unsigned)batch.vertexCount,
                                    batch.state.context.test,
                                    static_cast<unsigned>((batch.state.context.test >> 1u) & 0x7u),
                                    static_cast<unsigned>((batch.state.context.test >> 4u) & 0xFFu),
                                    batch.state.prim.abe ? 1 : 0, batch.state.prim.fix ? 1 : 0,
                                    batch.state.context.tex0.tfx, batch.state.context.tex0.tcc,
                                    (unsigned)batch.vertices[0].r, (unsigned)batch.vertices[0].g,
                                    (unsigned)batch.vertices[0].b, (unsigned)batch.vertices[0].a,
                                    batch.state.context.frame.fbp);
                        std::fflush(stdout);
                    }
                }
                if (area > 640.0f * 448.0f * 0.7f)
                {
                    // [EXPERIMENT] PS2X_GS_SKIP_FSQ=1：跳过所有全屏图元，用于判定"整屏遮罩"是否由这些层造成。
                    static const bool s_skipFullscreen = []()
                    {
                        const char *value = std::getenv("PS2X_GS_SKIP_FSQ");
                        return value != nullptr && value[0] != '\0' && value[0] != '0';
                    }();
                    if (s_skipFullscreen)
                        return;
                    static uint64_t s_fullscreenCount = 0u;
                    static const auto s_clockStart = std::chrono::steady_clock::now();
                    // 每层全屏图元（按 tbp+psm 去重）只打印一次，避免采样漏层。
                    static uint32_t s_reportedKeys[24] = {};
                    static unsigned s_reportedCount = 0u;
                    const uint32_t layerKey = (static_cast<uint32_t>(batch.state.context.tex0.tbp0) << 8) |
                                              batch.state.context.tex0.psm;
                    bool reported = false;
                    for (unsigned i = 0u; i < s_reportedCount; ++i)
                        if (s_reportedKeys[i] == layerKey)
                            reported = true;
                    ++s_fullscreenCount;
                    ++GsFrameStatsRef().fullscreenLayers;
                    if (!reported && s_reportedCount < 24u)
                    {
                        s_reportedKeys[s_reportedCount++] = layerKey;
                        if (std::find(GsFullscreenLayerTbList().begin(), GsFullscreenLayerTbList().end(),
                                      batch.state.context.tex0.tbp0) == GsFullscreenLayerTbList().end())
                            GsFullscreenLayerTbList().push_back(batch.state.context.tex0.tbp0);
                        std::printf("[fsq] ms=%lld n=%llu pos=(%.0f,%.0f)-(%.0f,%.0f) st=(%.3f,%.3f)-(%.3f,%.3f) "
                                    "uv=(%u,%u)-(%u,%u) q=%.4f-%.4f fst=%u "
                                    "tbp=0x%04x tbw=%u tw=%u th=%u psm=0x%02x tcc=%u tfx=%u "
                                    "fbp=%u abe=%u fba=%u test=0x%08x atst=%u aref=%u ztest=%u "
                                    "scissor=(%d,%d)-(%d,%d) alpha=0x%08llx asel=%u bsel=%u csel=%u dsel=%u fix=%u verts=%u\n",
                                    static_cast<long long>(
                                        std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - s_clockStart).count()),
                                    (unsigned long long)s_fullscreenCount,
                                    minX, minY, maxX, maxY, minS, minT, maxS, maxT,
                                    minU, minV, maxU, maxV, minQ, maxQ,
                                    batch.state.prim.fst ? 1u : 0u,
                                    batch.state.context.tex0.tbp0, batch.state.context.tex0.tbw,
                                    batch.state.context.tex0.tw, batch.state.context.tex0.th,
                                    batch.state.context.tex0.psm, batch.state.context.tex0.tcc,
                                    batch.state.context.tex0.tfx,
                                    batch.state.context.frame.fbp,
                                    batch.state.prim.abe ? 1 : 0, batch.state.prim.fix ? 1 : 0,
                                    batch.state.context.test,
                                    static_cast<unsigned>((batch.state.context.test >> 1u) & 0x7u),
                                    static_cast<unsigned>((batch.state.context.test >> 4u) & 0xFFu),
                                    static_cast<unsigned>((batch.state.context.test >> 17u) & 0x3u),
                                    static_cast<int>(batch.state.context.scissor.x0),
                                    static_cast<int>(batch.state.context.scissor.y0),
                                    static_cast<int>(batch.state.context.scissor.x1),
                                    static_cast<int>(batch.state.context.scissor.y1),
                                    (unsigned long long)batch.state.context.alpha,
                                    static_cast<unsigned>(batch.state.context.alpha & 0x3u),
                                    static_cast<unsigned>((batch.state.context.alpha >> 2u) & 0x3u),
                                    static_cast<unsigned>((batch.state.context.alpha >> 4u) & 0x3u),
                                    static_cast<unsigned>((batch.state.context.alpha >> 6u) & 0x3u),
                                    static_cast<unsigned>((batch.state.context.alpha >> 32u) & 0xFFu),
                                    (unsigned)batch.vertexCount);
                        std::fflush(stdout);
                    }
                }
                else if (area > 640.0f * 448.0f * 0.05f)
                {
                    // [PROBE] 中等面积图元（背景拼贴块）：看它们的几何与 UV 是否构成规则网格。
                    static int s_tileBudget = 40;
                    if (s_tileBudget > 0)
                    {
                        --s_tileBudget;
                        const GSVertex v0 = batch.vertices[0];
                        const GSVertex v1 = (batch.vertexCount > 1u) ? batch.vertices[1] : batch.vertices[0];
                        const GSVertex v2 = (batch.vertexCount > 2u) ? batch.vertices[2] : batch.vertices[0];
                        std::printf("[tile] pos=(%.0f,%.0f)-(%.0f,%.0f) st=(%.3f,%.3f)-(%.3f,%.3f) q=%.3f "
                                    "tbp=0x%04x tw=%u th=%u psm=0x%02x fbp=%u verts=%u"
                                    " v0=(%.3f,%.3f,%u,%u) v1=(%.3f,%.3f,%u,%u) v2=(%.3f,%.3f,%u,%u)\n",
                                    minX, minY, maxX, maxY, minS, minT, maxS, maxT, minQ,
                                    batch.state.context.tex0.tbp0, batch.state.context.tex0.tw,
                                    batch.state.context.tex0.th, batch.state.context.tex0.psm,
                                    batch.state.context.frame.fbp, (unsigned)batch.vertexCount,
                                    v0.s, v0.t, (unsigned)v0.u, (unsigned)v0.v,
                                    v1.s, v1.t, (unsigned)v1.u, (unsigned)v1.v,
                                    v2.s, v2.t, (unsigned)v2.u, (unsigned)v2.v);
                        std::fflush(stdout);
                    }
                }
            }
            // PSMT8/PSMT4 背景贴图的原始 VRAM dump（只读，最多 6 份）：
            // 用离线参考解码对比，判断是 VRAM 数据脏还是解码/采样错。
            if (batch.state.prim.tme && m_vram &&
                (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4) && tex.tw >= 8u && tex.th >= 8u)
            {
                static std::vector<uint32_t> s_dumpedTbp;
                bool dumped = false;
                for (uint32_t value : s_dumpedTbp)
                    if (value == tex.tbp0)
                        dumped = true;
                if (!dumped && s_dumpedTbp.size() < 6u)
                {
                    s_dumpedTbp.push_back(tex.tbp0);
                    char path[160];
                    std::snprintf(path, sizeof(path), "/tmp/ps2x_vram_tbp%04x_psm%02x.raw",
                                  tex.tbp0, tex.psm);
                    const uint32_t offset = tex.tbp0 * 256u;
                    const uint32_t size = 0x40000u;
                    if (offset + size <= m_vramSize)
                    {
                        FILE *f = std::fopen(path, "wb");
                        if (f != nullptr)
                        {
                            std::fwrite(m_vram + offset, 1, size, f);
                            std::fclose(f);
                            std::printf("[texraw] tbp=0x%04x psm=0x%02x tw=%u th=%u cbp=0x%04x path=%s\n",
                                        tex.tbp0, tex.psm, tex.tw, tex.th, tex.cbp, path);
                            std::fflush(stdout);
                        }
                    }
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_vram || batch.vertexCount == 0u)
            return;
        // [EXPERIMENT] PS2X_GS_SKIP_TBP=0x2bc0,0x2f40 ... ：按贴图页屏蔽图层，便于逐层定位。
        // 允许 "0x3800:0x14" 这种写法：只屏蔽该基址下指定 PSM 的图元（同一基址常被多种格式复用）。
        static const std::vector<std::pair<uint32_t, uint32_t>> s_skipTbp = []()
        {
            std::vector<std::pair<uint32_t, uint32_t>> list;
            const char *value = std::getenv("PS2X_GS_SKIP_TBP");
            if (value != nullptr)
            {
                const char *cursor = value;
                while (*cursor != '\0')
                {
                    char *end = nullptr;
                    const unsigned long tbp = std::strtoul(cursor, &end, 0);
                    if (end == cursor)
                        break;
                    uint32_t psm = 0xFFFFFFFFu;
                    cursor = end;
                    if (*cursor == ':')
                    {
                        ++cursor;
                        const unsigned long parsed = std::strtoul(cursor, &end, 0);
                        if (end != cursor)
                        {
                            psm = static_cast<uint32_t>(parsed);
                            cursor = end;
                        }
                    }
                    list.emplace_back(static_cast<uint32_t>(tbp), psm);
                    while (*cursor == ',' || *cursor == ' ' || *cursor == ':')
                        ++cursor;
                }
            }
            return list;
        }();
        for (const auto &entry : s_skipTbp)
        {
            if (entry.first == batch.state.context.tex0.tbp0 &&
                (entry.second == 0xFFFFFFFFu || entry.second == batch.state.context.tex0.psm))
                return;
        }
        // [EXPERIMENT] PS2X_GS_SKIP_ADDITIVE=1：跳过 ALPHA.B = 0 的加法图元（Cs*C + Cd）。
        static const bool s_skipAdditive = []()
        {
            const char *value = std::getenv("PS2X_GS_SKIP_ADDITIVE");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        if (s_skipAdditive && batch.state.prim.abe &&
            (((batch.state.context.alpha >> 2u) & 0x3u) == 2u))
            return;
        // [EXPERIMENT] PS2X_GS_SKIP_ZEROST=1：跳过纹理坐标全为 0 的 sprite 图元。
        // 这类图元在真机上只会采样单一纹素（几乎不可见），当前却整块覆盖背景。
        static const bool s_skipZeroSt = []()
        {
            const char *value = std::getenv("PS2X_GS_SKIP_ZEROST");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        if (s_skipZeroSt && batch.state.prim.tme && batch.vertexCount > 0u)
        {
            bool allZero = true;
            for (uint8_t i = 0u; i < batch.vertexCount; ++i)
            {
                const GSVertex &vtx = batch.vertices[i];
                if (vtx.s != 0.0f || vtx.t != 0.0f || vtx.u != 0u || vtx.v != 0u)
                {
                    allZero = false;
                    break;
                }
            }
            if (allZero)
                return;
        }
        // [EXPERIMENT] PS2X_GS_SKIP_IDS=lo-hi：按"每帧提交序号"区间屏蔽图元，用于二分定位乱画的图层。
        static const std::pair<uint64_t, uint64_t> s_skipIds = []()
        {
            std::pair<uint64_t, uint64_t> range{0u, 0u};
            const char *value = std::getenv("PS2X_GS_SKIP_IDS");
            if (value != nullptr)
            {
                char *end = nullptr;
                const unsigned long long lo = std::strtoull(value, &end, 10);
                unsigned long long hi = lo;
                if (end != nullptr && *end == '-')
                    hi = std::strtoull(end + 1, nullptr, 10);
                range = {static_cast<uint64_t>(lo), static_cast<uint64_t>(hi)};
            }
            return range;
        }();
        // [EXPERIMENT] PS2X_GS_ONLY_IDS=lo-hi：只绘制该区间内的图元，用于逐层观察单层内容。
        static const std::pair<uint64_t, uint64_t> s_onlyIds = []()
        {
            std::pair<uint64_t, uint64_t> range{0u, 0u};
            const char *value = std::getenv("PS2X_GS_ONLY_IDS");
            if (value != nullptr)
            {
                char *end = nullptr;
                const unsigned long long lo = std::strtoull(value, &end, 10);
                unsigned long long hi = lo;
                if (end != nullptr && *end == '-')
                    hi = std::strtoull(end + 1, nullptr, 10);
                range = {static_cast<uint64_t>(lo), static_cast<uint64_t>(hi)};
            }
            return range;
        }();
        if (s_onlyIds.second > s_onlyIds.first && (GsFramePrimIndex() < s_onlyIds.first || GsFramePrimIndex() >= s_onlyIds.second))
            return;
        const uint64_t primIndex = GsFramePrimIndex()++;
        // [EXPERIMENT] PS2X_GS_SKIP_LAYER=lo-hi：按"图层"屏蔽。
        // 这里定义一层 = 屏幕上 1 个矩形 = 连续 2 个三角形，和 PS 里的图层直觉一致。
        static const std::pair<uint64_t, uint64_t> s_skipLayers = []()
        {
            std::pair<uint64_t, uint64_t> range{0u, 0u};
            const char *value = std::getenv("PS2X_GS_SKIP_LAYER");
            if (value != nullptr)
            {
                char *end = nullptr;
                const unsigned long long lo = std::strtoull(value, &end, 10);
                unsigned long long hi = lo + 1ull;
                if (end != nullptr && *end == '-')
                    hi = std::strtoull(end + 1, nullptr, 10);
                range = {static_cast<uint64_t>(lo), static_cast<uint64_t>(hi)};
            }
            return range;
        }();
        if (s_skipLayers.second > s_skipLayers.first)
        {
            const uint64_t layer = primIndex >> 1;
            if (layer >= s_skipLayers.first && layer < s_skipLayers.second)
                return;
        }
        if (GsLayerCaptureFrames() > 0 && primIndex < 330u)
        {
            const auto &ctx = batch.state.context;
            float minX = 1.0e9f, minY = 1.0e9f, maxX = -1.0e9f, maxY = -1.0e9f;
            for (uint8_t i = 0u; i < batch.vertexCount; ++i)
            {
                minX = std::min(minX, batch.vertices[i].x);
                minY = std::min(minY, batch.vertices[i].y);
                maxX = std::max(maxX, batch.vertices[i].x);
                maxY = std::max(maxY, batch.vertices[i].y);
            }
            const GSVertex &v0 = batch.vertices[0];
            std::printf("[lay] i=%llu prim=%d v=%u pos=(%.0f,%.0f)-(%.0f,%.0f) tbp=0x%04x psm=0x%02x "
                        "tw=%u th=%u tbw=%u fst=%u tme=%d s=%.4f t=%.4f u=%u vv=%u q=%.3f fbp=%u"
                        " st0=(%.4f,%.4f,%.3f) st1=(%.4f,%.4f,%.3f) st2=(%.4f,%.4f,%.3f)"
                        " scissor=(%d,%d)-(%d,%d) ofx=%d ofy=%d xyoff=(%d,%d)\n",
                        (unsigned long long)primIndex, (int)batch.state.prim.type,
                        (unsigned)batch.vertexCount, minX, minY, maxX, maxY,
                        ctx.tex0.tbp0, ctx.tex0.psm, ctx.tex0.tw, ctx.tex0.th, ctx.tex0.tbw,
                        batch.state.prim.fst ? 1u : 0u, batch.state.prim.tme ? 1 : 0,
                        v0.s, v0.t, (unsigned)v0.u, (unsigned)v0.v, v0.q, ctx.frame.fbp,
                        v0.s, v0.t, v0.q,
                        (batch.vertexCount > 1u) ? batch.vertices[1].s : 0.0f,
                        (batch.vertexCount > 1u) ? batch.vertices[1].t : 0.0f,
                        (batch.vertexCount > 1u) ? batch.vertices[1].q : 0.0f,
                        (batch.vertexCount > 2u) ? batch.vertices[2].s : 0.0f,
                        (batch.vertexCount > 2u) ? batch.vertices[2].t : 0.0f,
                        (batch.vertexCount > 2u) ? batch.vertices[2].q : 0.0f,
                        static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.y0),
                        static_cast<int>(ctx.scissor.x1), static_cast<int>(ctx.scissor.y1),
                        static_cast<int>(ctx.xyoffset.ofx), static_cast<int>(ctx.xyoffset.ofy),
                        static_cast<int>(ctx.xyoffset.ofx >> 4), static_cast<int>(ctx.xyoffset.ofy >> 4));
            std::fflush(stdout);
        }
        if (s_skipIds.second > s_skipIds.first && primIndex >= s_skipIds.first && primIndex < s_skipIds.second)
            return;
        DrawPrimitive(batch);
    }

    // [EXPERIMENT] GS 光栅化耗时采样：每 2 秒报告一次占比。
    static auto s_lastReport = submitStart;
    static uint64_t s_accumNanos = 0u;
    static uint64_t s_accumSubmits = 0u;
    static uint64_t s_lastReads = 0u;
    static uint64_t s_lastMisses = 0u;
    static uint64_t s_lastPixelCalls = 0u;
    static uint64_t s_lastPixelsDrawn = 0u;
    static uint64_t s_lastRasterIterations = 0u;
    static uint64_t s_lastDecodedOob = 0u;
    static GsProfileBuckets s_profile{};
    static GsProfileBuckets s_lastProfile{};
    const uint64_t submitNanos = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - submitStart).count());
    s_accumNanos += submitNanos;
    ++s_accumSubmits;

    // [EXPERIMENT] 按图元特性切分耗时，定位真正吃时间的路径。
    // 只做整数加法，不额外读取时钟。
    {
        const auto &st = batch.state;
        const auto &ctx = st.context;
        ++s_profile.prims;
        if (st.prim.tme)
            s_profile.tex += submitNanos;
        else
            s_profile.noTex += submitNanos;
        if (st.prim.abe)
            s_profile.abe += submitNanos;
        if (ctx.frame.fbmsk != 0u)
            s_profile.fbmsk += submitNanos;
        if ((ctx.test & (1ull << 14)) != 0ull)
            s_profile.date += submitNanos;
        if (((ctx.test >> 17) & 3ull) >= 2ull)
            s_profile.zread += submitNanos;
        if (ctx.frame.fbmsk != 0u || st.prim.abe)
            s_profile.fbRw += submitNanos;
        switch (st.prim.type)
        {
        case GS_PRIM_SPRITE:
            s_profile.sprite += submitNanos;
            break;
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
            s_profile.triangle += submitNanos;
            break;
        default:
            s_profile.other += submitNanos;
            break;
        }
        const uint8_t tpsm = ctx.tex0.psm;
        if (st.prim.tme &&
            (tpsm == GS_PSM_T8 || tpsm == GS_PSM_T8H || tpsm == GS_PSM_T4 ||
             tpsm == GS_PSM_T4HL || tpsm == GS_PSM_T4HH))
            s_profile.paletted += submitNanos;
        if (st.linearFilter)
            s_profile.linear += submitNanos;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto wallNanos = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_lastReport).count());
    if (wallNanos >= 2000000000ull)
    {
        const uint64_t reads = GSMem::TexturePageCache::s_reads;
        const uint64_t misses = GSMem::TexturePageCache::s_misses;
        const uint64_t pixelCalls = s_pixelCalls;
        const uint64_t pixelsDrawn = s_pixelsDrawn;
        const double gsMs = static_cast<double>(s_accumNanos) / 1.0e6;
        const double wallMs = static_cast<double>(wallNanos) / 1.0e6;
        RUNTIME_LOG("[gs:perf] wall=" << static_cast<uint64_t>(wallMs)
                                      << "ms gs=" << static_cast<uint64_t>(gsMs)
                                      << "ms share=" << static_cast<uint32_t>(gsMs * 100.0 / wallMs)
                                      << "% submits=" << s_accumSubmits
                                      << " px=" << (pixelCalls - s_lastPixelCalls)
                                      << " drawn=" << (pixelsDrawn - s_lastPixelsDrawn)
                                      << " texreads=" << (reads - s_lastReads)
                                      << " texmiss=" << (misses - s_lastMisses)
                                      << " texcache=" << ((texturePageCacheEnabled()) ? 1u : 0u)
                                      << std::endl);
        // [EXPERIMENT] 按特性切分的耗时（毫秒），用于定位热点。
        auto msSince = [](uint64_t nowValue, uint64_t before)
        { return (nowValue - before) / 1000000ull; };
        RUNTIME_LOG("[gs:prof] prims=" << (s_profile.prims - s_lastProfile.prims)
                                       << " rast=" << (s_rasterIterations - s_lastRasterIterations)
                                       << " tex=" << msSince(s_profile.tex, s_lastProfile.tex)
                                       << " noTex=" << msSince(s_profile.noTex, s_lastProfile.noTex)
                                       << " abe=" << msSince(s_profile.abe, s_lastProfile.abe)
                                       << " fbmsk=" << msSince(s_profile.fbmsk, s_lastProfile.fbmsk)
                                       << " date=" << msSince(s_profile.date, s_lastProfile.date)
                                       << " zread=" << msSince(s_profile.zread, s_lastProfile.zread)
                                       << " fbRw=" << msSince(s_profile.fbRw, s_lastProfile.fbRw)
                                       << " sprite=" << msSince(s_profile.sprite, s_lastProfile.sprite)
                                       << " tri=" << msSince(s_profile.triangle, s_lastProfile.triangle)
                                       << " other=" << msSince(s_profile.other, s_lastProfile.other)
                                       << " pal=" << msSince(s_profile.paletted, s_lastProfile.paletted)
                                       << " lin=" << msSince(s_profile.linear, s_lastProfile.linear)
                                       << " oob=" << (s_decodedOob.load(std::memory_order_relaxed) - s_lastDecodedOob)
                                       << " (ms)" << std::endl);
        s_lastDecodedOob = s_decodedOob.load(std::memory_order_relaxed);
        s_lastProfile = s_profile;
        s_lastReport = now;
        s_accumNanos = 0u;
        s_accumSubmits = 0u;
        s_lastReads = reads;
        s_lastMisses = misses;
        s_lastPixelCalls = pixelCalls;
        s_lastPixelsDrawn = pixelsDrawn;
        s_lastRasterIterations = s_rasterIterations;
    }
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::BuildClutEntries(const GSTex0Reg &tex0, const GSTexClutReg *texclut, uint16_t *out)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            const uint32_t cbw = (texclut != nullptr && texclut->cbw != 0u) ? static_cast<uint32_t>(texclut->cbw) : 1u;
            sourceWidth = cbw;
            sourceX = (texclut != nullptr ? (static_cast<uint32_t>(texclut->cou) << 4u) : 0u) + entry;
            sourceY = texclut != nullptr ? static_cast<uint32_t>(texclut->cov) : 0u;
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY);
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            out[destination] = static_cast<uint16_t>(raw);
        }
        else
        {
            out[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            out[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

void GSCpuBackend::FillClutSlot(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    BuildClutEntries(tex0, &texclut, m_clut.data());

    // [PROBE] CLUT 加载诊断：确认调色板是否真的被更新（只读）。
    {
        static const bool s_probe = []()
        {
            const char *value = std::getenv("PS2X_GS_PROBE");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        static uint64_t s_count = 0u;
        if (s_probe)
        {
            ++s_count;
            if (s_count <= 8u || (s_count % 500u) == 0u)
            {
                std::printf("[clut] n=%llu cld=%u cbp=0x%04x cpsm=0x%02x csa=%u csm=%u "
                            "e0=%04x e1=%04x e2=%04x e3=%04x\n",
                            (unsigned long long)s_count, static_cast<unsigned>(tex0.cld),
                            static_cast<unsigned>(tex0.cbp), static_cast<unsigned>(tex0.cpsm),
                            static_cast<unsigned>(tex0.csa), static_cast<unsigned>(tex0.csm),
                            static_cast<unsigned>(m_clut[0]), static_cast<unsigned>(m_clut[1]),
                            static_cast<unsigned>(m_clut[2]), static_cast<unsigned>(m_clut[3]));
                std::fflush(stdout);
            }
        }
    }

    ++m_clutGeneration;
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    FillClutSlot(tex0, texclut);
}

void GSCpuBackend::Flush()
{
    // CPU backend is immediate. GPU backends may submit command buffers here.
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
    InvalidateDecodedTextures();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    // CPU backend is immediate. GPU backends may wait on fences/readbacks here.
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    if (!texturePageCacheEnabled())
        return GSMem::ReadTexture(m_vram, psm, base, bw, x, y);

    return GSMem::ReadTexture(m_texturePageCache, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    WriteVramUnlocked(psm, base, bw, x, y, value);
    InvalidateDecodedTextures();
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    if (state.prim.tme)
        recordTbpUse(ctx.tex0.tbp0, static_cast<uint8_t>(ctx.tex0.psm));

    if (shouldDumpDrawTick(batch.tick))
    {
        static uint64_t s_dumpTick = UINT64_MAX;
        static uint32_t s_dumpIndex = 0u;
        if (s_dumpTick != batch.tick)
        {
            s_dumpTick = batch.tick;
            s_dumpIndex = 0u;
        }
        if (s_dumpIndex < 2048u)
        {
            const auto &tex = ctx.tex0;
            RUNTIME_LOG("[gs:draw] t=" << batch.tick
                                       << " n=" << s_dumpIndex
                                       << " type=" << static_cast<uint32_t>(state.prim.type)
                                       << " tme=" << static_cast<uint32_t>(state.prim.tme)
                                       << " abe=" << static_cast<uint32_t>(state.prim.abe)
                                       << " fst=" << static_cast<uint32_t>(state.prim.fst)
                                       << " iip=" << static_cast<uint32_t>(state.prim.iip)
                                       << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                                       << " fbp=" << ctx.frame.fbp
                                       << " fbw=" << ctx.frame.fbw
                                       << " fpsm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm)
                                       << " fbmsk=0x" << ctx.frame.fbmsk
                                       << std::dec
                                       << " zbp=" << ctx.zbuf.zbp
                                       << " zpsm=0x" << std::hex << static_cast<uint32_t>(ctx.zbuf.psm)
                                       << " zmask=" << static_cast<uint32_t>(ctx.zbuf.zmask)
                                       << std::hex
                                       << " tbp=" << tex.tbp0
                                       << " tbw=" << static_cast<uint32_t>(tex.tbw)
                                       << " tpsm=0x" << static_cast<uint32_t>(tex.psm)
                                       << " tw=" << static_cast<uint32_t>(tex.tw)
                                       << " th=" << static_cast<uint32_t>(tex.th)
                                       << " tcc=" << static_cast<uint32_t>(tex.tcc)
                                       << " tfx=" << static_cast<uint32_t>(tex.tfx)
                                       << " cbp=" << tex.cbp
                                       << " cpsm=0x" << static_cast<uint32_t>(tex.cpsm)
                                       << " csm=" << static_cast<uint32_t>(tex.csm)
                                       << " csa=" << static_cast<uint32_t>(tex.csa)
                                       << " clamp=0x" << ctx.clamp
                                       << " test=0x" << std::hex << ctx.test
                                       << " alpha=0x" << ctx.alpha
                                       << " fogcol=0x" << ((static_cast<uint64_t>(state.fogB) << 16) |
                                                           (static_cast<uint64_t>(state.fogG) << 8) |
                                                           static_cast<uint64_t>(state.fogR))
                                       << " fba=0x" << ctx.fba
                                       << std::dec
                                       << " xyof=(" << (ctx.xyoffset.ofx >> 4) << "," << (ctx.xyoffset.ofy >> 4) << ")"
                                       << " scissor=(" << ctx.scissor.x0 << "," << ctx.scissor.y0
                                       << ")-(" << ctx.scissor.x1 << "," << ctx.scissor.y1 << ")"
                                       << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                                       << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                                       << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                                       << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                                       << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                                       << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                                       << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                                       << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                                       << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                                       << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << "," << static_cast<uint32_t>(batch.vertices[0].g)
                                       << "," << static_cast<uint32_t>(batch.vertices[0].b) << "," << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                                       << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << "," << static_cast<uint32_t>(batch.vertices[1].g)
                                       << "," << static_cast<uint32_t>(batch.vertices[1].b) << "," << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                                       << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << "," << static_cast<uint32_t>(batch.vertices[2].g)
                                       << "," << static_cast<uint32_t>(batch.vertices[2].b) << "," << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                                       << " fog0=" << static_cast<uint32_t>(batch.vertices[0].fog)
                                       << " z0=" << batch.vertices[0].z
                                       << std::endl);
            ++s_dumpIndex;
        }
    }

    // [EXPERIMENT] 把该 tick 用到的每种纹理按当前描述符解码成 PNG，判断"VRAM 内容错"还是"采样错"。
    // C-217：该块会写出大量 PNG（每 tick 最多 12 张），默认关闭，需显式 PS2X_GS_TEXPNG=1。
    static const bool s_texPngEnabled = []
    {
        const char *v = std::getenv("PS2X_GS_TEXPNG");
        return v != nullptr && v[0] == '1';
    }();
    if (s_texPngEnabled && state.prim.tme && shouldDumpDrawTick(batch.tick))
    {
        static uint64_t s_texTick = UINT64_MAX;
        static std::vector<uint64_t> s_texKeys;
        if (s_texTick != batch.tick)
        {
            s_texTick = batch.tick;
            s_texKeys.clear();
        }

        const auto &tex = ctx.tex0;
        const uint64_t key = (tex.tbp0 & 0x3FFFu) |
                             (static_cast<uint64_t>(tex.tbw) << 14u) |
                             (static_cast<uint64_t>(tex.psm) << 22u) |
                             (static_cast<uint64_t>(tex.tw) << 30u) |
                             (static_cast<uint64_t>(tex.th) << 34u) |
                             (static_cast<uint64_t>(tex.cbp) << 38u) |
                             (static_cast<uint64_t>(tex.cpsm) << 54u);
        if (s_texKeys.size() < 12u &&
            std::find(s_texKeys.begin(), s_texKeys.end(), key) == s_texKeys.end())
        {
            const uint32_t index = static_cast<uint32_t>(s_texKeys.size());
            s_texKeys.push_back(key);

            const int width = std::min<int>(1 << std::min<uint32_t>(tex.tw, 10u), 512);
            const int height = std::min<int>(1 << std::min<uint32_t>(tex.th, 10u), 512);
            std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    const uint32_t raw = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw,
                                                                 static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    uint32_t rgba = 0u;
                    switch (tex.psm)
                    {
                    case GS_PSM_CT32:
                    case GS_PSM_Z32:
                        rgba = raw;
                        break;
                    case GS_PSM_CT24:
                    case GS_PSM_Z24:
                        rgba = raw | 0xFF000000u;
                        break;
                    case GS_PSM_CT16:
                    case GS_PSM_CT16S:
                    case GS_PSM_Z16:
                    case GS_PSM_Z16S:
                        rgba = Rgba5551ToRgba8888(static_cast<uint16_t>(raw)) | 0xFF000000u;
                        break;
                    default:
                        rgba = LookupCLUT(state, static_cast<uint8_t>(raw), tex.cpsm, tex.csm, tex.csa, tex.psm);
                        break;
                    }
                    const size_t offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
                    pixels[offset + 0] = static_cast<uint8_t>(rgba & 0xFFu);
                    pixels[offset + 1] = static_cast<uint8_t>((rgba >> 8) & 0xFFu);
                    pixels[offset + 2] = static_cast<uint8_t>((rgba >> 16) & 0xFFu);
                    pixels[offset + 3] = static_cast<uint8_t>((rgba >> 24) & 0xFFu);
                }
            }

            Image image{};
            image.data = pixels.data();
            image.width = width;
            image.height = height;
            image.mipmaps = 1;
            image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            const std::string path = "/tmp/gs_tex_t" + std::to_string(batch.tick) + "_" + std::to_string(index) + ".png";
            ExportImage(image, path.c_str());
            RUNTIME_LOG("[gs:texdump] t=" << batch.tick
                                          << " n=" << index
                                          << " path=" << path
                                          << " tbp=" << tex.tbp0
                                          << " tbw=" << static_cast<uint32_t>(tex.tbw)
                                          << " psm=0x" << std::hex << static_cast<uint32_t>(tex.psm)
                                          << " tw=" << static_cast<uint32_t>(tex.tw)
                                          << " th=" << static_cast<uint32_t>(tex.th)
                                          << " cbp=" << tex.cbp
                                          << " cpsm=0x" << static_cast<uint32_t>(tex.cpsm)
                                          << " csa=" << static_cast<uint32_t>(tex.csa)
                                          << std::dec << std::endl);
        }
    }

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(batch);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

namespace
{
    using VramReadFn = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    using VramWriteFn = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

    // [EXPERIMENT] 逐图元预计算像素管线状态，逐像素路径只做算术运算，
    // 不再重复解码 FRAME/ZBUF/TEST/ALPHA/FOGCOL 寄存器或查函数表。
    struct PreparedPixel
    {
        uint8_t *vram = nullptr;
        VramReadFn readFb = nullptr;
        VramReadFn readZ = nullptr;
        VramWriteFn writeFb = nullptr;
        VramWriteFn writeZ = nullptr;
        uint32_t fbBlock = 0;
        uint32_t zbBlock = 0;
        uint32_t fbWidth = 1;
        uint8_t fpsm = 0;
        uint8_t zpsm = 0;
        bool zmask = false;
        bool fbIs16 = false;
        bool fbIs24 = false;
        uint32_t ztest = 1;
        uint64_t testReg = 0;
        bool alphaTestEnabled = false;
        bool dateEnabled = false;
        bool dateNeedsRead = false;
        bool datm = false;
        bool abe = false;
        bool pabe = false;
        uint8_t asel = 0;
        uint8_t bsel = 0;
        uint8_t csel = 0;
        uint8_t dsel = 0;
        uint8_t fix = 0;
        bool fba = false;
        bool colclamp = false;
        bool dthe = false;
        uint64_t dimx = 0;
        uint32_t fbmsk = 0;
        bool fbReadNeeded = false;
        bool fge = false;
        uint8_t fogR = 0;
        uint8_t fogG = 0;
        uint8_t fogB = 0;
        int sx0 = 0;
        int sx1 = 0;
        int sy0 = 0;
        int sy1 = 0;
        // [EXPERIMENT] 0=通用函数指针，1=CT32，2=CT16/CT16S（走内联算术寻址）。
        uint8_t fbFormat = 0;
        uint8_t zFormat = 0;
    };

    PreparedPixel makePreparedPixel(const GSDrawState &state,
                                    uint8_t *vram,
                                    const VramReadFn *readFuncs,
                                    const VramWriteFn *writeFuncs)
    {
        const auto &ctx = state.context;
        PreparedPixel p{};
        p.vram = vram;
        p.fpsm = static_cast<uint8_t>(ctx.frame.psm);
        p.zpsm = static_cast<uint8_t>(ctx.zbuf.psm);
        p.readFb = readFuncs[p.fpsm & 0x3Fu];
        p.readZ = readFuncs[p.zpsm & 0x3Fu];
        p.writeFb = writeFuncs[p.fpsm & 0x3Fu];
        p.writeZ = writeFuncs[p.zpsm & 0x3Fu];
        p.fbBlock = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        p.zbBlock = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        p.zmask = ctx.zbuf.zmask;
        p.fbWidth = std::max<u32>(ctx.frame.fbw, 1u);
        p.fbIs16 = (p.fpsm == GS_PSM_CT16 || p.fpsm == GS_PSM_CT16S);
        p.fbIs24 = (p.fpsm == GS_PSM_CT24);
        p.fbFormat = (p.fpsm == GS_PSM_CT32) ? 1u : ((p.fpsm == GS_PSM_CT16 || p.fpsm == GS_PSM_CT16S) ? 2u : 0u);
        p.zFormat = (p.zpsm == GS_PSM_Z32) ? 1u : ((p.zpsm == GS_PSM_Z16 || p.zpsm == GS_PSM_Z16S) ? 2u : 0u);
        if (!framebufferFastAddressEnabled())
        {
            p.fbFormat = 0u;
            p.zFormat = 0u;
        }
        p.ztest = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        p.testReg = ctx.test;
        p.alphaTestEnabled = (ctx.test & 0x1u) != 0u;
        p.dateEnabled = ((ctx.test >> 14) & 0x1u) != 0u;
        p.datm = ((ctx.test >> 15) & 0x1u) != 0u;
        p.dateNeedsRead = p.dateEnabled && (p.fpsm == GS_PSM_CT32 || p.fpsm == GS_PSM_CT16 || p.fpsm == GS_PSM_CT16S);
        p.abe = state.prim.abe;
        p.pabe = state.pabe;
        p.asel = static_cast<uint8_t>(ctx.alpha & 3u);
        p.bsel = static_cast<uint8_t>((ctx.alpha >> 2) & 3u);
        p.csel = static_cast<uint8_t>((ctx.alpha >> 4) & 3u);
        p.dsel = static_cast<uint8_t>((ctx.alpha >> 6) & 3u);
        p.fix = static_cast<uint8_t>((ctx.alpha >> 32) & 0xFFu);
        p.fba = (ctx.fba & 0x1ull) != 0ull;
        p.colclamp = (state.colclamp & 0x1ull) != 0ull;
        p.dthe = (state.dthe & 0x1ull) != 0ull;
        p.dimx = state.dimx;
        p.fbmsk = ctx.frame.fbmsk;
        p.fbReadNeeded = p.fbmsk != 0u || p.abe;
        p.fge = state.prim.fge;
        p.fogR = state.fogR;
        p.fogG = state.fogG;
        p.fogB = state.fogB;
        p.sx0 = ctx.scissor.x0;
        p.sx1 = ctx.scissor.x1;
        p.sy0 = ctx.scissor.y0;
        p.sy1 = ctx.scissor.y1;
        return p;
    }

    // [EXPERIMENT] 帧缓冲寻址：CT32/CT16 走内联算术，其余仍用函数指针查表。
    inline uint32_t fbByteAddress(const PreparedPixel &p, int x, int y)
    {
        if (p.fbFormat == 1u)
            return (GSMem::AddressCT32(p.fbBlock, p.fbWidth, static_cast<u32>(x), static_cast<u32>(y)) * 4u) & (GSMem::MEMORY_SIZE - 4u);
        if (p.fbFormat == 2u)
            return (GSMem::AddressCT16(p.fbBlock, p.fbWidth, static_cast<u32>(x), static_cast<u32>(y)) * 2u) & (GSMem::MEMORY_SIZE - 2u);
        return 0u;
    }

    inline uint32_t fbReadAt(const PreparedPixel &p, int x, int y, uint32_t byteAddress)
    {
        if (p.fbFormat == 1u)
        {
            uint32_t value;
            std::memcpy(&value, p.vram + byteAddress, sizeof(value));
            return value;
        }
        if (p.fbFormat == 2u)
        {
            uint16_t value;
            std::memcpy(&value, p.vram + byteAddress, sizeof(value));
            return value;
        }
        return p.readFb(p.vram, p.fbBlock, p.fbWidth, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
    }

    inline void fbWriteAt(const PreparedPixel &p, int x, int y, uint32_t byteAddress, uint32_t pixel)
    {
        if (p.fbFormat == 1u)
        {
            std::memcpy(p.vram + byteAddress, &pixel, sizeof(pixel));
            return;
        }
        if (p.fbFormat == 2u)
        {
            const uint16_t value = static_cast<uint16_t>(pixel);
            std::memcpy(p.vram + byteAddress, &value, sizeof(value));
            return;
        }
        p.writeFb(p.vram, p.fbBlock, p.fbWidth, static_cast<uint32_t>(x), static_cast<uint32_t>(y), pixel);
    }

    inline void writePreparedPixel(const PreparedPixel &p, int x, int y, int z,
                                   uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog,
                                   uint64_t *calls, uint64_t *drawn)
    {
        ++(*calls);
        if (x < p.sx0 || x > p.sx1 || y < p.sy0 || y > p.sy1)
            return;

        if (p.fge)
        {
            // C' = (C*FOG + FOGCOL*(256-FOG)) >> 8
            const uint32_t inverseFog = 256u - fog;
            r = static_cast<uint8_t>((static_cast<uint32_t>(fog) * r +
                                      inverseFog * static_cast<uint32_t>(p.fogR)) >> 8);
            g = static_cast<uint8_t>((static_cast<uint32_t>(fog) * g +
                                      inverseFog * static_cast<uint32_t>(p.fogG)) >> 8);
            b = static_cast<uint8_t>((static_cast<uint32_t>(fog) * b +
                                      inverseFog * static_cast<uint32_t>(p.fogB)) >> 8);
        }

        const PixelWriteMask writeMask = p.alphaTestEnabled
                                             ? classifyAlphaTest(p.testReg, a, p.fpsm)
                                             : PixelWriteMask{};
        if (!writeMask.writesAnything())
            return;

        const bool preserveDestAlpha = writeMask.writeRgb && !writeMask.writeAlpha && p.fpsm == GS_PSM_CT32;
        const bool frmw = p.dateNeedsRead ||
                          (writeMask.writesFramebuffer() && (p.fbReadNeeded || preserveDestAlpha));

        u32 rawFramebufferPixel = 0;
        u32 fbrgba = 0;
        u32 fbAddress = 0u;
        bool fbAddressValid = false;
        if (frmw)
        {
            fbAddress = fbByteAddress(p, x, y);
            fbAddressValid = true;
            rawFramebufferPixel = fbReadAt(p, x, y, fbAddress);
            fbrgba = rawFramebufferPixel;

            if (p.fbIs16)
                fbrgba = Rgba5551ToRgba8888(static_cast<uint16_t>(fbrgba));
            else if (p.fbIs24)
                fbrgba |= 0x80000000u;
        }

        if (p.dateEnabled &&
            !passesDestinationAlphaTest(p.testReg, p.fpsm, rawFramebufferPixel))
            return;

        if (p.ztest == 0u)
            return;
        if (p.ztest >= 2u)
        {
            const uint32_t storedZ = p.readZ(p.vram, p.zbBlock, p.fbWidth, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
            const bool pass = (p.ztest == 2u) ? (static_cast<uint32_t>(z) >= storedZ)
                                              : (static_cast<uint32_t>(z) > storedZ);
            if (!pass)
                return;
        }

        if (writeMask.writesFramebuffer())
        {
            // 混合在 8 位域里算完再按 COLCLAMP 收尾；溢出/下溢必须留到收尾处理，
            // 不能在每个通道上就地 clamp（COLCLAMP=0 时硬件是回绕，不是饱和）。
            int outR = r;
            int outG = g;
            int outB = b;
            int outA = a;

            if (p.abe)
            {
                const int dr = static_cast<int>(fbrgba & 0xFFu);
                const int dg = static_cast<int>((fbrgba >> 8) & 0xFFu);
                const int db = static_cast<int>((fbrgba >> 16) & 0xFFu);
                const int da = static_cast<int>((fbrgba >> 24) & 0xFFu);

                if (p.pabe && (a & 0x80u) == 0u)
                {
                    // PABE 且源 alpha 最高位为 0：整像素（含 alpha）取源值。
                    outR = r;
                    outG = g;
                    outB = b;
                    outA = a;
                }
                else
                {
                    // CT24 + ALPHA.C=Cd：目标没有 alpha 通道，乘 C 被硬件跳过（等价 C=1.0）。
                    int cAlpha = (p.csel == 0) ? static_cast<int>(a)
                                               : (p.csel == 1) ? da : static_cast<int>(p.fix);
                    if (p.fbIs24 && p.csel == 1)
                        cAlpha = 128;

                    auto pick = [](uint8_t sel, int cs, int cd) -> int
                    {
                        if (sel == 0)
                            return cs;
                        if (sel == 1)
                            return cd;
                        return 0;
                    };
                    auto blend = [&](uint8_t asel, uint8_t bsel, uint8_t dsel, int cs, int cd) -> int
                    {
                        return ((pick(asel, cs, cd) - pick(bsel, cs, cd)) * cAlpha >> 7) + pick(dsel, cs, cd);
                    };

                    outR = blend(p.asel, p.bsel, p.dsel, r, dr);
                    outG = blend(p.asel, p.bsel, p.dsel, g, dg);
                    outB = blend(p.asel, p.bsel, p.dsel, b, db);
                    // PABE 下 alpha 也按像素混合；非 PABE 时 alpha 取源值。
                    outA = p.pabe ? blend(p.asel, p.bsel, p.dsel, a, da) : static_cast<int>(a);
                }
            }

            // DTHE：只对 16 位帧缓冲生效，在混合之后、收尾之前加上抖动矩阵值。
            if (p.dthe && p.fbIs16)
            {
                const uint32_t row = static_cast<uint32_t>(y) & 3u;
                const uint32_t column = static_cast<uint32_t>(x) & 3u;
                const uint32_t shift = (row * 4u + column) * 4u;
                int dither = static_cast<int>((p.dimx >> shift) & 0x7u);
                if (dither >= 4)
                    dither -= 8; // DIMX 的 DMxy 是 3 位有符号
                outR += dither;
                outG += dither;
                outB += dither;
            }

            if (p.colclamp)
            {
                r = clampU8(outR);
                g = clampU8(outG);
                b = clampU8(outB);
                a = clampU8(outA);
            }
            else
            {
                r = static_cast<uint8_t>(outR & 0xFF);
                g = static_cast<uint8_t>(outG & 0xFF);
                b = static_cast<uint8_t>(outB & 0xFF);
                a = static_cast<uint8_t>(outA & 0xFF);
            }

            if (writeMask.writeAlpha && p.fba && !p.fbIs24)
                a = static_cast<uint8_t>(a | 0x80u);

            u32 pixel = pack32(r, g, b, a);

            if (p.fbmsk != 0u)
                pixel = (pixel & ~p.fbmsk) | (fbrgba & p.fbmsk);

            if (preserveDestAlpha)
                pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);

            if (p.fbIs16)
                pixel = Rgba8888ToRgba5551(pixel);

            if (!fbAddressValid)
                fbAddress = fbByteAddress(p, x, y);
            fbWriteAt(p, x, y, fbAddress, pixel);
            ++(*drawn);
        }

        if (writeMask.writeDepth && !p.zmask)
            p.writeZ(p.vram, p.zbBlock, p.fbWidth, static_cast<uint32_t>(x), static_cast<uint32_t>(y), static_cast<uint32_t>(z));
    }

    // [EXPERIMENT] 整张贴图替换：只支持"全透明"和"纯白"两种，用于二分定位坏图层。
    //   PS2X_GS_TEX_REPLACE=0x2fe0,0x3620        替换这些 tbp（可写 0x2bc0:0x14 限定 psm）
    //   PS2X_GS_TEX_REPLACE_MODE=white           默认 transparent
    struct TexReplaceTable
    {
        bool enabled = false;
        uint32_t rgba = 0x00000000u; // transparent
        std::vector<std::pair<uint32_t, uint32_t>> wanted; // tbp, psm(0xFFFFFFFF=任意)

        bool lookup(uint32_t tbp, uint32_t psm, uint32_t &rgbaOut) const
        {
            if (!enabled)
                return false;
            for (const auto &want : wanted)
            {
                if (want.first == tbp && (want.second == 0xFFFFFFFFu || want.second == psm))
                {
                    rgbaOut = rgba;
                    return true;
                }
            }
            return false;
        }
    };

    const TexReplaceTable &texReplaceTable()
    {
        static const TexReplaceTable table = []()
        {
            TexReplaceTable out{};
            const char *value = std::getenv("PS2X_GS_TEX_REPLACE");
            // 注意：不能把"首字符是 0"当关闭——tbp 列表形如 "0x2fe0,..."，会被误判。
            if (value == nullptr || value[0] == '\0' ||
                (value[0] == '0' && value[1] == '\0'))
                return out;

            out.enabled = true;
            const char *mode = std::getenv("PS2X_GS_TEX_REPLACE_MODE");
            out.rgba = (mode != nullptr && std::strcmp(mode, "white") == 0) ? 0xFFFFFFFFu : 0x00000000u;

            const char *cursor = value;
            while (*cursor != '\0')
            {
                char *end = nullptr;
                const unsigned long tbp = std::strtoul(cursor, &end, 0);
                if (end == cursor)
                    break;
                uint32_t psm = 0xFFFFFFFFu;
                cursor = end;
                if (*cursor == ':')
                {
                    ++cursor;
                    const unsigned long parsed = std::strtoul(cursor, &end, 0);
                    if (end != cursor)
                    {
                        psm = static_cast<uint32_t>(parsed);
                        cursor = end;
                    }
                }
                out.wanted.emplace_back(static_cast<uint32_t>(tbp), psm);
                while (*cursor == ',' || *cursor == ' ' || *cursor == ':')
                    ++cursor;
            }

            std::printf("[texrepl] %s: ", (out.rgba == 0xFFFFFFFFu) ? "白色" : "透明");
            for (const auto &want : out.wanted)
                std::printf("0x%04x ", want.first);
            std::printf("\n");
            std::fflush(stdout);
            return out;
        }();
        return table;
    }

    // [EXPERIMENT] 逐图元预计算的纹理采样状态。
    struct PreparedTexture
    {
        uint8_t *vram = nullptr;
        GSMem::TexturePageCache *cache = nullptr;
        VramReadFn readTex = nullptr;
        const uint16_t *clut = nullptr;
        const uint32_t *decodedClut = nullptr;
        uint8_t psm = 0;
        uint8_t cpsm = 0;
        uint8_t csm = 0;
        uint8_t csa = 0;
        uint32_t tbp0 = 0;
        uint32_t tbw = 0;
        int texW = 1;
        int texH = 1;
        uint8_t wrapU = 0;
        uint8_t wrapV = 0;
        uint16_t minU = 0;
        uint16_t maxU = 0;
        uint16_t minV = 0;
        uint16_t maxV = 0;
        uint8_t fastWrap = 0;
        int maskU = 0;
        int maskV = 0;
        uint8_t fetchKind = 0;
        bool linear = false;
        bool fst = false;
        GSTexaReg texa{};
        bool textureHasAlpha = false;
        uint8_t tfx = 0;
        // [EXPERIMENT] 预解码纹理（线性索引，不走 swizzle）。
        const uint32_t *decodedRgba = nullptr;
        const uint8_t *decodedIndices = nullptr;
        int decodedCount = 0;
        // [EXPERIMENT] PS2X_GS_TEXCOLOR：整张贴图替换成固定色。
        bool forceColor = false;
        uint32_t forceRgba = 0u;
    };

    PreparedTexture makePreparedTexture(const GSDrawState &state,
                                        uint8_t *vram,
                                        const VramReadFn *readFuncs,
                                        const uint16_t *clut,
                                        const uint32_t *decodedClut,
                                        GSMem::TexturePageCache *cache,
                                        const uint32_t *decodedRgba,
                                        const uint8_t *decodedIndices)
    {
        const auto &tex = state.context.tex0;
        PreparedTexture t{};
        t.vram = vram;
        t.cache = cache;
        t.readTex = readFuncs[tex.psm & 0x3Fu];
        t.clut = clut;
        t.decodedClut = decodedClut;
        t.decodedRgba = decodedRgba;
        t.decodedIndices = decodedIndices;
        t.psm = tex.psm;
        t.cpsm = tex.cpsm;
        t.csm = tex.csm;
        t.csa = tex.csa;
        t.tbp0 = tex.tbp0;
        t.tbw = tex.tbw;
        t.texW = state.textureWidth;
        t.texH = state.textureHeight;
        if (decodedRgba != nullptr || decodedIndices != nullptr)
            t.decodedCount = t.texW * t.texH;
        const uint64_t clamp = state.context.clamp;
        t.wrapU = static_cast<uint8_t>(clamp & 0x3u);
        t.wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
        t.minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
        t.maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
        t.minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
        t.maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
        // [EXPERIMENT] 逐图元特化：REPEAT/CLAMP 时 wrap 可退化成位与或夹取，
        // 逐像素不用再走 4 分支的 switch。
        t.fastWrap = (t.wrapU <= 1u && t.wrapV <= 1u) ? 1u : 0u;
        t.maskU = t.texW - 1;
        t.maskV = t.texH - 1;
        // [EXPERIMENT] 采样数据来源：0=逐像素 swizzle，1=调色板索引表，2=直色 RGBA 表。
        t.fetchKind = (decodedIndices != nullptr && t.decodedClut != nullptr)
                          ? 1u
                          : ((decodedRgba != nullptr) ? 2u : 0u);
        t.linear = state.linearFilter;
        t.fst = state.prim.fst;
        t.texa = state.texa;
        t.textureHasAlpha = tex.tcc != 0u;
        t.tfx = tex.tfx;
        if (state.prim.tme)
        {
            uint32_t replaceRgba = 0u;
            if (texReplaceTable().lookup(tex.tbp0, tex.psm, replaceRgba))
            {
                t.forceColor = true;
                t.forceRgba = replaceRgba;
            }
        }
        return t;
    }

    inline uint32_t lookupClutValue(const uint16_t *clut,
                                    uint8_t index,
                                    uint8_t cpsm,
                                    uint8_t csm,
                                    uint8_t csa,
                                    uint8_t sourcePsm,
                                    const GSTexaReg &texa)
    {
        const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
        const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
        const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
        const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                         ? (static_cast<uint32_t>(index) & 0x0Fu)
                                         : static_cast<uint32_t>(index);

        uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
        {
            const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
            clutIndex = block + (sourceIndex & 0x0Fu);
        }

        switch (cpsm)
        {
        case GS_PSM_CT32:
        {
            const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
            return applyTexa(texa, cpsm, raw);
        }
        case GS_PSM_CT24:
        {
            const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
            return applyTexa(texa, cpsm, raw & 0x00FFFFFFu);
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return applyTexa(texa, cpsm, Rgba5551ToRgba8888(clut[clutIndex]));
        default:
            break;
        }

        return 0xFFFF00FFu;
    }

    inline uint32_t fetchTexel(const PreparedTexture &t, int sampleU, int sampleV)
    {
        if (t.forceColor)
            return t.forceRgba;

        if (t.fastWrap != 0u)
        {
            // REPEAT 用位与，CLAMP 用夹取；两者都由逐图元预先判定，无需 switch。
            sampleU = (t.wrapU == 0u) ? (sampleU & t.maskU) : clampInt(sampleU, 0, t.maskU);
            sampleV = (t.wrapV == 0u) ? (sampleV & t.maskV) : clampInt(sampleV, 0, t.maskV);
        }
        else
        {
            sampleU = wrapTextureCoordinate(sampleU, t.texW, t.wrapU, t.minU, t.maxU);
            sampleV = wrapTextureCoordinate(sampleV, t.texH, t.wrapV, t.minV, t.maxV);
        }

        // [EXPERIMENT] 预解码纹理：一次线性索引即可，行为与原路径逐位等价。
        // 注意 REGION_CLAMP / REGION_REPEAT 的 wrap 结果可能超出纹理范围，
        // 原实现靠 VRAM 地址回绕兜底；这里越界时退回 swizzle 路径以保持一致。
        if (t.fetchKind != 0u)
        {
            const int index = sampleV * t.texW + sampleU;
            if (static_cast<unsigned int>(index) < static_cast<unsigned int>(t.decodedCount))
            {
                if (t.fetchKind == 1u)
                    return t.decodedClut[t.decodedIndices[index]];
                return t.decodedRgba[index];
            }
            s_decodedOob.fetch_add(1u, std::memory_order_relaxed);
        }

        const u32 out = t.cache
                            ? GSMem::ReadTexture(*t.cache, t.vram, t.psm, t.tbp0, t.tbw,
                                                 static_cast<u32>(sampleU), static_cast<u32>(sampleV))
                            : t.readTex(t.vram, t.tbp0, t.tbw,
                                        static_cast<u32>(sampleU), static_cast<u32>(sampleV));

        switch (t.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(t.texa, t.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(t.texa, t.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return t.decodedClut[static_cast<uint8_t>(out)];
        default:
            break;
        }
        return 0xFFFF00FFu;
    }

    inline uint32_t samplePreparedTexture(const PreparedTexture &t,
                                          float s, float tx, float q,
                                          uint16_t u, uint16_t v)
    {
        float texUf, texVf;
        if (t.fst)
        {
            texUf = static_cast<float>(u) / 16.0f;
            texVf = static_cast<float>(v) / 16.0f;
        }
        else
        {
            const float invQ = 1.0f / fabsQ(q);
            texUf = s * invQ * static_cast<float>(t.texW);
            texVf = tx * invQ * static_cast<float>(t.texH);
        }

        if (!t.linear)
            return fetchTexel(t, static_cast<int>(texUf), static_cast<int>(texVf));

        const float sampleU = texUf - 0.5f;
        const float sampleV = texVf - 0.5f;
        const int u0 = static_cast<int>(std::floor(sampleU));
        const int v0 = static_cast<int>(std::floor(sampleV));
        const float fx = sampleU - static_cast<float>(u0);
        const float fy = sampleV - static_cast<float>(v0);

        const uint32_t c00 = fetchTexel(t, u0, v0);
        const uint32_t c10 = fetchTexel(t, u0 + 1, v0);
        const uint32_t c01 = fetchTexel(t, u0, v0 + 1);
        const uint32_t c11 = fetchTexel(t, u0 + 1, v0 + 1);

        return lerpRgba(c00, c10, c01, c11, fx, fy);
    }
}

bool GSCpuBackend::DecodedClutKey::operator==(const DecodedClutKey &other) const
{
    return generation == other.generation && cbp == other.cbp && cpsm == other.cpsm &&
           csm == other.csm && csa == other.csa && psm == other.psm && ta0 == other.ta0 &&
           ta1 == other.ta1 && aem == other.aem;
}

const uint16_t *GSCpuBackend::ClutEntriesFor(const GSTex0Reg &tex)
{
    // CSM2 的源布局由 TEXCLUT 决定，只有 CP_LOAD 时才知道；CSM1（绝大多数游戏）可以
    // 直接按 cbp 从 VRAM 现场解析——这正是绘制时 TEX0.CBP 的语义。
    if (tex.csm != 0u || !(isEightBitIndexedPsm(tex.psm) || isFourBitIndexedPsm(tex.psm)))
        return m_clut.data();

    ResolvedClutKey key{};
    key.generation = m_vramGeneration;
    key.cbp = tex.cbp;
    key.cpsm = tex.cpsm;
    key.csa = tex.csa;
    // T4/T8 的条目数不同（16 vs 256），必须进键，否则会拿到只填了一半的调色板。
    key.psm = tex.psm;
    if (clutCacheEnabled())
    {
        for (const ResolvedClutSlot &slot : m_resolvedCluts)
        {
            if (slot.valid && slot.key == key)
                return slot.entries.data();
        }
    }

    ResolvedClutSlot &slot = m_resolvedCluts[m_resolvedClutNext++ % kResolvedClutSlots];
    // CSA != 0 时只重载后缀，前缀沿用上一次 CP_LOAD 的结果（与硬件一致）。
    slot.entries = m_clut;
    BuildClutEntries(tex, nullptr, slot.entries.data());
    slot.key = key;
    slot.valid = true;
    return slot.entries.data();
}

const uint32_t *GSCpuBackend::DecodedClutFor(const GSTex0Reg &tex, const GSTexaReg &texa)
{
    DecodedClutKey key{};
    key.generation = m_clutGeneration;
    key.cbp = tex.cbp;
    key.cpsm = tex.cpsm;
    key.csm = tex.csm;
    key.csa = tex.csa;
    key.psm = tex.psm;
    key.ta0 = texa.ta0;
    key.ta1 = texa.ta1;
    key.aem = texa.aem ? 1u : 0u;

    if (!clutCacheEnabled() || !(key == m_decodedClutKey))
    {
        const uint16_t *entries = ClutEntriesFor(tex);
        for (uint32_t i = 0u; i < 512u; ++i)
        {
            m_decodedClut[i] = lookupClutValue(entries,
                                               static_cast<uint8_t>(i),
                                               tex.cpsm, tex.csm, tex.csa, tex.psm, texa);
        }
        m_decodedClutKey = key;
    }
    return m_decodedClut.data();
}

namespace
{
    // [EXPERIMENT] 一张纹理占用的 VRAM 8KB 页区间，用于判断"渲染目标是否覆盖了纹理"。
    void texturePageSpan(uint8_t psm, uint32_t tbp0, uint32_t tbw, int width, int height,
                         uint32_t &firstPage, uint32_t &lastPage)
    {
        int pageW = 64;
        int pageH = 32;
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageH = 64;
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            pageW = 128;
            pageH = 64;
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            pageW = 128;
            pageH = 128;
            break;
        default:
            break;
        }

        const uint32_t basePage = tbp0 / 32u;
        const uint32_t rowStride = std::max(1u, (tbw * 64u) / static_cast<uint32_t>(pageW));
        const uint32_t rows = static_cast<uint32_t>(std::max(1, (height + pageH - 1) / pageH));
        const uint32_t cols = static_cast<uint32_t>(std::max(1, (width + pageW - 1) / pageW));
        firstPage = basePage;
        lastPage = basePage + (rows - 1u) * rowStride + cols;
    }

    // [EXPERIMENT] 当前绘制目标覆盖的页区间（保守上界）。
    void framebufferPageSpan(const GSContext &context, uint32_t &firstPage, uint32_t &lastPage)
    {
        const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
        const int pageH = (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S) ? 64 : 32;
        const uint32_t rows = static_cast<uint32_t>(context.scissor.y1 / pageH) + 1u;
        firstPage = context.frame.fbp;
        lastPage = context.frame.fbp + rows * fbw + 1u;
    }
}

bool GSCpuBackend::DecodedTextureKey::operator==(const DecodedTextureKey &other) const
{
    return tbp0 == other.tbp0 && tbw == other.tbw && cbp == other.cbp && cpsm == other.cpsm &&
           csm == other.csm && csa == other.csa && tw == other.tw && th == other.th && psm == other.psm &&
           ta0 == other.ta0 && ta1 == other.ta1 && aem == other.aem;
}

void GSCpuBackend::InvalidateDecodedTextures()
{
    for (auto &entry : m_decodedTextures)
        entry.valid = false;
    // 页缓存只是 VRAM 的临时副本，任何 VRAM 写入后都必须失效，
    // 否则会读到上一次传输留下的旧像素（表现为整块贴图脏块）。
    m_texturePageCache.Invalidate();
    // 调色板缓存与"已按 CLUT 展开的纹理"同理：VRAM 变了就要重新解析。
    ++m_vramGeneration;
    ++m_clutGeneration;
}

void GSCpuBackend::InvalidateDecodedTexturesOverlapping(uint32_t firstPage, uint32_t lastPage)
{
    if (lastPage <= firstPage)
        return;
    bool any = false;
    for (auto &entry : m_decodedTextures)
    {
        if (entry.valid && entry.firstPage < lastPage && firstPage < entry.lastPage)
        {
            entry.valid = false;
            any = true;
        }
    }
    // 没有任何重叠时不要动全局世代：否则每图元都会让调色板纹理重新展开、
    // 并清空页缓存（实测这是 3D 场景的主要开销之一）。
    if (!any)
        return;
    m_texturePageCache.Invalidate();
    ++m_vramGeneration;
    ++m_clutGeneration;
}

const GSCpuBackend::DecodedTexture *GSCpuBackend::AcquireDecodedTexture(const GSTex0Reg &tex,
                                                                        const GSTexaReg &texa,
                                                                        int width, int height)
{
    if (width <= 0 || height <= 0)
        return nullptr;

    // [EXPERIMENT] PS2X_GS_FLUSHALWAYS=1：每次采样前强制失效全部纹理缓存。
    // 用来判别"画面里的旧内容是不是缓存里的过期数据"——正常实现下它应当毫无影响，
    // 如果开启后画面变正常，说明缓存失效时机有漏。
    {
        static const bool s_flushAlways = []
        {
            const char *value = std::getenv("PS2X_GS_FLUSHALWAYS");
            return value != nullptr && value[0] == '1';
        }();
        if (s_flushAlways)
        {
            m_texturePageCache.Invalidate();
            InvalidateDecodedTextures();
        }
    }

    // [PROBE] PS2X_GS_TEXORDER=1：记录"采样 0x378000 这一层"发生在帧内第几个图元，
    // 与 [upw] 的 f/seq 对照，判断上传与采样在同一帧里的先后顺序。
    {
        static const bool s_texOrder = []
        {
            const char *value = std::getenv("PS2X_GS_TEXORDER");
            return value != nullptr && value[0] == '1';
        }();
        if (s_texOrder && tex.tbp0 == 0x3780u)
        {
            static uint64_t s_lastFrame = ~0ull;
            static int s_perFrame = 0;
            if (GsPresentCount() != s_lastFrame)
            {
                s_lastFrame = GsPresentCount();
                s_perFrame = 0;
            }
            if (s_perFrame < 4)
            {
                ++s_perFrame;
                std::printf("[ord] f=%llu seq=%llu DRAW tbp=0x3780 tw=%u th=%u tbw=%u\n",
                            (unsigned long long)GsPresentCount(),
                            (unsigned long long)GsFramePrimIndex(),
                            (unsigned)tex.tw, (unsigned)tex.th, (unsigned)tex.tbw);
                std::fflush(stdout);
            }
        }
    }

    if (!textureDecodeCacheEnabled())
        return nullptr;

    const uint8_t psm = static_cast<uint8_t>(tex.psm & 0x3Fu);
    const bool paletted = isEightBitIndexedPsm(psm) || isFourBitIndexedPsm(psm);

    DecodedTextureKey key{};
    key.tbp0 = tex.tbp0;
    key.tbw = tex.tbw;
    key.tw = tex.tw;
    key.th = tex.th;
    key.psm = psm;
    if (paletted)
    {
        // 调色板纹理只缓存索引，CLUT 仍逐图元解码（支持调色板动画）。
        // CLUT 参数（cbp/cpsm/csm/csa）与 TEXA 一起进键：同一张贴图换调色板或换
        // TEXA 时必须换槽，否则会复用上一次展开好的 gpuRgba（旧色/旧 alpha）。
        key.cbp = tex.cbp;
        key.cpsm = tex.cpsm;
        key.csm = tex.csm;
        key.csa = tex.csa;
        key.ta0 = texa.ta0;
        key.ta1 = texa.ta1;
        key.aem = texa.aem ? 1u : 0u;
    }
    else
    {
        key.ta0 = texa.ta0;
        key.ta1 = texa.ta1;
        key.aem = texa.aem ? 1u : 0u;
    }

    DecodedTexture *freeSlot = nullptr;
    for (auto &entry : m_decodedTextures)
    {
        if (entry.valid)
        {
            if (entry.key == key && entry.width == width && entry.height == height)
            {
                entry.lastUse = ++m_decodedTextureClock;
                return &entry;
            }
        }
        else if (freeSlot == nullptr)
        {
            freeSlot = &entry;
        }
    }

    DecodedTexture *slot = freeSlot;
    if (slot == nullptr)
    {
        slot = &m_decodedTextures[0];
        for (auto &entry : m_decodedTextures)
            if (entry.lastUse < slot->lastUse)
                slot = &entry;
    }

    slot->valid = false;
    slot->key = key;
    ++slot->serial;
    slot->clutGeneration = 0xFFFFFFFFu;
    slot->gpuRgba.clear();
    slot->lastUse = ++m_decodedTextureClock;
    slot->width = width;
    slot->height = height;
    slot->paletted = paletted;
    texturePageSpan(psm, tex.tbp0, tex.tbw, width, height, slot->firstPage, slot->lastPage);

    const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (paletted)
    {
        slot->rgba.clear();
        slot->indices.resize(count);
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                const uint32_t raw = ReadTextureVramUnlocked(psm, tex.tbp0, tex.tbw,
                                                             static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                slot->indices[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] =
                    static_cast<uint8_t>(raw);
            }
        }
    }
    else
    {
        slot->indices.clear();
        slot->rgba.resize(count);
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                const uint32_t raw = ReadTextureVramUnlocked(psm, tex.tbp0, tex.tbw,
                                                             static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                uint32_t value = 0u;
                switch (psm)
                {
                case GS_PSM_CT32:
                case GS_PSM_Z32:
                case GS_PSM_CT24:
                case GS_PSM_Z24:
                    value = applyTexa(texa, psm, raw);
                    break;
                case GS_PSM_CT16:
                case GS_PSM_CT16S:
                case GS_PSM_Z16:
                case GS_PSM_Z16S:
                    value = applyTexa(texa, psm, Rgba5551ToRgba8888(static_cast<uint16_t>(raw)));
                    break;
                default:
                    value = 0xFFFF00FFu;
                    break;
                }
                slot->rgba[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = value;
            }
        }
    }

    slot->valid = true;
    return slot;
}

bool GSCpuBackend::AcquireGpuTexture(const GSContext &context,
                                     const GSTex0Reg &tex,
                                     const GSTexaReg &texa,
                                     int width,
                                     int height,
                                     GpuTextureView &out)
{
    out = GpuTextureView{};
    if (width <= 0 || height <= 0)
        return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram)
        return false;

    // 渲染目标可能同时被当作纹理采样（反馈效果），先把与目标帧缓冲重叠的缓存失效。
    // 这个检查是每图元执行的；P3FES 并不采样正在绘制的帧缓冲，而它在 3D 场景里会把
    // 与帧缓冲页区间重叠的贴图逐图元重新解码 + 重传（texUpload 约 2 万次/秒）。
    // 默认关闭，需要时用 PS2X_GS_FB_TEX_INVALIDATE=1 打开。
    static const bool s_fbTexInvalidate = []()
    {
        const char *value = std::getenv("PS2X_GS_FB_TEX_INVALIDATE");
        return value != nullptr && value[0] == '1';
    }();
    if (s_fbTexInvalidate && context.frame.fbw != 0u)
    {
        uint32_t firstPage = 0u;
        uint32_t lastPage = 0u;
        framebufferPageSpan(context, firstPage, lastPage);
        InvalidateDecodedTexturesOverlapping(firstPage, lastPage);
    }

    const DecodedTexture *decoded = AcquireDecodedTexture(tex, texa, width, height);
    if (decoded == nullptr)
        return false;

    const size_t slotIndex = static_cast<size_t>(decoded - m_decodedTextures.data());
    DecodedTexture &slot = m_decodedTextures[slotIndex];
    out.width = width;
    out.height = height;
    out.slot = static_cast<uint32_t>(slotIndex);

    if (!slot.paletted)
    {
        // rgba 里每个元素就是 RGBA8 的 4 个字节，可直接上传。
        out.rgba = reinterpret_cast<const uint8_t *>(slot.rgba.data());
        out.serial = slot.serial;
        return out.rgba != nullptr;
    }

    // 调色板纹理：按当前 CLUT 展开成 RGBA8。CLUT 没变就复用上次的展开结果。
    if (slot.clutGeneration != m_clutGeneration || slot.gpuRgba.size() != slot.indices.size() * 4u)
    {
        const uint32_t *clut = DecodedClutFor(tex, texa);
        if (clut == nullptr)
            return false;
        slot.gpuRgba.resize(slot.indices.size() * 4u);
        for (size_t i = 0; i < slot.indices.size(); ++i)
        {
            const uint32_t value = clut[slot.indices[i]];
            slot.gpuRgba[i * 4u + 0u] = static_cast<uint8_t>(value & 0xFFu);
            slot.gpuRgba[i * 4u + 1u] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
            slot.gpuRgba[i * 4u + 2u] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
            slot.gpuRgba[i * 4u + 3u] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
        }
        slot.clutGeneration = m_clutGeneration;
        ++slot.serial;
    }

    out.rgba = slot.gpuRgba.data();
    out.serial = slot.serial;
    return out.rgba != nullptr;
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const PreparedPixel prepared = makePreparedPixel(state, m_vram, m_readVramFuncs.data(), m_writeVramFuncs.data());
    writePreparedPixel(prepared, x, y, z, r, g, b, a, fog, &s_pixelCalls, &s_pixelsDrawn);
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    return lookupClutValue(ClutEntriesFor(state.context.tex0), index, cpsm, csm, csa, sourcePsm, state.texa);
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    // [EXPERIMENT] 值拷贝顶点/寄存器，避免 VRAM 写入的别名分析导致逐像素重载。
    const GSVertex v0 = batch.vertices[0];
    const GSVertex v1 = batch.vertices[1];
    const auto &ctx = state.context;
    const bool primTme = state.prim.tme;
    const bool primFst = state.prim.fst;
    const GSTex0Reg tex0 = ctx.tex0;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    const PreparedPixel pixelState = makePreparedPixel(state, m_vram, m_readVramFuncs.data(), m_writeVramFuncs.data());
    const uint8_t preparedTpsm = ctx.tex0.psm;
    const bool preparedPaletted = preparedTpsm == GS_PSM_T8 || preparedTpsm == GS_PSM_T8H ||
                                  preparedTpsm == GS_PSM_T4 || preparedTpsm == GS_PSM_T4HL ||
                                  preparedTpsm == GS_PSM_T4HH;
    const DecodedTexture *decodedTexture = nullptr;
    if (primTme)
    {
        uint32_t fbFirstPage = 0u;
        uint32_t fbLastPage = 0u;
        framebufferPageSpan(ctx, fbFirstPage, fbLastPage);
        InvalidateDecodedTexturesOverlapping(fbFirstPage, fbLastPage);
        decodedTexture = AcquireDecodedTexture(ctx.tex0, state.texa, state.textureWidth, state.textureHeight);
    }
    const PreparedTexture texState = makePreparedTexture(state, m_vram, m_readVramFuncs.data(), ClutEntriesFor(ctx.tex0),
                                                         preparedPaletted ? DecodedClutFor(ctx.tex0, state.texa) : nullptr,
                                                         texturePageCacheEnabled() ? &m_texturePageCache : nullptr,
                                                         (decodedTexture != nullptr && !preparedPaletted) ? decodedTexture->rgba.data() : nullptr,
                                                         (decodedTexture != nullptr && preparedPaletted) ? decodedTexture->indices.data() : nullptr);

    // [PROBE] 把采样器实际使用的解码结果写成线性 RGBA（PS2X_TEX_DUMP=1，最多 8 份）。
    {
        static const bool s_texDump = []()
        {
            const char *value = std::getenv("PS2X_TEX_DUMP");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        bool isFullscreenLayer = false;
        for (uint32_t layerTb : GsFullscreenLayerTbList())
            if (layerTb == ctx.tex0.tbp0)
                isFullscreenLayer = true;
        if (s_texDump && decodedTexture != nullptr && isFullscreenLayer && state.textureWidth >= 128)
        {
            static std::vector<uint64_t> s_dumpedKeys;
            static std::vector<long long> s_dumpedTimes;
            static const auto s_dumpClock = std::chrono::steady_clock::now();
            const long long nowMs = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - s_dumpClock).count());
            const uint64_t key = (static_cast<uint64_t>(ctx.tex0.tbp0) << 20) |
                                 (static_cast<uint64_t>(ctx.tex0.psm) << 12) |
                                 static_cast<uint64_t>(state.textureWidth);
            bool recentlyDumped = false;
            for (size_t i = 0u; i < s_dumpedKeys.size(); ++i)
                if (s_dumpedKeys[i] == key && (nowMs - s_dumpedTimes[i]) < 6000)
                    recentlyDumped = true;
            if (!recentlyDumped && s_dumpedKeys.size() < 90u)
            {
                s_dumpedKeys.push_back(key);
                s_dumpedTimes.push_back(nowMs);
                const int w = state.textureWidth;
                const int h = state.textureHeight;
                std::vector<uint8_t> rgba(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
                if (!preparedPaletted)
                {
                    for (size_t i = 0; i < decodedTexture->rgba.size() && i * 4u + 3u < rgba.size(); ++i)
                    {
                        const uint32_t value = decodedTexture->rgba[i];
                        rgba[i * 4u + 0u] = static_cast<uint8_t>(value & 0xFFu);
                        rgba[i * 4u + 1u] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
                        rgba[i * 4u + 2u] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
                        rgba[i * 4u + 3u] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
                    }
                }
                else
                {
                    const uint32_t *clut = DecodedClutFor(ctx.tex0, state.texa);
                    for (size_t i = 0; i < decodedTexture->indices.size() && i * 4u + 3u < rgba.size(); ++i)
                    {
                        const uint32_t value = (clut != nullptr) ? clut[decodedTexture->indices[i]] : 0u;
                        rgba[i * 4u + 0u] = static_cast<uint8_t>(value & 0xFFu);
                        rgba[i * 4u + 1u] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
                        rgba[i * 4u + 2u] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
                        rgba[i * 4u + 3u] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
                    }
                }
                char path[160];
                std::snprintf(path, sizeof(path), "/tmp/ps2x_dec_%03llu_f%llu_tbp%04x_psm%02x_%dx%d.raw",
                              (unsigned long long)(s_dumpedKeys.size() - 1u),
                              (unsigned long long)GsPresentCount(),
                              ctx.tex0.tbp0, ctx.tex0.psm, w, h);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    std::fwrite(rgba.data(), 1, rgba.size(), f);
                    std::fclose(f);
                    std::printf("[texdec] ms=%lld tbp=0x%04x psm=0x%02x cbp=0x%04x size=%dx%d path=%s\n",
                                nowMs, ctx.tex0.tbp0, ctx.tex0.psm, ctx.tex0.cbp, w, h, path);
                    std::fflush(stdout);
                }
                // [PROBE] 额外导出原始索引图（调色板纹理），用于区分“寻址错”与“调色板错”。
                if (!decodedTexture->indices.empty())
                {
                    char ipath[160];
                    std::snprintf(ipath, sizeof(ipath), "/tmp/ps2x_idx_%03llu_tbp%04x_%dx%d.raw",
                                  (unsigned long long)(s_dumpedKeys.size() - 1u),
                                  ctx.tex0.tbp0, w, h);
                    if (FILE *f = std::fopen(ipath, "wb"))
                    {
                        std::fwrite(decodedTexture->indices.data(), 1,
                                    decodedTexture->indices.size(), f);
                        std::fclose(f);
                    }
                    // [PROBE] 同时导出当前 CLUT（512 项 u16），用于离线复算真实颜色。
                    char cpath[200];
                    std::snprintf(cpath, sizeof(cpath), "/tmp/ps2x_clut_%03llu_cbp%04x_cpsm%02x_csm%u_csa%u.bin",
                                  (unsigned long long)(s_dumpedKeys.size() - 1u),
                                  ctx.tex0.cbp, ctx.tex0.cpsm,
                                  static_cast<unsigned>(ctx.tex0.csm), static_cast<unsigned>(ctx.tex0.csa));
                    if (FILE *f = std::fopen(cpath, "wb"))
                    {
                        std::fwrite(m_clut.data(), sizeof(uint16_t), m_clut.size(), f);
                        std::fclose(f);
                    }
                }
            }
        }
    }

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;

    s_rasterIterations += static_cast<uint64_t>(drawX1 - drawX0 + 1) * static_cast<uint64_t>(drawY1 - drawY0 + 1);

    if (primTme)
    {
        const GSTex0Reg &tex = tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (primFst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        for (int y = drawY0; y <= drawY1; ++y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;

            for (int x = drawX0; x <= drawX1; ++x)
            {
                float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
                float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel = 0xFFFF00FFu;
                if (primFst)
                {
                    const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                    const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                    const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                    texel = samplePreparedTexture(texState, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = samplePreparedTexture(texState, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                traceSample(x, y, state, tex.tbp0, tex.psm, texW, texH, texUf, texVf, texel,
                            r, g, b, a, color.r, color.g, color.b, color.a);
                writePreparedPixel(pixelState, x, y, static_cast<int>(z1), color.r, color.g, color.b, color.a, v1.fog, &s_pixelCalls, &s_pixelsDrawn);
            }
        }
    }
    else
    {
        for (int y = drawY0; y <= drawY1; ++y)
            for (int x = drawX0; x <= drawX1; ++x)
                writePreparedPixel(pixelState, x, y, static_cast<int>(z1), r, g, b, a, v1.fog, &s_pixelCalls, &s_pixelsDrawn);
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    // [EXPERIMENT] 顶点按值拷贝：写入 VRAM 后编译器不必假设 batch 被别名修改，
    // 从而避免逐像素重新载入顶点字段。
    const GSVertex v0 = batch.vertices[0];
    const GSVertex v1 = batch.vertices[1];
    const GSVertex v2 = batch.vertices[2];
    const auto &ctx = state.context;
    const bool primIip = state.prim.iip;
    const bool primTme = state.prim.tme;
    const bool primFst = state.prim.fst;
    const GSTex0Reg tex0 = ctx.tex0;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    const PreparedPixel pixelState = makePreparedPixel(state, m_vram, m_readVramFuncs.data(), m_writeVramFuncs.data());
    const uint8_t preparedTpsm = ctx.tex0.psm;
    const bool preparedPaletted = preparedTpsm == GS_PSM_T8 || preparedTpsm == GS_PSM_T8H ||
                                  preparedTpsm == GS_PSM_T4 || preparedTpsm == GS_PSM_T4HL ||
                                  preparedTpsm == GS_PSM_T4HH;
    const DecodedTexture *decodedTexture = nullptr;
    if (primTme)
    {
        uint32_t fbFirstPage = 0u;
        uint32_t fbLastPage = 0u;
        framebufferPageSpan(ctx, fbFirstPage, fbLastPage);
        InvalidateDecodedTexturesOverlapping(fbFirstPage, fbLastPage);
        decodedTexture = AcquireDecodedTexture(ctx.tex0, state.texa, state.textureWidth, state.textureHeight);
    }
    const PreparedTexture texState = makePreparedTexture(state, m_vram, m_readVramFuncs.data(), ClutEntriesFor(ctx.tex0),
                                                         preparedPaletted ? DecodedClutFor(ctx.tex0, state.texa) : nullptr,
                                                         texturePageCacheEnabled() ? &m_texturePageCache : nullptr,
                                                         (decodedTexture != nullptr && !preparedPaletted) ? decodedTexture->rgba.data() : nullptr,
                                                         (decodedTexture != nullptr && preparedPaletted) ? decodedTexture->indices.data() : nullptr);

    // [PROBE] 把采样器实际使用的解码结果写成线性 RGBA（PS2X_TEX_DUMP=1，最多 8 份）。
    {
        static const bool s_texDump = []()
        {
            const char *value = std::getenv("PS2X_TEX_DUMP");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        bool isFullscreenLayer = false;
        for (uint32_t layerTb : GsFullscreenLayerTbList())
            if (layerTb == ctx.tex0.tbp0)
                isFullscreenLayer = true;
        if (s_texDump && decodedTexture != nullptr && isFullscreenLayer && state.textureWidth >= 128)
        {
            static std::vector<uint64_t> s_dumpedKeys;
            static std::vector<long long> s_dumpedTimes;
            static const auto s_dumpClock = std::chrono::steady_clock::now();
            const long long nowMs = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - s_dumpClock).count());
            const uint64_t key = (static_cast<uint64_t>(ctx.tex0.tbp0) << 20) |
                                 (static_cast<uint64_t>(ctx.tex0.psm) << 12) |
                                 static_cast<uint64_t>(state.textureWidth);
            bool recentlyDumped = false;
            for (size_t i = 0u; i < s_dumpedKeys.size(); ++i)
                if (s_dumpedKeys[i] == key && (nowMs - s_dumpedTimes[i]) < 6000)
                    recentlyDumped = true;
            if (!recentlyDumped && s_dumpedKeys.size() < 90u)
            {
                s_dumpedKeys.push_back(key);
                s_dumpedTimes.push_back(nowMs);
                const int w = state.textureWidth;
                const int h = state.textureHeight;
                std::vector<uint8_t> rgba(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
                if (!preparedPaletted)
                {
                    for (size_t i = 0; i < decodedTexture->rgba.size() && i * 4u + 3u < rgba.size(); ++i)
                    {
                        const uint32_t value = decodedTexture->rgba[i];
                        rgba[i * 4u + 0u] = static_cast<uint8_t>(value & 0xFFu);
                        rgba[i * 4u + 1u] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
                        rgba[i * 4u + 2u] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
                        rgba[i * 4u + 3u] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
                    }
                }
                else
                {
                    const uint32_t *clut = DecodedClutFor(ctx.tex0, state.texa);
                    for (size_t i = 0; i < decodedTexture->indices.size() && i * 4u + 3u < rgba.size(); ++i)
                    {
                        const uint32_t value = (clut != nullptr) ? clut[decodedTexture->indices[i]] : 0u;
                        rgba[i * 4u + 0u] = static_cast<uint8_t>(value & 0xFFu);
                        rgba[i * 4u + 1u] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
                        rgba[i * 4u + 2u] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
                        rgba[i * 4u + 3u] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
                    }
                }
                char path[160];
                std::snprintf(path, sizeof(path), "/tmp/ps2x_dec_%03llu_f%llu_tbp%04x_psm%02x_%dx%d.raw",
                              (unsigned long long)(s_dumpedKeys.size() - 1u),
                              (unsigned long long)GsPresentCount(),
                              ctx.tex0.tbp0, ctx.tex0.psm, w, h);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    std::fwrite(rgba.data(), 1, rgba.size(), f);
                    std::fclose(f);
                    std::printf("[texdec] ms=%lld tbp=0x%04x psm=0x%02x cbp=0x%04x size=%dx%d path=%s\n",
                                nowMs, ctx.tex0.tbp0, ctx.tex0.psm, ctx.tex0.cbp, w, h, path);
                    std::fflush(stdout);
                }
                // [PROBE] 额外导出原始索引图（调色板纹理），用于区分“寻址错”与“调色板错”。
                if (decodedTexture != nullptr && !decodedTexture->indices.empty())
                {
                    char ipath[160];
                    std::snprintf(ipath, sizeof(ipath), "/tmp/ps2x_idx_%03llu_tbp%04x_%dx%d.raw",
                                  (unsigned long long)(s_dumpedKeys.size() - 1u),
                                  ctx.tex0.tbp0, w, h);
                    if (FILE *f = std::fopen(ipath, "wb"))
                    {
                        std::fwrite(decodedTexture->indices.data(), 1,
                                    decodedTexture->indices.size(), f);
                        std::fclose(f);
                    }
                    // [PROBE] 同时导出当前 CLUT（512 项 u16），用于离线复算真实颜色。
                    char cpath[200];
                    std::snprintf(cpath, sizeof(cpath), "/tmp/ps2x_clut_%03llu_cbp%04x_cpsm%02x_csm%u_csa%u.bin",
                                  (unsigned long long)(s_dumpedKeys.size() - 1u),
                                  ctx.tex0.cbp, ctx.tex0.cpsm,
                                  static_cast<unsigned>(ctx.tex0.csm), static_cast<unsigned>(ctx.tex0.csa));
                    if (FILE *f = std::fopen(cpath, "wb"))
                    {
                        std::fwrite(m_clut.data(), sizeof(uint16_t), m_clut.size(), f);
                        std::fclose(f);
                    }
                }
            }
        }
    }

    auto renderRows = [&](int rowBegin, int rowEnd, uint64_t &pixelCalls, uint64_t &pixelsDrawn)
    {
    if (rowEnd > rowBegin && maxX >= minX)
        s_rasterIterations += static_cast<uint64_t>(maxX - minX + 1) * static_cast<uint64_t>(rowEnd - rowBegin);
    for (int y = rowBegin; y < rowEnd; ++y)
    {
        float py = static_cast<float>(y) + 0.5f;
        for (int x = minX; x <= maxX; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
            float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            double z = v0.z * w0 + v1.z * w1 + v2.z * w2;

            uint8_t r, g, b, a;
            if (primIip)
            {
                r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (primTme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (primFst)
                {
                    iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                    iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                    it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                    iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = samplePreparedTexture(texState, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);
                {
                    const float traceQ = fabsQ(iq);
                    traceSample(x, y, state, tex.tbp0, tex.psm, state.textureWidth, state.textureHeight,
                                (is / traceQ) * static_cast<float>(state.textureWidth),
                                (it / traceQ) * static_cast<float>(state.textureHeight),
                                texel, shadeR, shadeG, shadeB, shadeA,
                                color.r, color.g, color.b, color.a);
                }

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
            writePreparedPixel(pixelState, x, y, static_cast<int>(z + 0.5), r, g, b, a, fog, &pixelCalls, &pixelsDrawn);
        }
    }
    };

    const int area = (maxX - minX + 1) * (maxY - minY + 1);
    if (area >= 8192 && RasterPool::Get().workers() > 0)
    {
        std::atomic<uint64_t> totalCalls{0};
        std::atomic<uint64_t> totalDrawn{0};
        RasterPool::Get().Run(minY, maxY + 1, [&](int rowBegin, int rowEnd)
                              {
            uint64_t calls = 0u;
            uint64_t drawn = 0u;
            renderRows(rowBegin, rowEnd, calls, drawn);
            totalCalls.fetch_add(calls, std::memory_order_relaxed);
            totalDrawn.fetch_add(drawn, std::memory_order_relaxed); });
        s_pixelCalls += totalCalls.load(std::memory_order_relaxed);
        s_pixelsDrawn += totalDrawn.load(std::memory_order_relaxed);
    }
    else
    {
        renderRows(minY, maxY + 1, s_pixelCalls, s_pixelsDrawn);
    }
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    // [PROBE] PS2X_GS_TRXCHK=1：上一次传输如果在"没有写完"的情况下被新传输顶掉，
    // 说明这条通道丢了数据（或者游戏真的中途改主意）。只读，不改任何行为。
    {
        static const bool s_trxChk = []
        {
            const char *value = std::getenv("PS2X_GS_TRXCHK");
            if (value != nullptr)
                return value[0] == '1';
            const char *probe = std::getenv("PS2X_GS_PROBE");
            return probe != nullptr && probe[0] == '1';
        }();
        if (s_trxChk && m_transferState.direction == 0u && m_transferState.totalPixels != 0u &&
            m_transferState.copiedPixels != m_transferState.totalPixels)
        {
            uint64_t bytesPerPixel = 4u;
            switch (m_transfer.bitbltbuf.dpsm)
            {
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                bytesPerPixel = 2u;
                break;
            case GS_PSM_T8:
            case GS_PSM_T8H:
                bytesPerPixel = 1u;
                break;
            case GS_PSM_T4:
            case GS_PSM_T4HL:
            case GS_PSM_T4HH:
                bytesPerPixel = 0u;
                break;
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                bytesPerPixel = 3u;
                break;
            default:
                break;
            }
            const uint64_t pixels = m_transferState.totalPixels;
            const uint64_t declared = (bytesPerPixel != 0u) ? pixels * bytesPerPixel : (pixels + 1u) / 2u;
            std::printf("[trxchk] f=%llu INCOMPLETE dbp=0x%04x dpsm=0x%02x dbw=%u rrw=%u rrh=%u "
                        "declared=%lluB received=%lluB copied=%u/%u\n",
                        (unsigned long long)GsPresentCount(),
                        (unsigned)m_transfer.bitbltbuf.dbp, (unsigned)m_transfer.bitbltbuf.dpsm,
                        (unsigned)m_transfer.bitbltbuf.dbw,
                        (unsigned)m_transfer.trxreg.rrw, (unsigned)m_transfer.trxreg.rrh,
                        (unsigned long long)declared, (unsigned long long)m_transferBytesReceived,
                        (unsigned)m_transferState.copiedPixels, (unsigned)m_transferState.totalPixels);
            std::fflush(stdout);
        }
    }
    m_transferBytesReceived = 0u;

    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;
    m_uploadPendingBytes = 0u;
    m_uploadBuffer.clear();

    // [PROBE] C-220：local→local(2) / local→host(1) 传输的来源与目标，只读、上限 400 条。
    // PS2X_GS_TRXLOG=1 打开；用于确认 0x2BC0/0x3BE0 的双缓冲图像是不是由 VRAM→VRAM 转换出来的。
    {
        static const bool s_trxLog = []
        {
            const char *value = std::getenv("PS2X_GS_TRXLOG");
            return value != nullptr && value[0] == '1';
        }();
        static int s_trxLogCount = 0;
        if (s_trxLog && command.direction != 0u && s_trxLogCount < 400)
        {
            ++s_trxLogCount;
            std::printf("[trx] dir=%u sbp=0x%04x sbw=%u spsm=0x%02x dbp=0x%04x dbw=%u dpsm=0x%02x "
                        "ssax=%u ssay=%u dsax=%u dsay=%u dirxy=%u rrw=%u rrh=%u\n",
                        (unsigned)command.direction,
                        (unsigned)command.bitbltbuf.sbp, (unsigned)command.bitbltbuf.sbw,
                        (unsigned)command.bitbltbuf.spsm,
                        (unsigned)command.bitbltbuf.dbp, (unsigned)command.bitbltbuf.dbw,
                        (unsigned)command.bitbltbuf.dpsm,
                        (unsigned)command.trxpos.ssax, (unsigned)command.trxpos.ssay,
                        (unsigned)command.trxpos.dsax, (unsigned)command.trxpos.dsay,
                        (unsigned)command.trxpos.dir,
                        (unsigned)command.trxreg.rrw, (unsigned)command.trxreg.rrh);
            std::fflush(stdout);
        }
    }

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!data || sizeBytes == 0u || !m_vram)
        return;

    // [EXPERIMENT] PS2X_GS_UPBUF=1：按 PCSX2 的做法先把整次传输收满再写，
    // 避免"包尾半截写入 + 传输被重定位"造成后续像素整体错位。默认关闭。
    static const bool s_uploadBuffer = []
    {
        const char *value = std::getenv("PS2X_GS_UPBUF");
        return value != nullptr && value[0] == '1';
    }();
    if (s_uploadBuffer && m_transferState.direction == 0u)
    {
        m_uploadBuffer.insert(m_uploadBuffer.end(), data, data + sizeBytes);
        const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
        uint32_t bytesPerPixel = 4u;
        switch (dpsm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            bytesPerPixel = 2u;
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            bytesPerPixel = 1u;
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            bytesPerPixel = 0u; // 半字节
            break;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            bytesPerPixel = 3u;
            break;
        default:
            break;
        }
        const uint64_t pixels = static_cast<uint64_t>(m_transferState.totalPixels);
        const uint64_t totalBytes = (bytesPerPixel != 0u)
                                        ? pixels * bytesPerPixel
                                        : (pixels + 1u) / 2u;
        if (totalBytes == 0u || m_uploadBuffer.size() > (8u << 20))
            return;
        if (static_cast<uint64_t>(m_uploadBuffer.size()) < totalBytes)
            return;

        std::vector<uint8_t> full;
        full.swap(m_uploadBuffer);
        UploadImageBytes(full.data(), static_cast<uint32_t>(totalBytes));
        return;
    }

    UploadImageBytes(data, sizeBytes);
}

void GSCpuBackend::UploadImageBytes(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u || !m_vram)
        return;

    // [PROBE] 上传吞吐累计，供 [xfer] 周期日志判读。
    GSInternal::GsUploadBytes().fetch_add(sizeBytes, std::memory_order_relaxed);
    GSInternal::GsUploadCount().fetch_add(1u, std::memory_order_relaxed);

    // [PROBE] TODO(remove) C-260：记录淡入页（dbp=0x2c60）每次上传的传输上下文，PS2X_GS_UPLOG=1 门控。
    {
        static const bool s_upLog = []
        {
            const char *v = std::getenv("PS2X_GS_UPLOG");
            return v != nullptr && v[0] == '1';
        }();
        static uint32_t s_upLogCount = 0u;
        // [PROBE] TODO(remove) C-266：记录所有 >=256KB 的上传（淡入云图为 262144B），
        // 判断每帧淡入层轮换的 tbp 是否都有对应的上传；不再只盯 dbp=0x2c60。
        if (s_upLog && s_upLogCount < 800u && sizeBytes >= 262144u)
        {
            ++s_upLogCount;
            std::printf("[upl] #%u present=%llu size=%u sbp=0x%04x sbw=%u spsm=0x%02x dbp=0x%04x dbw=%u dpsm=0x%02x "
                        "rrw=%u rrh=%u x=%u y=%u dir=%u totalPx=%u\n",
                        (unsigned)s_upLogCount, (unsigned long long)GsPresentCount(), (unsigned)sizeBytes,
                        (unsigned)m_transfer.bitbltbuf.sbp, (unsigned)m_transfer.bitbltbuf.sbw,
                        (unsigned)m_transfer.bitbltbuf.spsm, (unsigned)m_transfer.bitbltbuf.dbp,
                        (unsigned)m_transfer.bitbltbuf.dbw, (unsigned)m_transfer.bitbltbuf.dpsm,
                        (unsigned)m_transfer.trxreg.rrw, (unsigned)m_transfer.trxreg.rrh,
                        (unsigned)m_transfer.trxpos.dsax, (unsigned)m_transfer.trxpos.dsay,
                        (unsigned)m_transferState.direction, (unsigned)m_transferState.totalPixels);
            std::fflush(stdout);
            // 前 12 笔大上传同时存原文 PNG（256×256 RGBA），与 T8DUMP 的显存解码图逐张对照。
            if (s_upLogCount <= 12u && sizeBytes >= 262144u)
            {
                Image image{};
                image.data = const_cast<unsigned char *>(data);
                image.width = 256;
                image.height = 256;
                image.mipmaps = 1;
                image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                const std::string path = "/tmp/ps2x_upl_" + std::to_string(s_upLogCount) +
                                         "_p" + std::to_string(GsPresentCount()) +
                                         "_dbp" + std::to_string(m_transfer.bitbltbuf.dbp) + ".png";
                ExportImage(image, path.c_str());
            }
        }
    }

    // [PROBE] TODO(remove) C-226：把落到 0x2BC000 的 CT32 256×256 上传原文导出 PNG，供人眼确认这块
    // VRAM 里被写进的到底是什么图（标题层究竟是 T8 还是 CT32）。只读，PS2X_GS_DUMPCT32=1 门控。
    {
        static const bool s_dumpCt32 = []
        {
            const char *v = std::getenv("PS2X_GS_DUMPCT32");
            return v != nullptr && v[0] == '1';
        }();
        static const uint64_t s_dumpCt32From = []
        {
            const char *v = std::getenv("PS2X_GS_DUMPCT32_F");
            return (v != nullptr) ? static_cast<uint64_t>(std::strtoull(v, nullptr, 0)) : 0ull;
        }();
        static const uint32_t s_dumpCt32Dbp = []
        {
            const char *v = std::getenv("PS2X_GS_DUMPCT32_DBP");
            return (v != nullptr && v[0] != '\0') ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0x2bc0u;
        }();
        static uint32_t s_dumpCount = 0u;
        if (s_dumpCt32 && s_dumpCount < 4u && sizeBytes >= 262144u &&
            GsPresentCount() >= s_dumpCt32From &&
            m_transfer.bitbltbuf.dpsm == GS_PSM_CT32 &&
            (static_cast<uint32_t>(m_transfer.bitbltbuf.dbp) << 8u) == (s_dumpCt32Dbp << 8u))
        {
            Image image{};
            image.data = const_cast<unsigned char *>(data);
            image.width = 256;
            image.height = 256;
            image.mipmaps = 1;
            image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            const std::string path = "/tmp/ps2x_ct32_" + std::to_string(s_dumpCount++) +
                                     "_f" + std::to_string(GsPresentCount()) + ".png";
            ExportImage(image, path.c_str());
        }
    }

    // [PROBE] PS2X_GS_TRXLOG=1：记录每个 image 数据包进来时的传输状态，以及是否被丢弃。
    // 用来判定"通用路径"是否因为 direction 门控把上传数据静默吞掉（原生快速路径不会）。
    if (m_transferState.direction != 0u)
    {
        static const bool s_trxLog = []
        {
            const char *value = std::getenv("PS2X_GS_TRXLOG");
            return value != nullptr && value[0] == '1';
        }();
        if (s_trxLog)
        {
            std::printf("[trx] DROP dir=%u copied=%u total=%u size=%u dbp=0x%04x dpsm=0x%02x\n",
                        (unsigned)m_transferState.direction, (unsigned)m_transferState.copiedPixels,
                        (unsigned)m_transferState.totalPixels, (unsigned)sizeBytes,
                        (unsigned)m_transfer.bitbltbuf.dbp, (unsigned)m_transfer.bitbltbuf.dpsm);
            std::fflush(stdout);
        }
        return;
    }
    m_transferBytesReceived += sizeBytes;
    InvalidateDecodedTextures();
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;

    // [PROBE] 记录 GS 图片上传（判断菜单背景贴图到底有没有被写进 VRAM）。
    {
        static const bool s_upProbe = []()
        {
            const char *value = std::getenv("PS2X_GS_PROBE");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        static uint64_t s_upCount = 0u;
        static const auto s_upClock = std::chrono::steady_clock::now();
        if (s_upProbe && s_upCount < 400u && sizeBytes >= 4096u)
        {
            ++s_upCount;
            std::printf("[up] ms=%lld n=%llu dbp=0x%04x(addr=0x%06x) dpsm=0x%02x dbw=%u rrw=%u rrh=%u dsax=%u dsay=%u bytes=%u\n",
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - s_upClock).count()),
                        (unsigned long long)s_upCount, dbp, dbp * 256u, dpsm, dbw, rrw,
                        m_transfer.trxreg.rrh, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay, sizeBytes);
            std::fflush(stdout);
        }
    }
    // [PROBE] 盯住某个 VRAM 区块的所有图片传输（不设条数上限）。
    // 用来回答："这块贴图到底有没有被游戏写过？写进去的字节是什么？"
    // PS2X_GS_UPWATCH=0x33E000 打开；区间按 [watch, watch+0x40000) 判重叠。
    {
        static const std::vector<uint32_t> s_watch = []
        {
            std::vector<uint32_t> result;
            const char *value = std::getenv("PS2X_GS_UPWATCH");
            if (value == nullptr || value[0] == '\0')
                return result;
            const std::string spec = value;
            size_t start = 0u;
            while (start < spec.size() && result.size() < 8u)
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!item.empty())
                    result.push_back(static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 0)));
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return result;
        }();
        if (!s_watch.empty())
        {
            const uint32_t dst = dbp * 256u;
            bool overlap = false;
            for (uint32_t watch : s_watch)
                overlap = overlap || (dst < watch + 0x40000u && watch < dst + sizeBytes);
            if (overlap)
            {
                uint64_t sig = 0u;
                for (uint32_t i = 0u; i < 8u && i < sizeBytes; ++i)
                    sig = (sig << 8u) | data[i];
                uint64_t before = 0u;
                for (uint32_t i = 0u; i < 8u; ++i)
                    before = (before << 8u) | m_vram[(dst + i) & (GSMem::MEMORY_SIZE - 1u)];
                std::printf("[upw] f=%llu seq=%llu dbp=0x%04x dst=0x%06x dpsm=0x%02x dbw=%u rrw=%u rrh=%u dsax=%u dsay=%u bytes=%u "
                            "src0=%016llx vram_before=%016llx\n",
                            (unsigned long long)GsPresentCount(),
                            (unsigned long long)GsFramePrimIndex(),
                            dbp, dst, dpsm, dbw, rrw, m_transfer.trxreg.rrh,
                            m_transfer.trxpos.dsax, m_transfer.trxpos.dsay, sizeBytes,
                            (unsigned long long)sig, (unsigned long long)before);
                std::fflush(stdout);
            }
        }
    }

    // [PROBE] PS2X_GS_TRXALL=1：记录所有图片传输的格式/地址，用来确认某类 PSM（如 T8）的上传到底有没有发生。
    {
        static const bool s_allProbe = []
        {
            const char *value = std::getenv("PS2X_GS_TRXALL");
            return value != nullptr && value[0] == '1';
        }();
        static uint64_t s_allCount = 0u;
        if (s_allProbe && s_allCount < 20000u)
        {
            ++s_allCount;
            std::printf("[trxa] f=%llu dbp=0x%04x dpsm=0x%02x dbw=%u rrw=%u rrh=%u dsax=%u dsay=%u bytes=%u\n",
                        (unsigned long long)GsPresentCount(), dbp, dpsm, dbw, rrw,
                        m_transfer.trxreg.rrh, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay, sizeBytes);
            std::fflush(stdout);
        }
    }

    // [PROBE] PS2X_GS_TRXPSM=1：只记录"目标为 8 位/4 位调色板格式"的上传（dpsm=0x13 T8 / 0x14 T4），
    // 用来确认 8 位图到底有没有以调色板格式写进显存（C-254）。量很小，默认关。
    {
        static const bool s_psmProbe = []
        {
            const char *value = std::getenv("PS2X_GS_TRXPSM");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        static uint64_t s_psmCount = 0u;
        if (s_psmProbe && s_psmCount < 400u && (dpsm == 0x13u || dpsm == 0x14u))
        {
            ++s_psmCount;
            uint64_t sig = 0u;
            for (uint32_t i = 0u; i < 8u && i < sizeBytes; ++i)
                sig = (sig << 8u) | data[i];
            std::printf("[trxpsm] f=%llu dbp=0x%04x dpsm=0x%02x dbw=%u rrw=%u rrh=%u dsax=%u dsay=%u bytes=%u src0=%016llx\n",
                        (unsigned long long)GsPresentCount(), dbp, dpsm, dbw, rrw,
                        m_transfer.trxreg.rrh, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay,
                        sizeBytes, (unsigned long long)sig);
            std::fflush(stdout);
        }
    }

    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;
    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        m_transferState.copiedPixels =
            std::min<uint32_t>(totalPixels, m_transferState.copiedPixels + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }

        m_transferState.x = dsax + (m_transferState.copiedPixels % rrw);
        m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
    };

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 4u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            // 24 位像素占 3 字节，而 GIF 数据包恒为 16 字节整数倍：
            // 包尾剩下的 1~2 字节必须留到下一个包继续拼，否则后续像素整体错位。
            if (m_uploadPendingBytes != 0u)
            {
                while (m_uploadPendingBytes < 3u && offset < sizeBytes)
                    m_uploadPending[m_uploadPendingBytes++] = data[offset++];
                if (m_uploadPendingBytes < 3u)
                    return;
                const uint32_t value = static_cast<uint32_t>(m_uploadPending[0]) |
                                       (static_cast<uint32_t>(m_uploadPending[1]) << 8u) |
                                       (static_cast<uint32_t>(m_uploadPending[2]) << 16u);
                m_uploadPendingBytes = 0u;
                WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
                advancePixel(1u);
                break;
            }
            if (sizeBytes - offset < 3u)
            {
                m_uploadPendingBytes = static_cast<uint8_t>(sizeBytes - offset);
                std::memcpy(m_uploadPending, data + offset, m_uploadPendingBytes);
                return;
            }
            const uint32_t value = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 3u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            uint16_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 2u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, data[offset++]);
            advancePixel(1u);
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw,
                              dsax + (firstPixel % rrw),
                              m_transfer.trxpos.dsay + (firstPixel / rrw),
                              packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const uint32_t secondPixel = firstPixel + 1u;
                WriteVramUnlocked(dpsm, dbp, dbw,
                                  dsax + (secondPixel % rrw),
                                  m_transfer.trxpos.dsay + (secondPixel / rrw),
                                  (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;
    InvalidateDecodedTextures();

    // [PROBE] TODO(remove) C-237：local→local（VRAM 内转换）的调用记录。
    // 此前 [trxa]/[upw]/[trx] 都只在 UploadImageBytes（host→local）里，看不到这里的转换；
    // 用来判“游戏是否用 local→local 把 CT32 源转成 T8/T4 调色板纹理”。
    {
        static const bool s_l2l = []
        {
            const char *v = std::getenv("PS2X_GS_L2L");
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        }();
        static uint64_t s_l2lCount = 0u;
        if (s_l2l && s_l2lCount < 400u)
        {
            ++s_l2lCount;
            std::printf("[l2l] n=%llu sbp=0x%04x sbw=%u spsm=0x%02x dbp=0x%04x dbw=%u dpsm=0x%02x "
                        "rrw=%u rrh=%u ssax=%u ssay=%u dsax=%u dsay=%u dir=%u\n",
                        (unsigned long long)s_l2lCount,
                        (unsigned)m_transfer.bitbltbuf.sbp, (unsigned)m_transfer.bitbltbuf.sbw,
                        (unsigned)m_transfer.bitbltbuf.spsm,
                        (unsigned)m_transfer.bitbltbuf.dbp, (unsigned)m_transfer.bitbltbuf.dbw,
                        (unsigned)m_transfer.bitbltbuf.dpsm,
                        (unsigned)m_transfer.trxreg.rrw, (unsigned)m_transfer.trxreg.rrh,
                        (unsigned)m_transfer.trxpos.ssax, (unsigned)m_transfer.trxpos.ssay,
                        (unsigned)m_transfer.trxpos.dsax, (unsigned)m_transfer.trxpos.dsay,
                        (unsigned)m_transfer.trxpos.dir);
            std::fflush(stdout);
        }
    }

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    {
        uint32_t fbFirstPage = 0u;
        uint32_t fbLastPage = 0u;
        framebufferPageSpan(context, fbFirstPage, fbLastPage);
        InvalidateDecodedTexturesOverlapping(fbFirstPage, fbLastPage);
    }

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                // PSMCT16(S) 显示扩展：bit4..0 -> bit7..3，低 3 位补 0（不做位复制）。
                dst[x * 4u] = static_cast<uint8_t>(r << 3u);
                dst[x * 4u + 1u] = static_cast<uint8_t>(g << 3u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(b << 3u);
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

uint64_t GSCpuBackend::PresentCount()
{
    return GsPresentCount();
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;

    GsFramePrimIndex() = 0u;

    // [PROBE] 定点像素追踪：每 15 帧抓一次，避免日志爆炸。
    ++GsPresentCount();
    GsTraceActive() = !GsTracePoints().empty() && (GsPresentCount() % 15u) == 0u;

    // [EXPERIMENT] 显存毒化：每帧把指定区间刷成 0xFF。
    GsApplyPoison(m_vram, m_vramSize);

    // 先取一份一致的显存快照：下面所有逐帧哈希/定点 dump 都必须基于它。
    // 直接读 m_vram 会读到光栅化线程的中间状态，让探针自身产生"假差异"。
    SnapshotVram(snapshot);
    const uint8_t *const vram = snapshot.empty() ? nullptr : snapshot.data();
    const uint32_t vramSize = static_cast<uint32_t>(snapshot.size());

    // [PROBE] PS2X_GS_FBHASH=1：每帧打印两个帧缓冲的哈希 + 本帧图元数。
    // 跨运行对比可以定位"从第几帧开始分叉"，并区分是"游戏处于不同动画相位"还是"同一输入画出不同结果"。
    {
        static const bool s_fbHash = []
        {
            const char *value = std::getenv("PS2X_GS_FBHASH");
            return value != nullptr && value[0] == '1';
        }();
        if (s_fbHash && vram != nullptr && vramSize >= 0x400000u)
        {
            // 显存分布：0x000000..0x118000 = FB0，0x118000..0x230000 = FB1，
            // 0x230000..0x2BC000 = Z 缓冲（zbp=280），0x2BC000..0x400000 = 贴图/调色板区。
            auto hashRange = [](const uint8_t *p, uint32_t n)
            {
                uint64_t h = 1469598103934665603ull;
                for (uint32_t i = 0; i < n; ++i)
                    h = (h ^ p[i]) * 1099511628211ull;
                return h;
            };
            const uint64_t h0 = hashRange(vram + 0x000000u, 0x118000u);
            const uint64_t h1 = hashRange(vram + 0x118000u, 0x118000u);
            const uint64_t hz = hashRange(vram + 0x230000u, 0x08C000u);
            const uint64_t ht = hashRange(vram + 0x2BC000u, 0x144000u);
            std::printf("[fph] f=%llu fb0=%016llx fb1=%016llx z=%016llx tex=%016llx prims=%llu\n",
                        (unsigned long long)GsPresentCount(),
                        (unsigned long long)h0, (unsigned long long)h1,
                        (unsigned long long)hz, (unsigned long long)ht,
                        (unsigned long long)GsFramePrimIndex());
            std::fflush(stdout);
        }
    }

    // [PROBE] PS2X_GS_VRAM_DUMP_TICK=204,205：在指定帧各存一份全量显存快照，
    // 用于两次运行在同一帧号上逐字节 diff，直接看到"到底哪几个字节、属于谁"不同。
    {
        static const std::vector<uint64_t> s_tickDumps = []
        {
            std::vector<uint64_t> result;
            const char *value = std::getenv("PS2X_GS_VRAM_DUMP_TICK");
            if (value == nullptr || value[0] == '\0')
                return result;
            const std::string spec = value;
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!item.empty())
                    result.push_back(std::strtoull(item.c_str(), nullptr, 0));
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return result;
        }();
        if (!s_tickDumps.empty() && vram != nullptr && vramSize != 0u &&
            std::find(s_tickDumps.begin(), s_tickDumps.end(), GsPresentCount()) != s_tickDumps.end())
        {
            const std::string path = "/tmp/ps2x_vram_t" + std::to_string(GsPresentCount()) + ".bin";
            if (FILE *f = std::fopen(path.c_str(), "wb"))
            {
                std::fwrite(vram, 1, vramSize, f);
                std::fclose(f);
            }
        }
    }

    // [PROBE] VRAM 全量快照（PS2X_GS_VRAM_DUMP=<间隔帧数>）：每 N 帧存一份，
    // 只保留最近两份，运行任意时长都必定留下可用样本（不必猜"什么时候到第几帧"）。
    {
        static const uint64_t s_dumpEvery = []() -> uint64_t
        {
            const char *value = std::getenv("PS2X_GS_VRAM_DUMP");
            return (value != nullptr && value[0] != '\0') ? std::strtoull(value, nullptr, 0) : 0ull;
        }();
        const uint64_t count = GsPresentCount();
        if (s_dumpEvery != 0u && count >= 300u && (count % s_dumpEvery) == 0u &&
            vram != nullptr && vramSize != 0u)
        {
            const std::string path = "/tmp/ps2x_vram_" + std::to_string(count) + ".bin";
            if (FILE *f = std::fopen(path.c_str(), "wb"))
            {
                std::fwrite(vram, 1, vramSize, f);
                std::fclose(f);
            }
            std::printf("[vramdump] frame=%llu size=%u path=%s\n",
                        (unsigned long long)count, vramSize, path.c_str());
            std::fflush(stdout);
            if (count > 2u * s_dumpEvery)
                std::remove(("/tmp/ps2x_vram_" + std::to_string(count - 2u * s_dumpEvery) + ".bin").c_str());
        }
    }

    // 60 秒后抓取连续 3 帧的图层清单（此时应已进入标题/菜单界面）。
    {
        static const auto s_start = std::chrono::steady_clock::now();
        static bool s_captured = false;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - s_start).count();
        if (!s_captured && elapsed > 60000)
        {
            s_captured = true;
            GsLayerCaptureFrames() = 3;
        }
        else if (GsLayerCaptureFrames() > 0)
        {
            --GsLayerCaptureFrames();
        }
    }

    // [PROBE] 每帧统计：这一帧分别往哪些帧缓冲画了多少图元。
    {
        static const bool s_frameProbe = []()
        {
            const char *value = std::getenv("PS2X_GS_PROBE");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        if (s_frameProbe)
        {
            GsFrameStats &stats = GsFrameStatsRef();
            std::printf("[frm] draws0=%llu draws140=%llu other=%llu fsq=%llu last=%u disp1=%u disp2=%u\n",
                        (unsigned long long)stats.drawsFbp0, (unsigned long long)stats.drawsFbp140,
                        (unsigned long long)stats.drawsOther, (unsigned long long)stats.fullscreenLayers,
                        stats.lastFbp,
                        decodeDisplayFrame(request.dispfb1).fbp,
                        decodeDisplayFrame(request.dispfb2).fbp);
            std::fflush(stdout);
            stats = GsFrameStats{};
        }
    }

    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    return snapshotBackend.PresentFromLocalMemory(request);
}

namespace
{
    // [PROBE] PS2X_GS_PAGEHASH="0x380000:32,0x38a000:32"：第一个数是 VRAM 字节地址
    // （与 PS2X_GS_UPWATCH 同一套写法），第二个数是从该地址起的页数（1 页 = 8KB）。
    // 每帧对指定页求哈希，只在某一页内容变化时打印。用来判断"那 32 块"到底是静态纹理页，
    // 还是被每帧重写的帧缓冲/临时区（后者会每帧/每隔几帧就变一次）。
    void probeWatchedPageHashes(const uint8_t *vram, uint32_t vramSize)
    {
        static const std::vector<std::pair<uint32_t, uint32_t>> s_ranges = []
        {
            std::vector<std::pair<uint32_t, uint32_t>> result;
            std::string spec;
            if (const char *value = std::getenv("PS2X_GS_PAGEHASH"); value != nullptr && value[0] != '\0')
                spec = value;
            else if (const char *probe = std::getenv("PS2X_GS_PROBE"); probe != nullptr && probe[0] == '1')
                spec = "0x380000:32,0x38A000:32,0x2BC000:32,0x364000:16";
            if (spec.empty())
                return result;
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                const size_t colon = item.find(':');
                if (colon != std::string::npos)
                    result.emplace_back(
                        static_cast<uint32_t>(std::strtoul(item.substr(0, colon).c_str(), nullptr, 0)),
                        static_cast<uint32_t>(std::strtoul(item.substr(colon + 1u).c_str(), nullptr, 0)));
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return result;
        }();
        if (s_ranges.empty() || vram == nullptr)
            return;

        static bool s_armedPrinted = false;
        if (!s_armedPrinted)
        {
            s_armedPrinted = true;
            uint32_t armed = 0u;
            for (const auto &range : s_ranges)
                armed += range.second;
            std::printf("[ph] armed ranges=%zu pages=%u\n", s_ranges.size(), (unsigned)armed);
            std::fflush(stdout);
        }

        static std::vector<uint64_t> s_prev;
        static std::vector<uint32_t> s_changes;
        uint32_t total = 0u;
        for (const auto &range : s_ranges)
            total += range.second;
        if (s_prev.size() != total)
        {
            s_prev.assign(total, 0u);
            s_changes.assign(total, 0u);
        }

        uint32_t slot = 0u;
        for (const auto &range : s_ranges)
        {
            const uint32_t firstPage = range.first / 8192u;
            for (uint32_t i = 0u; i < range.second; ++i, ++slot)
            {
                const uint64_t offset = (static_cast<uint64_t>(firstPage) + i) * 8192ull;
                if (offset + 8192ull > vramSize)
                    continue;
                const uint8_t *p = vram + offset;
                uint64_t hash = 1469598103934665603ull;
                for (uint32_t k = 0u; k < 8192u; ++k)
                    hash = (hash ^ p[k]) * 1099511628211ull;
                if (hash == s_prev[slot])
                    continue;
                ++s_changes[slot];
                if (s_changes[slot] <= 6u || (s_changes[slot] % 30u) == 0u)
                {
                    std::printf("[ph] f=%llu page=0x%04x change#%u hash=%016llx\n",
                                (unsigned long long)GsPresentCount(),
                                (unsigned)(firstPage + i), (unsigned)s_changes[slot],
                                (unsigned long long)hash);
                    std::fflush(stdout);
                }
                s_prev[slot] = hash;
            }
        }
    }
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    probeWatchedPageHashes(m_vram, m_vramSize);
    dumpTbpUse();
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode && fieldModeEnabled();
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (preferredDisplaySourceEnabled() && allowPreferred && request.hasPreferredSource &&
            request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (framebufferFallbackEnabled() && !usedPreferred && displayFrame.fbp == 0u &&
            countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            result.sourceFrame = selected1;
            result.sourceOriginX = origin1.x;
            result.sourceOriginY = origin1.y;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    result.sourceFrame = selected;
    result.sourceOriginX = result.usedPreferred ? 0u : origin.x;
    result.sourceOriginY = result.usedPreferred ? 0u : origin.y;
    return result;
}
