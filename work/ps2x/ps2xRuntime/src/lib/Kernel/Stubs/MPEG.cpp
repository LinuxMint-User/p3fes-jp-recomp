#include "Common.h"
#include "MPEG.h"
#include "runtime/ee_scheduler.h"
#include <ps2_recompiled_functions.h>

#if !defined(PS2X_HAS_FFMPEG)
#define PS2X_HAS_FFMPEG 1
#endif

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libswscale/swscale.h>
}
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Syscalls/Helpers/State.h"
#include "runtime/ps2_audio.h"

namespace ps2_stubs
{
// 由 CD.cpp 提供：直接从光盘映像把扇区读进 guest 内存（供 HLE 侧 PSS 预读使用）
bool cdReadSectorsToGuest(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t byteCount);

#define PS2X_STUB_ONCE(tag) do { static bool s_once = false; if (!s_once) { s_once = true; RUNTIME_LOG("[stub-once] " tag); } } while (0)

    namespace
    {
        // 影片流的 job 槽数组：基址 0x7AE760、步长 0x40（分配器 0x562FE0）。
        // 旧注释把 0x7AE860 当成唯一的“音频环”是错的：它只是第 4 槽，
        // 泵实际还会用第 5 槽 0x7AE8A0（两者环长都是 0x5DCC），见 docs §20.37。
        constexpr uint32_t kMovieJobBase = 0x7AE760u;
        constexpr uint32_t kMovieJobStride = 0x40u;
        constexpr uint32_t kMovieJobCount = 0x100u;
        constexpr uint32_t kMovieVideoRingAddr = 0x7AE820u;

        bool isMovieRing(uint32_t ring)
        {
            if (ring < kMovieJobBase)
            {
                return false;
            }
            const uint32_t off = ring - kMovieJobBase;
            return (off % kMovieJobStride) == 0u && (off / kMovieJobStride) < kMovieJobCount;
        }

        int movieRingSlotIndex(uint32_t ring)
        {
            return isMovieRing(ring) ? static_cast<int>((ring - kMovieJobBase) / kMovieJobStride) : -1;
        }

        // 音频槽只认这两个具体地址。不能按“环长 0x5DCC”判定：文件环 slot 8 也会
        // 短暂呈现同样的 size，被误改 +0x10 会直接黑屏（docs §20.37）。
        bool isMovieAudioRing(uint8_t *rdram, uint32_t ring)
        {
            if (ring != 0x7AE860u && ring != 0x7AE8A0u)
            {
                return false;
            }
            return FAST_READ32(ring + 0x20u) == 0x5DCCu;
        }

        // 环形缓冲事件的运行期探针：只记录、不改 guest 行为。
        // 目的：用一轮运行确定两组环各自的“领取/投递/回滚”由哪条线程发起、字节量多少，
        // 以及环字段随时间怎么变（+0x0C/+0x10/+0x14/+0x18）。
        // 0x5632E0 = 领取窗口（立即扣账）；0x5634D0 = 投递；0x5636A0/0x563650 = 回滚领取。
        struct MovieRingProbe
        {
            std::mutex mutex;
            uint64_t events = 0u;
            std::map<std::tuple<uint32_t, int, int, int>, std::pair<uint64_t, uint64_t>> window;
        };

        MovieRingProbe g_movieRingProbe;

        enum MovieRingOp
        {
            kRingOpClaim = 0,
            kRingOpPublish = 1,
            kRingOpRollback = 2,
        };

        const char *movieRingOpName(int op)
        {
            switch (op)
            {
            case kRingOpClaim:
                return "claim";
            case kRingOpPublish:
                return "publish";
            default:
                return "rollback";
            }
        }

        bool movieRingProbeEnabled()
        {
            static const bool enabled = []()
            {
                const char *v = std::getenv("PS2X_MOVIE_RING_PROBE");
                return v != nullptr && v[0] != '\0' && v[0] != '0';
            }();
            return enabled;
        }

        bool semProbeEnabled()
        {
            static const bool enabled = []()
            {
                const char *v = std::getenv("PS2X_SEM_PROBE");
                return v != nullptr && v[0] != '\0' && v[0] != '0';
            }();
            return enabled;
        }

        // 临时补丁开关：默认开启（与之前行为一致）。
        // PS2X_MOVIE_RING_PATCH=0 时只保留探针、不做记账修正，用于 A/B 验证这两个 hook
        // 是否仍是影片能播放的唯一支撑。
        bool movieRingPatchEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_RING_PATCH");
                return !(value != nullptr && value[0] == '0' && value[1] == '\0');
            }();
            return s_enabled;
        }

        // [实验] C-090：位置时钟因果验证，默认关。
        // 打开后把 5495A0 产出的位置 out1 按墙钟推进（44100 样本/秒），
        // 只用于验证“位置卡住是否就是 OP 冻结主因”；出结论后移除或重评。
        bool movieClockExperimentEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_CLOCK_EXP");
                return value != nullptr && value[0] == '1' && value[1] == '\0';
            }();
            return s_enabled;
        }

        void movieRingProbeRecord(uint8_t *rdram, PS2Runtime *runtime, uint32_t ring, int op, int side, uint32_t bytes)
        {
            if (!movieRingProbeEnabled() || !isMovieRing(ring))
            {
                return;
            }
            const int tid = runtime != nullptr ? runtime->eeScheduler().currentThreadId() : 0;
            std::map<std::tuple<uint32_t, int, int, int>, std::pair<uint64_t, uint64_t>> snapshot;
            uint64_t events = 0u;
            bool firstFew = false;
            {
                std::lock_guard<std::mutex> lock(g_movieRingProbe.mutex);
                auto &entry = g_movieRingProbe.window[std::make_tuple(ring, op, tid, side)];
                entry.first += 1u;
                entry.second += bytes;
                events = ++g_movieRingProbe.events;
                firstFew = (events <= 8u);
                if (!firstFew && (events % 512u) != 0u)
                {
                    return;
                }
                if (!firstFew)
                {
                    snapshot.swap(g_movieRingProbe.window);
                }
            }
            if (firstFew)
            {
                // 短跑也要有数据：前 8 个事件逐条打印。
                RUNTIME_LOG("[ring-e] slot=" << std::dec << movieRingSlotIndex(ring)
                                              << " job=0x" << std::hex << ring
                                              << " op=" << movieRingOpName(op)
                                              << " tid=" << std::dec << tid
                                              << " side=" << side
                                              << " bytes=" << bytes
                                              << std::hex
                                              << " c=0x" << FAST_READ32(ring + 0x0Cu)
                                              << " f10=0x" << FAST_READ32(ring + 0x10u)
                                              << " f14=0x" << FAST_READ32(ring + 0x14u)
                                              << " f18=0x" << FAST_READ32(ring + 0x18u)
                                              << std::dec << std::endl);
                return;
            }
            static const auto s_t0 = std::chrono::steady_clock::now();
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - s_t0).count();
            RUNTIME_LOG("[ring] ev=" << std::dec << events << " t=" << elapsedMs << "ms" << std::endl);
            for (const auto &[key, value] : snapshot)
            {
                RUNTIME_LOG("[ring-c] slot=" << std::dec << movieRingSlotIndex(std::get<0>(key))
                                              << " job=0x" << std::hex << std::get<0>(key) << std::dec
                                              << " op=" << movieRingOpName(std::get<1>(key))
                                              << " tid=" << std::get<2>(key)
                                              << " side=" << std::get<3>(key)
                                              << " n=" << value.first
                                              << " bytes=" << value.second << std::endl);
            }
            for (uint32_t job : {kMovieVideoRingAddr, 0x7AE860u, 0x7AE8A0u})
            {
                RUNTIME_LOG("[ring-f] slot=" << std::dec << movieRingSlotIndex(job)
                                              << " job=0x" << std::hex << job
                                              << " c=0x" << FAST_READ32(job + 0x0Cu)
                                              << " f10=0x" << FAST_READ32(job + 0x10u)
                                              << " f14=0x" << FAST_READ32(job + 0x14u)
                                              << " f18=0x" << FAST_READ32(job + 0x18u)
                                              << " size=0x" << FAST_READ32(job + 0x20u)
                                              << " blk=0x" << FAST_READ32(job + 0x24u)
                                              << " t28=0x" << FAST_READ32(job + 0x28u)
                                              << " t2c=0x" << FAST_READ32(job + 0x2Cu)
                                              << " t30=0x" << FAST_READ32(job + 0x30u)
                                              << " t34=0x" << FAST_READ32(job + 0x34u)
                                              << std::dec << std::endl);
            }
        }

        // 宿主接管了影片音频解码，guest 的音频消费端不再推进环形缓冲的读侧记账。
        // 这里在 guest 的写侧提交/释放点上补回“可读量”（+0x10），等价于原先生成物里的
        // EXPERIMENT-E 临时补丁，但改由运行时接管，重新生成重编译产物不会丢失。
        // 补账开关：与回滚抑制分开控制，用来确定“到底是哪一半在起作用”。
        // PS2X_MOVIE_RING_TOPOFF=0 关掉 +0x10 补账，但保留回滚抑制。
        bool movieRingTopOffEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_RING_TOPOFF");
                return !(value != nullptr && value[0] == '0' && value[1] == '\0');
            }();
            return s_enabled;
        }

        // 音频槽释放时“把写指针恢复成释放前的值”（跳过 0x5636A0 的回退写入）。
        // 与 +0x10 补账分开控制：A/B 结果显示补账是 OP 能连续播的前提，
        // 而回退抑制会让 C 段音频环报 -3、画面起不来。
        // 实测（新游戏全流程）：补账 ON + 回退抑制 OFF 时 OP/B/C/D 全部正常播完，因此默认关闭。
        // PS2X_MOVIE_RING_WPRESTORE=1 可重新打开，仅用于对照。
        bool movieRingWpRestoreEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_RING_WPRESTORE");
                return value != nullptr && value[0] == '1' && value[1] == '\0';
            }();
            return s_enabled;
        }

        // 音频负载入队记账：替代补账 hook 的正规动作（见 docs §20.36）。
        // guest 的音频通路写死只做 mode=1 投递（0x589CD8 入口把 a3 置 0 → publish mode=1），
        // 因此音频环 A 视图（+0x10 可读量 / +0x14 游标）在 guest 代码里没有任何写入者。
        // 真机上这笔账由被 HLE 掉的音频/DMA 服务在“数据入队”时完成；这里在宿主把 PSS
        // 音频负载交给 guest 的那一点补同一笔：+0x10 += len、+0x2C += len。
        // 默认关闭，仅用于与现有补账 hook 做 A/B。
        bool movieRingEnqueueEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_RING_ENQ");
                return value != nullptr && value[0] == '1' && value[1] == '\0';
            }();
            return s_enabled;
        }

        // 入队记账（docs §20.37）：`+0x10` 不再靠累加，改为由真实游标推导
        // `(写游标 +0x18 − 读游标 +0x14) mod size`。累加版本会把超过容量的字节也记进去，
        // 读端越过真实写位置读到垃圾（黑屏）。
        void movieAudioRingSyncReadable(uint8_t *rdram, uint32_t ring)
        {
            const uint32_t size = FAST_READ32(ring + 0x20u);
            if (size != 0x5DCCu)
            {
                return;
            }
            const uint32_t rawWp = FAST_READ32(ring + 0x18u);
            const uint32_t rawRp = FAST_READ32(ring + 0x14u);
            // 游标必须落在 [0,size)；越界说明槽还没初始化好，或它不是游标，此时改写会毁掉 fs。
            if (rawWp >= size || rawRp >= size)
            {
                static std::atomic<uint32_t> s_bad{0u};
                const uint32_t nb = s_bad.fetch_add(1u);
                if (nb < 4u)
                {
                    RUNTIME_LOG("[enq] skip slot=" << std::dec << movieRingSlotIndex(ring)
                                                   << " rawWp=0x" << std::hex << rawWp
                                                   << " rawRp=0x" << rawRp
                                                   << " size=0x" << size
                                                   << std::dec << std::endl);
                }
                return;
            }
            const uint32_t wp = rawWp;
            const uint32_t rp = rawRp;
            const uint32_t avail = (wp >= rp) ? (wp - rp) : (wp + size - rp);
            const uint32_t before = FAST_READ32(ring + 0x10u);
            // 只观测、不写入：实测启动时 +0x18/+0x14 都是 0，而 +0x10 已是满值 0x5DCC，
            // 说明这两个字段不是该槽“可读量”的来源；据此改写会立刻黑屏（docs §20.37）。
            const bool mismatch = (avail != before);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[enq] n=" << std::dec << n
                                       << " slot=" << movieRingSlotIndex(ring)
                                       << " rawWp=0x" << std::hex << rawWp
                                       << " rawRp=0x" << rawRp
                                       << " avail=0x" << avail
                                       << " before=0x" << before
                                       << " mismatch=" << (mismatch ? 1 : 0)
                                       << std::dec << std::endl);
            }
        }

        void movieAudioRingSubmitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // ctx->pc 不在入口地址时表示从挂起点恢复执行，此时 a0 已不是 job 参数。
            // 0x563480 是同一重编译块的另一个公开入口（表里映射到 sub_005632E0），
            // 音频实际从这里进来，只认 0x5632E0 会漏记（docs §20.37）。
            const bool freshEntry = (ctx->pc == 0x5632E0u || ctx->pc == 0x563480u);
            const uint32_t ring = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t side = freshEntry ? getRegU32(ctx, 5) : 0u;
            const bool isAudio = freshEntry && isMovieAudioRing(rdram, ring);
            const uint32_t oldWp = isAudio ? FAST_READ32(ring + 0x18u) : 0u;
            const uint32_t oldRp = isAudio ? FAST_READ32(ring + 0x14u) : 0u;

            // 可读量由真实游标推导，不会超过环容量（docs §20.37）。
            if (isAudio && movieRingEnqueueEnabled())
            {
                movieAudioRingSyncReadable(rdram, ring);
            }

            sub_005632E0_0x5632e0(rdram, ctx, runtime);

            if (freshEntry)
            {
                movieRingProbeRecord(rdram, runtime, ring, kRingOpClaim, static_cast<int>(side), getRegU32(ctx, 2));
                // 零进展 = 这一侧取不到数据。注意 0x5632E0 的失败路径不设 v0，
                // 会残留一个 1，所以不能只看返回值，要同时看游标有没有动。
                const bool noProgress = isAudio &&
                                        (FAST_READ32(ring + 0x18u) == oldWp) &&
                                        (FAST_READ32(ring + 0x14u) == oldRp);
                if (noProgress && getRegU32(ctx, 2) <= 1u)
                {
                    static std::atomic<uint32_t> s_starve{0u};
                    if (s_starve.fetch_add(1u) < 40u)
                    {
                        RUNTIME_LOG("[starve] side=" << std::dec << side
                                                     << " want=0x" << std::hex << getRegU32(ctx, 6)
                                                     << " c=0x" << FAST_READ32(ring + 0x0Cu)
                                                     << " f10=0x" << FAST_READ32(ring + 0x10u)
                                                     << " f14=0x" << FAST_READ32(ring + 0x14u)
                                                     << " f18=0x" << FAST_READ32(ring + 0x18u)
                                                     << " f2c=0x" << FAST_READ32(ring + 0x2Cu)
                                                     << " f30=0x" << FAST_READ32(ring + 0x30u)
                                                     << " f34=0x" << FAST_READ32(ring + 0x34u)
                                                     << std::dec << std::endl);
                    }
                }
                // 定位“谁在领音频环”：打印调用者的返回地址，前 8 次。
                if (isAudio && side == 0u)
                {
                    static std::atomic<uint32_t> s_ra{0u};
                    if (s_ra.fetch_add(1u) < 8u)
                    {
                        RUNTIME_LOG("[claim-ra] ra=0x" << std::hex << getRegU32(ctx, 31)
                                                      << " tid=" << std::dec
                                                      << (runtime != nullptr ? runtime->eeScheduler().currentThreadId() : 0)
                                                      << " len=" << getRegU32(ctx, 2) << std::endl);
                    }
                }
            }
            // ENQ 开启时由投递点记账，写游标补账必须让位，避免重复计入。
            // 注意：这笔 +0x10 补账必须在 claim（写侧预留）时就做。实测把它挪到
            // publish(mode=1) 之后再补，音频能出声但视频不上屏（泵仍在取帧）。
            // 位置本身参与影片泵 job 链的节拍，原因见 docs §20.46。
            if (!isAudio || movieRingEnqueueEnabled() || !movieRingPatchEnabled() ||
                !movieRingTopOffEnabled())
            {
                return;
            }
            const uint32_t size = FAST_READ32(ring + 0x20u);
            const uint32_t newWp = FAST_READ32(ring + 0x18u);
            if (size == 0u || newWp == oldWp)
            {
                return;
            }
            const uint32_t produced = (newWp > oldWp) ? (newWp - oldWp) : (size - oldWp + newWp);
            const uint32_t available = FAST_READ32(ring + 0x10u);
            const uint32_t toppedUp = available + produced;
            FAST_WRITE32(ring + 0x10u, toppedUp > size ? size : toppedUp);
        }

        // 音频槽在释放路径上不再回退写指针（原 0x56380C 的临时补丁）。
        // 该函数写入 +0x18 后不再读取它，所以在返回后恢复旧值等价于跳过那次写入。
        // 该补丁默认关闭（PS2X_MOVIE_RING_WPRESTORE=1 才启用），见 movieRingWpRestoreEnabled 注释。
        void movieAudioRingReleaseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x5636A0u);
            const uint32_t ring = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t mode = freshEntry ? getRegU32(ctx, 5) : 0u;
            const bool isAudio = freshEntry && isMovieAudioRing(rdram, ring);
            const uint32_t savedWp = isAudio ? FAST_READ32(ring + 0x18u) : 0u;
            const uint32_t savedC = isAudio ? FAST_READ32(ring + 0x0Cu) : 0u;
            const uint32_t savedA = isAudio ? FAST_READ32(ring + 0x10u) : 0u;
            const uint32_t savedRp = isAudio ? FAST_READ32(ring + 0x14u) : 0u;
            const uint32_t desc = isAudio ? getRegU32(ctx, 6) : 0u;
            // 描述符 {pos, len}：0x5636A0 内部的长度取的是 desc+4，a3 是另一个栈指针。
            const uint32_t len = isAudio && desc != 0u ? FAST_READ32(desc + 4u) : 0u;

            sub_005636A0_0x5636a0(rdram, ctx, runtime);

            if (freshEntry)
            {
                movieRingProbeRecord(rdram, runtime, ring, kRingOpRollback, static_cast<int>(mode), 0u);
            }
            if (isAudio && movieRingPatchEnabled() && movieRingWpRestoreEnabled())
            {
                FAST_WRITE32(ring + 0x18u, savedWp);
            }
            // mode=1 提交的账目探针（只读）：这次提交有没有把额度加回 +0x0C / +0x10。
            // 0x5636A0 的 mode 语义（已按反汇编核对）：mode=0 是读侧回滚（+0x14/+0x10/+0x28），
            // mode=1 是写侧回滚（+0x18/+0x0C/+0x30）；0x563850 只是“非法 mode”分支，不是 mode=0。
            if (isAudio && mode != 0u && len != 0u)
            {
                const uint32_t size = FAST_READ32(ring + 0x20u);
                const uint32_t base = FAST_READ32(ring + 0x1Cu);
                const uint32_t pos = (desc != 0u) ? FAST_READ32(desc) : 0u;
                const uint32_t nowC = FAST_READ32(ring + 0x0Cu);
                const uint32_t nowA = FAST_READ32(ring + 0x10u);
                static std::atomic<uint32_t> s_m1{0u};
                const uint32_t k = s_m1.fetch_add(1u);
                if (size != 0u && (k < 12u || (k % 200u) == 0u))
                {
                    const uint32_t lhs = (savedWp + size - (len % size)) % size;
                    const uint32_t rhs = (pos >= base) ? ((pos - base) % size)
                                                       : ((pos + size - base) % size);
                    RUNTIME_LOG("[m1] n=" << std::dec << k
                                               << " len=0x" << std::hex << len
                                               << " pos=0x" << pos
                                               << " hit=" << (lhs == rhs ? 1 : 0)
                                               << " dC=0x" << (nowC - savedC)
                                               << " dA=0x" << (nowA - savedA)
                                               << " wp=0x" << savedWp
                                               << " rp=0x" << savedRp
                                               << " c=0x" << savedC
                                               << " a10=0x" << savedA
                                               << " f38=0x" << FAST_READ32(ring + 0x38u)
                                               << std::dec << std::endl);
                }
            }
        }


        // 影片音频是否由宿主旁路解码。默认关闭：guest 自己的 ADX→PCM→libsd 通路已经能
        // 完整出声且音画同步（docs §20.34），宿主再放一遍只会多一条时钟、造成不同步。
        // PS2X_MOVIE_AUDIO_FROM_RING=1 时打开，仅作对照或退路。
        bool movieAudioFromRing()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_AUDIO_FROM_RING");
                return (value != nullptr && value[0] == '1' && value[1] == '\0');
            }();
            return s_enabled;
        }

        // ADX 头的最小字段校验，避免把 ADPCM 数据里的 0x8000 误判成新流头。
        bool plausibleAdxHeader(const uint8_t *p, size_t avail)
        {
            if (avail < 16u || p[0] != 0x80u || p[1] != 0x00u)
            {
                return false;
            }
            const uint32_t headerSize = (static_cast<uint32_t>(p[2]) << 8) | p[3];
            const uint8_t encoding = p[4];
            const uint8_t blockSize = p[5];
            const uint8_t bits = p[6];
            const uint8_t channels = p[7];
            const uint32_t rate = (static_cast<uint32_t>(p[10]) << 8) | p[11];
            return headerSize >= 0x10u && headerSize <= 0x1000u &&
                   encoding >= 2u && encoding <= 4u &&
                   blockSize >= 0x10u && blockSize <= 0x40u &&
                   bits == 4u && channels >= 1u && channels <= 2u &&
                   rate >= 8000u && rate <= 48000u;
        }

        // 从环里取出 [src, src+len) 这段刚投递的数据，跳过流开头的非 ADX
        // 前缀后交给宿主的影片音频解码器。
        // 依据 0x5634D0 反编译：mode1 的 a2 描述符 {ptr,len}，ptr 是环内源地址，
        // 函数把窗口“镜像”成连续数据；+0x18 不参与，不能用它当写游标。
        void movieAudioFeedWindow(uint8_t *rdram, uint32_t ring, uint32_t src, uint32_t len)
        {
            const uint32_t base = FAST_READ32(ring + 0x1Cu);
            const uint32_t size = FAST_READ32(ring + 0x20u);
            // 0x7AE860 这个对象在启动阶段还被当作文件镜像环用过（size=0x800），
            // 只接受真正的音频环窗口。
            if (size != 0x5DCCu || len == 0u || src < base || src >= base + size)
            {
                return;
            }
            static std::vector<uint8_t> s_window;
            static std::vector<uint8_t> s_prefix;
            static bool s_headerSeen = false;
            const uint32_t curOff = src - base;
            static std::atomic<uint32_t> s_winLog{0u};
            if (s_winLog.fetch_add(1u) < 6u)
            {
                const uint8_t *pb = getMemPtr(rdram, base);
                const uint8_t *ps = getMemPtr(rdram, src);
                RUNTIME_LOG("[win] ring=0x" << std::hex << ring
                                            << " base=0x" << base
                                            << " size=0x" << size
                                            << " src=0x" << src
                                            << " len=0x" << len
                                            << " atBase=" << (pb != nullptr ? static_cast<uint32_t>(pb[0]) : 0xFFFFu)
                                            << "," << (pb != nullptr ? static_cast<uint32_t>(pb[1]) : 0xFFFFu)
                                            << "," << (pb != nullptr ? static_cast<uint32_t>(pb[2]) : 0xFFFFu)
                                            << "," << (pb != nullptr ? static_cast<uint32_t>(pb[3]) : 0xFFFFu)
                                            << " atSrc=" << (ps != nullptr ? static_cast<uint32_t>(ps[0]) : 0xFFFFu)
                                            << "," << (ps != nullptr ? static_cast<uint32_t>(ps[1]) : 0xFFFFu)
                                            << "," << (ps != nullptr ? static_cast<uint32_t>(ps[2]) : 0xFFFFu)
                                            << "," << (ps != nullptr ? static_cast<uint32_t>(ps[3]) : 0xFFFFu)
                                            << std::dec << std::endl);
            }
            s_window.resize(len);
            uint32_t off = curOff;
            for (uint32_t i = 0u; i < len; ++i)
            {
                const uint8_t *p = getMemPtr(rdram, base + off);
                if (p == nullptr)
                {
                    return;
                }
                s_window[i] = *p;
                if (++off >= size)
                {
                    off = 0u;
                }
            }
            // 只在还没锁定流头时扫描 ADX 头，并且做字段校验：
            // 只看 0x8000+头长度会把 ADPCM 数据误判成新头，裁掉窗口前缀，
            // 实测会造成断帧，解码成爆音。
            size_t headerAt = s_window.size();
            if (!s_headerSeen)
            {
                for (size_t i = 0u; i + 16u < s_window.size(); ++i)
                {
                    if (plausibleAdxHeader(s_window.data() + i, s_window.size() - i))
                    {
                        headerAt = i;
                        break;
                    }
                }
            }
            if (headerAt != s_window.size())
            {
                s_headerSeen = true;
                s_prefix.clear();
                if (movieAudioFromRing())
                {
                    ps2x::movie_audio::feed(0x7Au, s_window.data() + headerAt, s_window.size() - headerAt);
                }
                return;
            }
            if (s_headerSeen)
            {
                if (movieAudioFromRing())
                {
                    ps2x::movie_audio::feed(0x7Au, s_window.data(), s_window.size());
                }
                return;
            }
            // 头可能被切在两窗之间：先攒着，等找到完整 ADX 头再开始喂。
            s_prefix.insert(s_prefix.end(), s_window.begin(), s_window.end());
            for (size_t i = 0u; i + 16u < s_prefix.size(); ++i)
            {
                if (plausibleAdxHeader(s_prefix.data() + i, s_prefix.size() - i))
                {
                    s_headerSeen = true;
                    if (movieAudioFromRing())
                    {
                        ps2x::movie_audio::feed(0x7Au, s_prefix.data() + i, s_prefix.size() - i);
                    }
                    s_prefix.clear();
                    return;
                }
            }
            if (s_prefix.size() > 8192u)
            {
                s_prefix.erase(s_prefix.begin(), s_prefix.end() - 1);
            }
        }

        // 投递入口（0x5634D0）。这里只做记录，不改行为；a2 指向 {pos, len} 描述符。
        void movieRingPublishHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // 0x563650 是同一重编译块的另一个公开入口（映射到 sub_005634D0）。
            const bool freshEntry = (ctx->pc == 0x5634D0u || ctx->pc == 0x563650u);
            const uint32_t entryPc = freshEntry ? ctx->pc : 0u;
            const uint32_t ring = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t mode = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t desc = freshEntry ? getRegU32(ctx, 6) : 0u;
            const uint32_t len = (desc != 0u) ? FAST_READ32(desc + 4u) : 0u;
            const uint32_t src = (desc != 0u) ? FAST_READ32(desc + 0u) : 0u;
            const bool isAudio = freshEntry && isMovieAudioRing(rdram, ring);
            // 投递前快照：用来确认“len != 0 的正常提交”到底有没有动 +0x10。
            const uint32_t cBefore = isAudio ? FAST_READ32(ring + 0x0Cu) : 0u;
            const uint32_t aBefore = isAudio ? FAST_READ32(ring + 0x10u) : 0u;
            const uint32_t wpBefore = isAudio ? FAST_READ32(ring + 0x18u) : 0u;
            const uint32_t rpBefore = isAudio ? FAST_READ32(ring + 0x14u) : 0u;

            sub_005634D0_0x5634d0(rdram, ctx, runtime);

            if (freshEntry)
            {
                // PS2X_MOVIE_PUB_PROBE=1：只读，确认 0x5635F8 的 bnel 是否让正常提交跳过 +0x10。
                static const bool s_pubProbe = (std::getenv("PS2X_MOVIE_PUB_PROBE") != nullptr);
                if (s_pubProbe && isAudio)
                {
                    const uint32_t cAfter = FAST_READ32(ring + 0x0Cu);
                    const uint32_t aAfter = FAST_READ32(ring + 0x10u);
                    const uint32_t wpAfter = FAST_READ32(ring + 0x18u);
                    const uint32_t rpAfter = FAST_READ32(ring + 0x14u);
                    static std::atomic<uint32_t> s_pubN{0u};
                    const uint32_t k = s_pubN.fetch_add(1u);
                    if (k < 40u || (k % 256u) == 0u)
                    {
                        RUNTIME_LOG("[pubp] n=" << std::dec << k
                                                << " ent=0x" << std::hex << entryPc
                                                << " slot=" << std::dec << movieRingSlotIndex(ring)
                                                << " mode=" << mode
                                                << " len=0x" << std::hex << len
                                                << " src=0x" << src
                                                << " c=0x" << cBefore << "->0x" << cAfter
                                                << " a10=0x" << aBefore << "->0x" << aAfter
                                                << " wp=0x" << wpBefore << "->0x" << wpAfter
                                                << " rp=0x" << rpBefore << "->0x" << rpAfter
                                                << std::dec << std::endl);
                    }
                }
                movieRingProbeRecord(rdram, runtime, ring, kRingOpPublish, static_cast<int>(mode), len);
                // 只观测、不写入：实测在 mode=1 投递后补 +0x10 会让它长期停在满值 0x5DCC，
                // 泵据此读到未就绪区域，直接黑屏。记账方向作废，保留探针待重新定性（docs §20.46）。
                if (isAudio && mode == 1u && len != 0u && movieRingEnqueueEnabled())
                {
                    const uint32_t before = FAST_READ32(ring + 0x10u);
                    const uint32_t avail = before + len;
                    static std::atomic<uint32_t> s_enq2{0u};
                    const uint32_t k = s_enq2.fetch_add(1u);
                    if (k < 16u || (k % 256u) == 0u)
                    {
                        RUNTIME_LOG("[enq2] n=" << std::dec << k
                                                << " slot=" << movieRingSlotIndex(ring)
                                                << " mode=" << mode
                                                << " len=0x" << std::hex << len
                                                << " before=0x" << before
                                                << " after=0x" << avail
                                                << std::dec << std::endl);
                    }
                }
                if (isAudio && mode == 1u && len != 0u && movieAudioFromRing())
                {
                    // 延迟读验证：投递返回后立刻读上一次的窗口，看零字节是否后来才被填上。
                    static uint32_t s_lastSrc = 0u;
                    static std::atomic<uint32_t> s_delayLog{0u};
                    if (s_lastSrc != 0u && s_delayLog.fetch_add(1u) < 8u)
                    {
                        const uint8_t *p = getMemPtr(rdram, s_lastSrc);
                        RUNTIME_LOG("[winL] src=0x" << std::hex << s_lastSrc
                                                    << " b=" << (p != nullptr ? static_cast<uint32_t>(p[0]) : 0xFFFFu)
                                                    << "," << (p != nullptr ? static_cast<uint32_t>(p[1]) : 0xFFFFu)
                                                    << "," << (p != nullptr ? static_cast<uint32_t>(p[2]) : 0xFFFFu)
                                                    << "," << (p != nullptr ? static_cast<uint32_t>(p[3]) : 0xFFFFu)
                                                    << std::dec << std::endl);
                    }
                    s_lastSrc = src;
                    movieAudioFeedWindow(rdram, ring, src, len);
                }
            }
        }

        // 秒级心跳用的累计量（只读观测）。
        std::atomic<uint32_t> g_drainEvents{0u};
        std::atomic<uint32_t> g_drainLastFrames{0u};
        std::atomic<uint32_t> g_drainZeroBatches{0u};

        // ---- 通用内存采样 / 区间快照（调试用，默认全关） ----
        // PS2X_SAMPLE=0xADDR[,0xADDR...]   PS2X_SAMPLE_HZ=60
        // PS2X_SNAP=0xADDR:SIZE[,...]      PS2X_SNAP_HZ=60   PS2X_SNAP_FILE=/tmp/ps2x_snap.bin
        // 只读 guest 内存 + 小文件追加写，不修改 guest 状态。
        struct MovieTraceConfig
        {
            std::vector<uint32_t> sampleAddrs;
            int sampleHz = 60;
            std::vector<std::pair<uint32_t, uint32_t>> regions;
            int snapHz = 60;
            std::string snapFile;
        };

        int movieTraceClampHz(long v)
        {
            if (v < 1)
            {
                return 1;
            }
            if (v > 240)
            {
                return 240;
            }
            return static_cast<int>(v);
        }

        MovieTraceConfig loadMovieTraceConfig()
        {
            MovieTraceConfig cfg;
            if (const char *s = std::getenv("PS2X_SAMPLE"))
            {
                const char *p = s;
                while (*p != '\0' && cfg.sampleAddrs.size() < 16u)
                {
                    while (*p == ',' || *p == ' ')
                    {
                        ++p;
                    }
                    if (*p == '\0')
                    {
                        break;
                    }
                    char *end = nullptr;
                    const unsigned long v = std::strtoul(p, &end, 0);
                    if (end == p)
                    {
                        break;
                    }
                    cfg.sampleAddrs.push_back(static_cast<uint32_t>(v));
                    p = end;
                }
            }
            if (const char *s = std::getenv("PS2X_SAMPLE_HZ"))
            {
                cfg.sampleHz = movieTraceClampHz(std::strtol(s, nullptr, 0));
            }
            if (const char *s = std::getenv("PS2X_SNAP"))
            {
                const char *p = s;
                while (*p != '\0' && cfg.regions.size() < 8u)
                {
                    while (*p == ',' || *p == ' ')
                    {
                        ++p;
                    }
                    if (*p == '\0')
                    {
                        break;
                    }
                    char *end = nullptr;
                    const unsigned long a = std::strtoul(p, &end, 0);
                    if (end == p)
                    {
                        break;
                    }
                    p = end;
                    if (*p != ':')
                    {
                        break;
                    }
                    ++p;
                    const unsigned long n = std::strtoul(p, &end, 0);
                    if (end == p)
                    {
                        break;
                    }
                    p = end;
                    // 限制在 EE 主内存 32MB 内，避免越界读。
                    if (n != 0ul && a + n <= 0x2000000ul)
                    {
                        cfg.regions.emplace_back(static_cast<uint32_t>(a), static_cast<uint32_t>(n));
                    }
                }
            }
            if (const char *s = std::getenv("PS2X_SNAP_HZ"))
            {
                cfg.snapHz = movieTraceClampHz(std::strtol(s, nullptr, 0));
            }
            const char *file = std::getenv("PS2X_SNAP_FILE");
            cfg.snapFile = (file != nullptr && file[0] != '\0') ? file : "/tmp/ps2x_snap.bin";
            return cfg;
        }

        MovieTraceConfig &movieTraceConfig()
        {
            static MovieTraceConfig s_cfg = loadMovieTraceConfig();
            return s_cfg;
        }

        struct MovieTraceState
        {
            bool started = false;
            bool snapHeaderWritten = false;
            int64_t t0 = 0;
            int64_t lastSampleMs = -1000000;
            int64_t lastSnapMs = -1000000;
            uint64_t tick = 0u;
            FILE *snapFile = nullptr;
        };

        MovieTraceState g_movieTrace;

        void movieTraceOpenSnapFile(MovieTraceState &st, const MovieTraceConfig &cfg)
        {
            st.snapFile = std::fopen(cfg.snapFile.c_str(), "wb");
            if (st.snapFile == nullptr)
            {
                RUNTIME_LOG("[snap] open failed: " << cfg.snapFile << std::endl);
                return;
            }
            std::fwrite("P2XSNAP1", 1, 8, st.snapFile);
            const uint32_t count = static_cast<uint32_t>(cfg.regions.size());
            std::fwrite(&count, sizeof(count), 1, st.snapFile);
            for (const auto &region : cfg.regions)
            {
                std::fwrite(&region.first, sizeof(region.first), 1, st.snapFile);
                std::fwrite(&region.second, sizeof(region.second), 1, st.snapFile);
            }
            std::fflush(st.snapFile);
            st.snapHeaderWritten = true;
            RUNTIME_LOG("[snap] file=" << cfg.snapFile << " regions=" << std::dec << count
                                       << " hz=" << cfg.snapHz << std::endl);
        }

        // C-092：墙钟位置兜底（PS2X_MOVIE_CLOCK_EXP=1）。探针日志已移除。
        void movieClockCalcPatchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t a3 = getRegU32(ctx, 7);
            const bool ok = (a1 >= 0x100000u && a1 < 0x2000000u) &&
                            (a2 >= 0x100000u && a2 < 0x2000000u) &&
                            (a3 >= 0x100000u && a3 < 0x2000000u);
            if (movieClockExperimentEnabled() && ok)
            {
                static std::atomic<int64_t> s_t0Ns{0};
                const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count();
                int64_t t0 = s_t0Ns.load(std::memory_order_relaxed);
                if (t0 == 0)
                {
                    s_t0Ns.store(nowNs, std::memory_order_relaxed);
                    t0 = nowNs;
                }
                const uint64_t us = static_cast<uint64_t>(nowNs - t0) / 1000ull;
                FAST_WRITE32(a1, static_cast<uint32_t>((us * 44100ull) / 1000000ull));
            }
            sub_0059CAF0_0x59caf0(rdram, ctx, runtime);
        }

        // C-090/C-091：位置 out1 墙钟兜底（PS2X_MOVIE_CLOCK_EXP=1）。探针日志已移除。
        void movieAudioClockPatchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t h = getRegU32(ctx, 4);
            const uint32_t o1 = getRegU32(ctx, 5);
            const uint32_t o2 = getRegU32(ctx, 6);
            const bool ok = (h >= 0x100000u && h < 0x2000000u) &&
                            (o1 >= 0x100000u && o1 < 0x2000000u) &&
                            (o2 >= 0x100000u && o2 < 0x2000000u);
            uint32_t p4_2C = 0u;
            if (ok)
            {
                const uint32_t p4 = FAST_READ32(h + 4u);
                if (p4 >= 0x100000u && p4 < 0x2000000u)
                {
                    p4_2C = FAST_READ32(p4 + 0x2Cu);
                }
            }
            sub_00549738_0x549738(rdram, ctx, runtime);
            if (movieClockExperimentEnabled() && ok)
            {
                const uint32_t status = (FAST_READ32(h) >> 8) & 0xFFu;
                if (status >= 3u && p4_2C != 0u)
                {
                    static std::atomic<int64_t> s_t0Ns{0};
                    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count();
                    int64_t t0 = s_t0Ns.load(std::memory_order_relaxed);
                    if (t0 == 0)
                    {
                        s_t0Ns.store(nowNs, std::memory_order_relaxed);
                        t0 = nowNs;
                    }
                    const uint64_t us = static_cast<uint64_t>(nowNs - t0) / 1000ull;
                    FAST_WRITE32(o1, static_cast<uint32_t>((us * 44100ull) / 1000000ull));
                }
            }
        }

        // C-136/C-139：输入队列计数托底（PS2X_MOVIE_QALIGN=1）。探针日志与
        // 默认关的 DISP_FORCE 分支已移除。
        void movieGuardPatchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            static const bool s_qalign = []()
            {
                const char *v = std::getenv("PS2X_MOVIE_QALIGN");
                return v != nullptr && v[0] == '1' && v[1] == '\0';
            }();
            if (s_qalign && a0 >= 0x100000u && a0 < 0x2000000u && pc == 0x596318u)
            {
                const uint32_t inner = FAST_READ32(a0 + 0x1FC0u);
                if (inner >= 0x100000u && inner < 0x2000000u)
                {
                    const uint32_t qp = inner + 0x1128u + 0xCu;
                    if (FAST_READ32(qp) < 3u)
                    {
                        FAST_WRITE32(qp, 3u);
                    }
                }
            }
            switch (pc)
            {
            case 0x596318u: sub_00596318_0x596318(rdram, ctx, runtime); break;
            case 0x58A1F0u: sub_0058A1F0_0x58a1f0(rdram, ctx, runtime); break;
            case 0x590B10u: sub_00590B10_0x590b10(rdram, ctx, runtime); break;
            case 0x590728u: sub_00590728_0x590728(rdram, ctx, runtime); break;
            case 0x58AB70u: sub_0058AB70_0x58ab70(rdram, ctx, runtime); break;
            case 0x585430u: sub_00585430_0x585430(rdram, ctx, runtime); break;
            case 0x5863B8u: sub_005863B8_0x5863b8(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // 卡住诊断：定期打印内核快照（线程在等什么、哪个信号量有等待者）。
        // 只读，不改变 guest。由 0x5395B0 的既有 hook 驱动（该 hook 在影片卡住时仍每帧触发）。
        void movieTraceDumpKernel(PS2Runtime *runtime, int64_t t)
        {
            if (runtime == nullptr)
            {
                return;
            }
            static int64_t s_last = -100000;
            if (t - s_last < 2000)
            {
                return;
            }
            s_last = t;
            const EeKernelSnapshot ks = runtime->eeScheduler().snapshot();
            std::ostringstream ss;
            ss << "[kst] t=" << t << "ms run=" << ks.runningThreadId;
            for (const EeThreadSnapshot &th : ks.threads)
            {
                if (th.status == EeThreadStatus::Dormant)
                {
                    continue;
                }
                ss << "\n  [kst-t] id=" << th.id
                   << " st=" << static_cast<int>(th.status)
                   << " wait=" << static_cast<int>(th.waitReason)
                   << " wid=" << th.waitId
                   << " d=" << runtime->eeScheduler().dispatchCount(th.id)
                   << " pc=0x" << std::hex << th.pc
                   << " ra=0x" << th.ra << std::dec;
            }
            for (const EeSemaphoreSnapshot &sem : ks.semaphores)
            {
                if (sem.waiters == 0u)
                {
                    continue;
                }
                ss << "\n  [kst-s] id=" << sem.id
                   << " cnt=" << sem.count << "/" << sem.maxCount
                   << " waiters=" << sem.waiters;
            }
            ss << std::endl;
            RUNTIME_LOG(ss.str());
        }

        void movieTraceTick(uint8_t *rdram, PS2Runtime *runtime)
        {
            const MovieTraceConfig &cfg = movieTraceConfig();
            {
                const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch()).count();
                static const int64_t s_kst0 = nowMs;
                movieTraceDumpKernel(runtime, nowMs - s_kst0);
            }
            if (cfg.sampleAddrs.empty() && cfg.regions.empty())
            {
                return;
            }
            static std::mutex s_mutex;
            std::lock_guard<std::mutex> lock(s_mutex);
            MovieTraceState &st = g_movieTrace;
            const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count();
            if (!st.started)
            {
                st.started = true;
                st.t0 = now;
            }
            const int64_t t = now - st.t0;
            ++st.tick;

            if (!cfg.sampleAddrs.empty() && t - st.lastSampleMs >= 1000 / cfg.sampleHz)
            {
                st.lastSampleMs = t;
                std::ostringstream ss;
                ss << "[samp] t=" << t << "ms f=" << st.tick;
                for (uint32_t addr : cfg.sampleAddrs)
                {
                    ss << " 0x" << std::hex << addr << "=0x" << FAST_READ32(addr) << std::dec;
                }
                ss << std::endl;
                RUNTIME_LOG(ss.str());
            }

            if (!cfg.regions.empty() && t - st.lastSnapMs >= 1000 / cfg.snapHz)
            {
                st.lastSnapMs = t;
                if (!st.snapHeaderWritten)
                {
                    movieTraceOpenSnapFile(st, cfg);
                }
                if (st.snapFile != nullptr)
                {
                    const uint64_t stamp = static_cast<uint64_t>(t);
                    const uint32_t frame = static_cast<uint32_t>(st.tick);
                    std::fwrite(&stamp, sizeof(stamp), 1, st.snapFile);
                    std::fwrite(&frame, sizeof(frame), 1, st.snapFile);
                    for (const auto &region : cfg.regions)
                    {
                        std::fwrite(&rdram[region.first], 1, region.second, st.snapFile);
                    }
                    std::fflush(st.snapFile);
                }
            }
        }

        void installMovieAudioRingHooks(PS2Runtime *runtime)
        {
            static std::atomic<bool> s_installed{false};
            bool expected = false;
            if (!s_installed.compare_exchange_strong(expected, true))
            {
                return;
            }
            const bool submitOk = runtime->replaceFunction(0x5632E0u, &movieAudioRingSubmitHook) &&
                                  runtime->replaceFunction(0x563480u, &movieAudioRingSubmitHook);
            const bool releaseOk = runtime->replaceFunction(0x5636A0u, &movieAudioRingReleaseHook);
            const bool publishOk = runtime->replaceFunction(0x5634D0u, &movieRingPublishHook) &&
                                   runtime->replaceFunction(0x563650u, &movieRingPublishHook);
            const bool patchOk = runtime->replaceFunction(0x59CAF0u, &movieClockCalcPatchHook) &&
                                 runtime->replaceFunction(0x549738u, &movieAudioClockPatchHook) &&
                                 runtime->replaceFunction(0x596318u, &movieGuardPatchHook) &&
                                 runtime->replaceFunction(0x58A1F0u, &movieGuardPatchHook) &&
                                 runtime->replaceFunction(0x590B10u, &movieGuardPatchHook) &&
                                 runtime->replaceFunction(0x590728u, &movieGuardPatchHook) &&
                                 runtime->replaceFunction(0x58AB70u, &movieGuardPatchHook) &&
                                 runtime->replaceFunction(0x585430u, &movieGuardPatchHook) &&
                                 runtime->replaceFunction(0x5863B8u, &movieGuardPatchHook);
            (void)patchOk;
            RUNTIME_LOG("[ring-hook] audioSlots=slot4(0x7AE860)|slot5(0x7AE8A0)"
                        << " claim=" << submitOk
                        << " publish=" << publishOk
                        << " rollback=" << releaseOk
                        << " patch=" << (movieRingPatchEnabled() ? 1 : 0)
                        << " topoff=" << (movieRingTopOffEnabled() ? 1 : 0)
                        << " enq=" << (movieRingEnqueueEnabled() ? 1 : 0)
                        << " audioSrc=" << (movieAudioFromRing() ? "ring" : "pss")
                        << std::dec << std::endl);
        }
    }

    namespace
    {
        struct MpegDecodedFrame
        {
            int width = 0;
            int height = 0;
            int repeatPict = 0;
            int64_t pts90k = -1;
            std::vector<uint8_t> rgba;
        };

#if PS2X_HAS_FFMPEG
        std::string ffmpegErrorString(int err)
        {
            std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
            if (av_strerror(err, buffer.data(), buffer.size()) < 0)
            {
                return "unknown FFmpeg error";
            }
            return std::string(buffer.data());
        }

        void configureFfmpegLogLevel()
        {
            static std::once_flag s_once;
            std::call_once(s_once, []
                           {
#if AGRESSIVE_LOGS
                               av_log_set_level(AV_LOG_WARNING);
#else
                               av_log_set_level(AV_LOG_ERROR);
#endif
                           });
        }

        class MpegFfmpegDecoder
        {
        public:
            MpegFfmpegDecoder() = default;

            ~MpegFfmpegDecoder()
            {
                reset();
            }

            MpegFfmpegDecoder(const MpegFfmpegDecoder &) = delete;
            MpegFfmpegDecoder &operator=(const MpegFfmpegDecoder &) = delete;

            bool feed(const uint8_t *data, size_t size, std::deque<MpegDecodedFrame> &frames, int64_t pts90k = -1, int64_t dts90k = -1)
            {
                if (!data || size == 0)
                {
                    return true;
                }

                if (!ensureInitialized())
                {
                    return false;
                }

                static uint32_t s_feedLogCount = 0u;
                const bool shouldLog = (s_feedLogCount < 32u);
                if (shouldLog)
                    ++s_feedLogCount;

                size_t totalParsed = 0u;
                size_t totalPacketsSent = 0u;
                size_t framesBefore = frames.size();

                const uint8_t *cursor = data;
                size_t remaining = size;
                int64_t parserPts = pts90k >= 0 ? pts90k : AV_NOPTS_VALUE;
                int64_t parserDts = dts90k >= 0 ? dts90k : AV_NOPTS_VALUE;
                while (remaining > 0)
                {
                    uint8_t *packetData = nullptr;
                    int packetSize = 0;
                    const int chunk = static_cast<int>(std::min<size_t>(
                        remaining, static_cast<size_t>(std::numeric_limits<int>::max())));
                    const int used = av_parser_parse2(
                        m_parser,
                        m_codecCtx,
                        &packetData,
                        &packetSize,
                        cursor,
                        chunk,
                        parserPts,
                        parserDts,
                        0);
                    if (used < 0)
                    {
                        std::cerr << "[MPEG] parser failed: " << ffmpegErrorString(used) << std::endl;
                        return false;
                    }
                    if (used == 0 && packetSize == 0)
                    {
                        break;
                    }

                    totalParsed += static_cast<size_t>(used);
                    cursor += used;
                    remaining -= static_cast<size_t>(used);

                    if (used > 0)
                    {
                        parserPts = AV_NOPTS_VALUE;
                        parserDts = AV_NOPTS_VALUE;
                    }

                    if (packetSize > 0)
                    {
                        ++totalPacketsSent;
                        if (!sendPacket(packetData, static_cast<size_t>(packetSize), frames, m_parser->pts, m_parser->dts))
                        {
                            return false;
                        }
                    }
                }

                if (shouldLog)
                {
                    PS2_IF_AGRESSIVE_LOGS({
                        std::cerr << "[MPEG:feed] inSize=" << size
                                  << " parsed=" << totalParsed
                                  << " packets=" << totalPacketsSent
                                  << " newFrames=" << (frames.size() - framesBefore)
                                  << " totalFrames=" << frames.size()
                                  << std::endl;
                    });
                }

                return true;
            }

            bool flush(std::deque<MpegDecodedFrame> &frames)
            {
                if (!m_initialized || m_drained)
                {
                    return true;
                }

                if (m_parser)
                {
                    uint8_t *packetData = nullptr;
                    int packetSize = 0;
                    const int used = av_parser_parse2(
                        m_parser,
                        m_codecCtx,
                        &packetData,
                        &packetSize,
                        nullptr,
                        0,
                        AV_NOPTS_VALUE,
                        AV_NOPTS_VALUE,
                        0);
                    (void)used;
                    if (packetSize > 0 && !sendPacket(packetData, static_cast<size_t>(packetSize), frames, m_parser->pts, m_parser->dts))
                    {
                        return false;
                    }
                }

                const int sendRet = avcodec_send_packet(m_codecCtx, nullptr);
                if (sendRet < 0 && sendRet != AVERROR_EOF)
                {
                    std::cerr << "[MPEG] decoder flush failed: " << ffmpegErrorString(sendRet) << std::endl;
                    return false;
                }

                const bool ok = receiveFrames(frames);
                m_drained = true;
                return ok;
            }

            void reset()
            {
                if (m_swsCtx)
                {
                    sws_freeContext(m_swsCtx);
                    m_swsCtx = nullptr;
                }
                if (m_frame)
                {
                    av_frame_free(&m_frame);
                }
                if (m_packet)
                {
                    av_packet_free(&m_packet);
                }
                if (m_codecCtx)
                {
                    avcodec_free_context(&m_codecCtx);
                }
                if (m_parser)
                {
                    av_parser_close(m_parser);
                    m_parser = nullptr;
                }

                m_swsWidth = 0;
                m_swsHeight = 0;
                m_swsFormat = AV_PIX_FMT_NONE;
                m_initialized = false;
                m_drained = false;
            }

        private:
            bool ensureInitialized()
            {
                if (m_initialized)
                {
                    return true;
                }

                configureFfmpegLogLevel();

                const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
                if (!codec)
                {
                    std::cerr << "[MPEG] FFmpeg MPEG-2 decoder not found." << std::endl;
                    return false;
                }

                m_parser = av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
                if (!m_parser)
                {
                    std::cerr << "[MPEG] FFmpeg MPEG-video parser not found." << std::endl;
                    return false;
                }

                m_codecCtx = avcodec_alloc_context3(codec);
                m_frame = av_frame_alloc();
                m_packet = av_packet_alloc();
                if (!m_codecCtx || !m_frame || !m_packet)
                {
                    std::cerr << "[MPEG] failed to allocate FFmpeg decoder state." << std::endl;
                    reset();
                    return false;
                }

                m_codecCtx->thread_count = 1;
                m_codecCtx->pkt_timebase = AVRational{1, 90000};
                // feedElementaryStream() does not create the decoder until a valid
                // MPEG sequence header has been found.  Dropping non-key pictures
                // here therefore throws away real presentation frames and makes
                // movies finish early once the EE is fast enough to drain them.
                m_codecCtx->skip_frame = AVDISCARD_DEFAULT;
                m_codecCtx->err_recognition = 0;
                const int ret = avcodec_open2(m_codecCtx, codec, nullptr);
                if (ret < 0)
                {
                    std::cerr << "[MPEG] failed to open MPEG decoder: " << ffmpegErrorString(ret) << std::endl;
                    reset();
                    return false;
                }

                m_initialized = true;
                m_drained = false;
                return true;
            }

            bool sendPacket(const uint8_t *data,
                            size_t size,
                            std::deque<MpegDecodedFrame> &frames,
                            int64_t pts = AV_NOPTS_VALUE,
                            int64_t dts = AV_NOPTS_VALUE)
            {
                if (!data || size == 0)
                {
                    return true;
                }

                av_packet_unref(m_packet);
                const int allocRet = av_new_packet(m_packet, static_cast<int>(size));
                if (allocRet < 0)
                {
                    std::cerr << "[MPEG] failed to allocate packet: " << ffmpegErrorString(allocRet) << std::endl;
                    return false;
                }
                std::memcpy(m_packet->data, data, size);
                m_packet->pts = pts;
                m_packet->dts = dts;

                int ret = avcodec_send_packet(m_codecCtx, m_packet);
                if (ret == AVERROR(EAGAIN))
                {
                    if (!receiveFrames(frames))
                    {
                        av_packet_unref(m_packet);
                        return false;
                    }
                    ret = avcodec_send_packet(m_codecCtx, m_packet);
                }
                av_packet_unref(m_packet);
                if (ret < 0 && ret != AVERROR(EAGAIN))
                {
                    static uint32_t s_rejectedPacketLogCount = 0u;
                    if (s_rejectedPacketLogCount < 32u)
                    {
                        std::cerr << "[MPEG] decoder rejected packet, dropping: "
                                  << ffmpegErrorString(ret) << std::endl;
                        ++s_rejectedPacketLogCount;
                    }
                    return true;
                }

                return receiveFrames(frames);
            }

            bool receiveFrames(std::deque<MpegDecodedFrame> &frames)
            {
                while (true)
                {
                    const int ret = avcodec_receive_frame(m_codecCtx, m_frame);
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                    {
                        return true;
                    }
                    if (ret < 0)
                    {
                        static uint32_t s_receiveErrorLogCount = 0u;
                        if (s_receiveErrorLogCount < 32u)
                        {
                            std::cerr << "[MPEG] decoder receive failed, dropping: "
                                      << ffmpegErrorString(ret) << std::endl;
                            ++s_receiveErrorLogCount;
                        }
                        return true;
                    }

                    if (!convertFrame(frames))
                    {
                        av_frame_unref(m_frame);
                        return false;
                    }
                    av_frame_unref(m_frame);
                }
            }

            bool convertFrame(std::deque<MpegDecodedFrame> &frames)
            {
                const int width = m_frame->width;
                const int height = m_frame->height;
                const AVPixelFormat srcFormat = static_cast<AVPixelFormat>(m_frame->format);
                if (width <= 0 || height <= 0 || srcFormat == AV_PIX_FMT_NONE)
                {
                    return false;
                }

                if (!m_swsCtx ||
                    m_swsWidth != width ||
                    m_swsHeight != height ||
                    m_swsFormat != srcFormat)
                {
                    if (m_swsCtx)
                    {
                        sws_freeContext(m_swsCtx);
                        m_swsCtx = nullptr;
                    }
                    m_swsCtx = sws_getContext(
                        width,
                        height,
                        srcFormat,
                        width,
                        height,
                        AV_PIX_FMT_RGBA,
                        SWS_BILINEAR,
                        nullptr,
                        nullptr,
                        nullptr);
                    if (!m_swsCtx)
                    {
                        std::cerr << "[MPEG] failed to create FFmpeg scaler." << std::endl;
                        return false;
                    }
                    m_swsWidth = width;
                    m_swsHeight = height;
                    m_swsFormat = srcFormat;
                }

                MpegDecodedFrame decoded;
                decoded.width = width;
                decoded.height = height;
                decoded.repeatPict = std::max(0, m_frame->repeat_pict);
                decoded.pts90k = m_frame->best_effort_timestamp != AV_NOPTS_VALUE
                                     ? m_frame->best_effort_timestamp
                                     : -1;
                decoded.rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);

                uint8_t *dstData[4] = {decoded.rgba.data(), nullptr, nullptr, nullptr};
                int dstLinesize[4] = {width * 4, 0, 0, 0};
                const int scaledRows = sws_scale(
                    m_swsCtx,
                    m_frame->data,
                    m_frame->linesize,
                    0,
                    height,
                    dstData,
                    dstLinesize);
                if (scaledRows <= 0)
                {
                    std::cerr << "[MPEG] FFmpeg scaler produced no rows." << std::endl;
                    return false;
                }

                frames.push_back(std::move(decoded));
                return true;
            }

            AVCodecParserContext *m_parser = nullptr;
            AVCodecContext *m_codecCtx = nullptr;
            AVFrame *m_frame = nullptr;
            AVPacket *m_packet = nullptr;
            SwsContext *m_swsCtx = nullptr;
            int m_swsWidth = 0;
            int m_swsHeight = 0;
            AVPixelFormat m_swsFormat = AV_PIX_FMT_NONE;
            bool m_initialized = false;
            bool m_drained = false;
        };
#else
        // TODO
        class MpegFfmpegDecoder
        {
        public:
            bool feed(const uint8_t *, size_t, std::deque<MpegDecodedFrame> &, int64_t = -1, int64_t = -1)
            {
                static bool s_warnedNoFfmpeg = false;
                if (!s_warnedNoFfmpeg)
                {
                    std::cerr << "[MPEG] runtime built without FFmpeg; MPEG video decode is disabled." << std::endl;
                    s_warnedNoFfmpeg = true;
                }
                return false;
            }

            bool flush(std::deque<MpegDecodedFrame> &)
            {
                return true;
            }

            void reset() {}
        };
#endif

        struct MpegRegisteredCallback
        {
            uint32_t type = 0u;
            uint32_t streamId = 0u;
            uint32_t func = 0u;
            uint32_t data = 0u;
            uint32_t handle = 0u;
            bool stream = false;
        };

        constexpr uint64_t kPictureClockOne = 1ull << 32u;
        // NTSC-style fields at ~59.94 Hz to keep MPEG timing yet (29.97 fps).
        constexpr uint64_t kDefaultPictureIntervalQ32 = 2ull * kPictureClockOne;
        constexpr size_t kMpegTimingScanLimit = 4096u;
        constexpr size_t kMaxDecodedPicturesAhead = 8u;

        struct MpegPlaybackState
        {
            uint32_t picturesServed = 0u;
            uint32_t width = 320u;
            uint32_t height = 240u;
            uint32_t decodeMode = 0u;
            uint32_t imageBufferAddr = 0u;
            bool sawInput = false;
            bool sawSequenceEnd = false;
            bool streamEnded = false;
            bool decoderFailed = false;
            uint64_t cdStreamGeneration = 0u;
            bool waitingForVideoSequenceHeader = true;
            std::vector<uint8_t> videoSequenceSyncBuffer;
            std::vector<uint8_t> pssBuffer;
            std::vector<uint32_t> pssGuestAddrs;
            std::deque<MpegDecodedFrame> decodedFrames;
            std::unique_ptr<MpegFfmpegDecoder> decoder;
            uint8_t frameRateCode = 0u;
            uint8_t frameRateExtensionN = 0u;
            uint8_t frameRateExtensionD = 0u;
            bool hasFrameRateExtension = false;
            std::vector<uint8_t> videoTimingScanBuffer;
            uint64_t pictureIntervalQ32 = kDefaultPictureIntervalQ32;
            uint64_t nextPictureTickQ32 = std::numeric_limits<uint64_t>::max();
            uint64_t presentationEndTickQ32 = std::numeric_limits<uint64_t>::max();
            int64_t firstPresentedPts90k = -1;
            uint64_t ptsPresentationBaseTickQ32 = 0u;
            uint32_t pendingGuestDecodeAcks = 0u;
            bool endLatchSignaled = false;
        };

        struct MpegStreamCallbackEvent
        {
            uint32_t mpegAddr = 0u;
            uint32_t streamType = 0u;
            uint32_t dataAddr = 0u;
            uint32_t len = 0u;
            uint64_t pts = 0xFFFFFFFFFFFFFFFFull;
            uint64_t dts = 0xFFFFFFFFFFFFFFFFull;
            std::vector<MpegRegisteredCallback> callbacks;
        };

        struct MpegStubState
        {
            bool initialized = false;
            uint32_t nextCallbackHandle = 1u;
            uint64_t cdStreamGeneration = 0u;
            uint64_t cdStreamBytesProduced = 0u;
            uint64_t cdStreamBytesDemuxed = 0u;
            bool cdStreamEofPending = false;
            bool currentCdStreamEofSeen = false;
            uint32_t feedEsTraceCount = 0u;
            uint32_t demuxPssTraceCount = 0u;
            uint32_t demuxRingTraceCount = 0u;
            uint32_t getPictureWaitTraceCount = 0u;
            uint32_t pictureTraceCount = 0u;
            uint32_t isEndTraceCount = 0u;
            std::unordered_map<uint32_t, std::vector<MpegRegisteredCallback>> callbacksByMpeg;
            std::unordered_map<uint32_t, MpegPlaybackState> playbackByMpeg;
        };

        std::mutex g_mpeg_stub_mutex;
        constexpr uint32_t kMpegPictureWaitType = 1u;
        MpegStubState g_mpeg_stub_state;
        // [EXPERIMENT] 影片播放器使用的"解码完成"信号量 id（从 WaitSema 观察到）。
        std::atomic<int> g_movieSemaId{-1};

        // TODO this resolution should follow runtime resolution
        constexpr uint32_t kStubMovieWidth = 320u;
        constexpr uint32_t kStubMovieHeight = 240u;
        constexpr uint32_t kMpegStrM2V = 0u;
        constexpr uint32_t kMpegStrPCM = 1u;
        constexpr uint32_t kMpegStrADPCM = 2u;
        constexpr uint8_t kMpegPackHeader = 0xBAu;
        constexpr uint8_t kMpegSystemHeader = 0xBBu;
        constexpr uint8_t kMpegProgramEnd = 0xB9u;
        constexpr uint8_t kMpegSequenceEnd = 0xB7u;
        constexpr uint8_t kMpegPrivateStream1 = 0xBDu;
        constexpr size_t kStartCodeNotFound = std::numeric_limits<size_t>::max();
        constexpr uint32_t kMpegCallbackDataSize = 0x20u;

        uint64_t mpegPictureIntervalQ32(uint8_t frameRateCode, uint8_t frameRateExtensionN = 0u, uint8_t frameRateExtensionD = 0u)
        {
            uint64_t frameRateNumerator = 0u;
            uint64_t frameRateDenominator = 1u;
            switch (frameRateCode)
            {
            case 1u:
                frameRateNumerator = 24000u;
                frameRateDenominator = 1001u;
                break;
            case 2u:
                frameRateNumerator = 24u;
                break;
            case 3u:
                frameRateNumerator = 25u;
                break;
            case 4u:
                frameRateNumerator = 30000u;
                frameRateDenominator = 1001u;
                break;
            case 5u:
                frameRateNumerator = 30u;
                break;
            case 6u:
                frameRateNumerator = 50u;
                break;
            case 7u:
                frameRateNumerator = 60000u;
                frameRateDenominator = 1001u;
                break;
            case 8u:
                frameRateNumerator = 60u;
                break;
            default:
                return 0u;
            }

            const uint64_t extensionNumerator = static_cast<uint64_t>(frameRateExtensionN) + 1u;
            const uint64_t extensionDenominator = static_cast<uint64_t>(frameRateExtensionD) + 1u;
            const uint64_t denominator = 1001u * frameRateNumerator * extensionNumerator;
            const uint64_t numerator = (60000u * frameRateDenominator * extensionDenominator) << 32u;
            return std::max(kPictureClockOne, (numerator + denominator / 2u) / denominator);
        }

        uint32_t readMpegBits(const uint8_t *data, size_t bitOffset, uint32_t bitCount)
        {
            uint32_t value = 0u;
            for (uint32_t bit = 0u; bit < bitCount; ++bit)
            {
                const size_t absoluteBit = bitOffset + bit;
                const uint8_t source = data[absoluteBit >> 3u];
                value = (value << 1u) | ((source >> (7u - static_cast<uint32_t>(absoluteBit & 7u))) & 1u);
            }
            return value;
        }

        void updateMpegPictureTiming(MpegPlaybackState &playback, const uint8_t *data, size_t size)
        {
            if (!data || size == 0u)
            {
                return;
            }

            playback.videoTimingScanBuffer.insert(playback.videoTimingScanBuffer.end(), data, data + size);
            if (playback.videoTimingScanBuffer.size() > kMpegTimingScanLimit)
            {
                const size_t discard = playback.videoTimingScanBuffer.size() - kMpegTimingScanLimit;
                playback.videoTimingScanBuffer.erase(playback.videoTimingScanBuffer.begin(), playback.videoTimingScanBuffer.begin() + static_cast<std::ptrdiff_t>(discard));
            }

            const std::vector<uint8_t> &buffer = playback.videoTimingScanBuffer;
            size_t lastSequenceHeader = kStartCodeNotFound;
            for (size_t i = 0u; i + 7u < buffer.size(); ++i)
            {
                if (buffer[i + 0u] == 0x00u &&
                    buffer[i + 1u] == 0x00u &&
                    buffer[i + 2u] == 0x01u &&
                    buffer[i + 3u] == 0xB3u)
                {
                    const uint8_t frameRateCode = buffer[i + 7u] & 0x0Fu;
                    if (mpegPictureIntervalQ32(frameRateCode) != 0u)
                    {
                        lastSequenceHeader = i;
                    }
                }
            }

            if (lastSequenceHeader == kStartCodeNotFound)
            {
                return;
            }

            playback.frameRateCode = buffer[lastSequenceHeader + 7u] & 0x0Fu;
            playback.frameRateExtensionN = 0u;
            playback.frameRateExtensionD = 0u;
            playback.hasFrameRateExtension = false;
            playback.pictureIntervalQ32 = mpegPictureIntervalQ32(playback.frameRateCode);

            for (size_t i = lastSequenceHeader + 8u; i + 9u < buffer.size(); ++i)
            {
                if (buffer[i + 0u] != 0x00u ||
                    buffer[i + 1u] != 0x00u ||
                    buffer[i + 2u] != 0x01u)
                {
                    continue;
                }

                if (buffer[i + 3u] == 0xB3u)
                {
                    break;
                }
                if (buffer[i + 3u] != 0xB5u)
                {
                    continue;
                }

                const uint8_t *extension = buffer.data() + i + 4u;
                if (readMpegBits(extension, 0u, 4u) != 1u)
                {
                    continue;
                }

                playback.frameRateExtensionN = static_cast<uint8_t>(readMpegBits(extension, 41u, 2u));
                playback.frameRateExtensionD = static_cast<uint8_t>(readMpegBits(extension, 43u, 5u));
                playback.hasFrameRateExtension = true;
                playback.pictureIntervalQ32 = mpegPictureIntervalQ32(
                    playback.frameRateCode,
                    playback.frameRateExtensionN,
                    playback.frameRateExtensionD);
                break;
            }

            if (playback.pictureIntervalQ32 == 0u)
            {
                playback.pictureIntervalQ32 = kDefaultPictureIntervalQ32;
            }
        }

        uint64_t decodedFrameIntervalQ32(const MpegPlaybackState &playback,
                                         const MpegDecodedFrame &frame)
        {
            const uint64_t base = playback.pictureIntervalQ32 != 0u
                                      ? playback.pictureIntervalQ32
                                      : kDefaultPictureIntervalQ32;
            const uint64_t fields = static_cast<uint64_t>(2 + std::max(0, frame.repeatPict));
            return std::max(kPictureClockOne, (base * fields + 1u) / 2u);
        }

        constexpr uint64_t kMpegPtsWrap = 1ull << 33u;
        constexpr uint64_t kMpegPtsHalfWrap = 1ull << 32u;

        int64_t mpegPtsDelta90k(int64_t fromPts, int64_t toPts)
        {
            if (fromPts < 0 || toPts < 0)
            {
                return 0;
            }

            uint64_t from = static_cast<uint64_t>(fromPts) & (kMpegPtsWrap - 1u);
            uint64_t to = static_cast<uint64_t>(toPts) & (kMpegPtsWrap - 1u);
            uint64_t delta = (to - from) & (kMpegPtsWrap - 1u);
            if (delta >= kMpegPtsHalfWrap)
            {
                return -static_cast<int64_t>(kMpegPtsWrap - delta);
            }
            return static_cast<int64_t>(delta);
        }

        uint64_t mpegPtsDeltaToVSyncQ32(uint64_t delta90k)
        {
            // 90 kHz MPEG clock -> NTSC field clock (60000/1001 Hz):
            // fields = pts * 60000 / (90000 * 1001) = pts * 2 / 3003.
            constexpr uint64_t kPtsDivisor = 3003u;
            const uint64_t whole = delta90k / kPtsDivisor;
            const uint64_t remainder = delta90k % kPtsDivisor;
            const uint64_t wholeQ32 = whole * 2u * kPictureClockOne;
            const uint64_t remainderQ32 = ((remainder * 2u * kPictureClockOne) + kPtsDivisor / 2u) / kPtsDivisor;
            return wholeQ32 + remainderQ32;
        }

        uint64_t presentationTickForFrame(MpegPlaybackState &playback, const MpegDecodedFrame &frame, uint64_t currentTickQ32)
        {
            if (frame.pts90k < 0)
            {
                if (playback.nextPictureTickQ32 == std::numeric_limits<uint64_t>::max())
                {
                    playback.nextPictureTickQ32 = currentTickQ32;
                }
                return playback.nextPictureTickQ32;
            }

            if (playback.firstPresentedPts90k < 0)
            {
                playback.firstPresentedPts90k = frame.pts90k;
                playback.ptsPresentationBaseTickQ32 = currentTickQ32;
                return currentTickQ32;
            }

            const int64_t delta = mpegPtsDelta90k(playback.firstPresentedPts90k, frame.pts90k);
            if (delta >= 0)
            {
                return playback.ptsPresentationBaseTickQ32 + mpegPtsDeltaToVSyncQ32(static_cast<uint64_t>(delta));
            }

            const uint64_t backwards = mpegPtsDeltaToVSyncQ32(static_cast<uint64_t>(-delta));
            return playback.ptsPresentationBaseTickQ32 > backwards
                       ? playback.ptsPresentationBaseTickQ32 - backwards
                       : 0u;
        }

        uint32_t align16(uint32_t value)
        {
            return (value + 15u) & ~15u;
        }

        uint32_t readStackArg(uint8_t *rdram, R5900Context *ctx, uint32_t offset)
        {
            if (!rdram || !ctx)
            {
                return 0u;
            }
            return FAST_READ32(getRegU32(ctx, 29) + offset);
        }

        uint32_t readAbiArg4(uint8_t *rdram, R5900Context *ctx)
        {
            const uint32_t regArg = getRegU32(ctx, 8);
            if (regArg != 0u)
            {
                return regArg;
            }
            return readStackArg(rdram, ctx, 0x10u);
        }

        MpegPlaybackState &getPlaybackState(uint32_t mpegAddr)
        {
            return g_mpeg_stub_state.playbackByMpeg[mpegAddr];
        }

        MpegPlaybackState makeFreshPlaybackState()
        {
            MpegPlaybackState playback{};
            playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;
            return playback;
        }

        MpegPlaybackState makeFreshPlaybackStatePreservingConfig(const MpegPlaybackState &oldPlayback)
        {
            MpegPlaybackState playback = makeFreshPlaybackState();
            playback.decodeMode = oldPlayback.decodeMode;
            playback.imageBufferAddr = oldPlayback.imageBufferAddr;
            playback.width = oldPlayback.width;
            playback.height = oldPlayback.height;
            return playback;
        }

        uint16_t readBe16(const uint8_t *p)
        {
            return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | static_cast<uint16_t>(p[1]));
        }

        bool isVideoStreamId(uint8_t streamId)
        {
            return streamId >= 0xE0u && streamId <= 0xEFu;
        }

        bool isAudioStreamId(uint8_t streamId)
        {
            return streamId == kMpegPrivateStream1 || (streamId >= 0xC0u && streamId <= 0xDFu);
        }

        bool isLengthPrefixedHeader(uint8_t streamId)
        {
            switch (streamId)
            {
            case kMpegSystemHeader:
            case 0xBCu: // program_stream_map
            case 0xBEu: // padding_stream
            case 0xBFu: // private_stream_2
            case 0xF0u: // ECM
            case 0xF1u: // EMM
            case 0xF2u: // DSMCC
            case 0xF8u: // ITU-T H.222.1 type E
            case 0xFFu: // program_stream_directory
                return true;
            default:
                return false;
            }
        }

        size_t findStartCode(const std::vector<uint8_t> &buffer, size_t from)
        {
            if (buffer.size() < 4 || from >= buffer.size() - 3u)
            {
                return kStartCodeNotFound;
            }

            for (size_t i = from; i + 3u < buffer.size(); ++i)
            {
                if (buffer[i] == 0x00u && buffer[i + 1u] == 0x00u && buffer[i + 2u] == 0x01u)
                {
                    return i;
                }
            }
            return kStartCodeNotFound;
        }

        bool containsMpegSequenceEnd(const uint8_t *data, size_t size)
        {
            if (!data || size < 4)
            {
                return false;
            }

            for (size_t i = 0; i + 3u < size; ++i)
            {
                if (data[i] == 0x00u &&
                    data[i + 1u] == 0x00u &&
                    data[i + 2u] == 0x01u &&
                    data[i + 3u] == kMpegSequenceEnd)
                {
                    return true;
                }
            }
            return false;
        }

        size_t findMpegSequenceHeader(const uint8_t *data, size_t size)
        {
            if (!data || size < 8u)
            {
                return kStartCodeNotFound;
            }

            for (size_t i = 0; i + 7u < size; ++i)
            {
                if (data[i] == 0x00u &&
                    data[i + 1u] == 0x00u &&
                    data[i + 2u] == 0x01u &&
                    data[i + 3u] == 0xB3u)
                {
                    const uint32_t width = (static_cast<uint32_t>(data[i + 4u]) << 4u) |
                                           (static_cast<uint32_t>(data[i + 5u]) >> 4u);
                    const uint32_t height = ((static_cast<uint32_t>(data[i + 5u]) & 0x0Fu) << 8u) |
                                            static_cast<uint32_t>(data[i + 6u]);
                    const uint8_t frameRateCode = data[i + 7u] & 0x0Fu;
                    if (width != 0u && height != 0u && width <= 4096u && height <= 4096u &&
                        mpegPictureIntervalQ32(frameRateCode) != 0u)
                    {
                        return i;
                    }
                }
            }
            return kStartCodeNotFound;
        }

        struct MpegPesHeader
        {
            size_t payloadOffset = 0u;
            int64_t pts90k = -1;
            int64_t dts90k = -1;
        };

        int64_t decodePesTimestamp90k(const uint8_t *p, size_t remaining)
        {
            if (!p || remaining < 5u)
            {
                return -1;
            }

            const uint64_t value =
                (static_cast<uint64_t>((p[0] >> 1u) & 0x07u) << 30u) |
                (static_cast<uint64_t>(p[1]) << 22u) |
                (static_cast<uint64_t>((p[2] >> 1u) & 0x7Fu) << 15u) |
                (static_cast<uint64_t>(p[3]) << 7u) |
                static_cast<uint64_t>((p[4] >> 1u) & 0x7Fu);
            return static_cast<int64_t>(value & (kMpegPtsWrap - 1u));
        }

        MpegPesHeader parsePesHeader(const uint8_t *packet, size_t packetSize)
        {
            MpegPesHeader result{};
            result.payloadOffset = packetSize;
            if (!packet || packetSize <= 6u)
            {
                return result;
            }

            size_t pos = 6u;
            if (packetSize >= 9u && (packet[pos] & 0xC0u) == 0x80u)
            {
                const uint8_t ptsDtsFlags = packet[pos + 1u] & 0xC0u;
                const size_t headerDataLength = static_cast<size_t>(packet[pos + 2u]);
                const size_t optionalStart = 9u;
                const size_t optionalEnd = std::min(packetSize, optionalStart + headerDataLength);
                if ((ptsDtsFlags == 0x80u || ptsDtsFlags == 0xC0u) && optionalEnd >= optionalStart + 5u)
                {
                    result.pts90k = decodePesTimestamp90k(packet + optionalStart, optionalEnd - optionalStart);
                }
                if (ptsDtsFlags == 0xC0u && optionalEnd >= optionalStart + 10u)
                {
                    result.dts90k = decodePesTimestamp90k(packet + optionalStart + 5u, optionalEnd - optionalStart - 5u);
                }
                result.payloadOffset = optionalEnd;
                return result;
            }

            // MPEG-1 PES.
            while (pos < packetSize && packet[pos] == 0xFFu)
            {
                ++pos;
            }
            if (pos + 1u < packetSize && (packet[pos] & 0xC0u) == 0x40u)
            {
                pos += 2u;
            }
            if (pos >= packetSize)
            {
                return result;
            }

            const uint8_t marker = packet[pos] & 0xF0u;
            if (marker == 0x20u && pos + 5u <= packetSize)
            {
                result.pts90k = decodePesTimestamp90k(packet + pos, packetSize - pos);
                pos += 5u;
            }
            else if (marker == 0x30u && pos + 10u <= packetSize)
            {
                result.pts90k = decodePesTimestamp90k(packet + pos, packetSize - pos);
                result.dts90k = decodePesTimestamp90k(packet + pos + 5u, packetSize - pos - 5u);
                pos += 10u;
            }
            else if (packet[pos] == 0x0Fu)
            {
                ++pos;
            }

            result.payloadOffset = std::min(packetSize, pos);
            return result;
        }

        void flushDecoderIfEnded(MpegPlaybackState &playback)
        {
            if (playback.streamEnded && playback.decoder)
            {
                playback.decoder->flush(playback.decodedFrames);
            }
        }

        void feedElementaryStream(MpegPlaybackState &playback, const uint8_t *data, size_t size, int64_t pts90k = -1, int64_t dts90k = -1)
        {
            if (!data || size == 0)
            {
                return;
            }

            const uint32_t feedEsIdx = g_mpeg_stub_state.feedEsTraceCount++;
            if (feedEsIdx < 32u)
            {
                PS2_IF_AGRESSIVE_LOGS({
                    char hexBuf[16] = {};
                    for (size_t i = 0; i < std::min<size_t>(4u, size); ++i)
                    {
                        ::snprintf(hexBuf + i * 2, 3, "%02x", data[i]);
                    }
                    std::cerr << "[MPEG:feedES] #" << feedEsIdx
                              << " size=" << size
                              << " first4=" << hexBuf
                              << " decoderFailed=" << playback.decoderFailed
                              << " waitSeq=" << playback.waitingForVideoSequenceHeader
                              << std::endl;
                });
            }

            playback.sawInput = true;
            updateMpegPictureTiming(playback, data, size);
            if (playback.waitingForVideoSequenceHeader)
            {
                playback.videoSequenceSyncBuffer.insert(
                    playback.videoSequenceSyncBuffer.end(),
                    data,
                    data + size);

                constexpr size_t kMaxVideoSequenceSyncBytes = 2u * 1024u * 1024u;
                if (playback.videoSequenceSyncBuffer.size() > kMaxVideoSequenceSyncBytes)
                {
                    const size_t keepFrom = playback.videoSequenceSyncBuffer.size() - 3u;
                    playback.videoSequenceSyncBuffer.erase(
                        playback.videoSequenceSyncBuffer.begin(),
                        playback.videoSequenceSyncBuffer.begin() + static_cast<std::ptrdiff_t>(keepFrom));
                }

                const size_t sequenceHeader = findMpegSequenceHeader(
                    playback.videoSequenceSyncBuffer.data(),
                    playback.videoSequenceSyncBuffer.size());
                if (sequenceHeader == kStartCodeNotFound)
                {
                    return;
                }

                if (sequenceHeader != 0u)
                {
                    playback.videoSequenceSyncBuffer.erase(
                        playback.videoSequenceSyncBuffer.begin(),
                        playback.videoSequenceSyncBuffer.begin() + static_cast<std::ptrdiff_t>(sequenceHeader));
                }

                data = playback.videoSequenceSyncBuffer.data();
                size = playback.videoSequenceSyncBuffer.size();
                if (playback.pictureIntervalQ32 == 0u)
                {
                    playback.pictureIntervalQ32 = kDefaultPictureIntervalQ32;
                }
                playback.nextPictureTickQ32 = std::numeric_limits<uint64_t>::max();
                playback.presentationEndTickQ32 = std::numeric_limits<uint64_t>::max();
                playback.firstPresentedPts90k = -1;
                playback.ptsPresentationBaseTickQ32 = 0u;
                playback.waitingForVideoSequenceHeader = false;
                playback.decoderFailed = false;
                playback.decoder.reset();
                playback.decodedFrames.clear();
            }

            if (containsMpegSequenceEnd(data, size))
            {
                playback.sawSequenceEnd = true;
                playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;
            }

            if (!playback.decoder)
            {
                playback.decoder = std::make_unique<MpegFfmpegDecoder>();
            }

            if (!playback.decoder->feed(data, size, playback.decodedFrames, pts90k, dts90k))
            {
                playback.decoder.reset();
                playback.waitingForVideoSequenceHeader = true;
                playback.videoSequenceSyncBuffer.clear();
                playback.decoderFailed = false;
                return;
            }

            playback.videoSequenceSyncBuffer.clear();
            flushDecoderIfEnded(playback);
        }

        void erasePssPrefix(MpegPlaybackState &playback, size_t count)
        {
            std::vector<uint8_t> &buffer = playback.pssBuffer;
            std::vector<uint32_t> &guestAddrs = playback.pssGuestAddrs;
            const size_t clamped = std::min(count, buffer.size());
            if (clamped == 0u)
            {
                return;
            }

            buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(clamped));
            if (guestAddrs.size() >= clamped)
            {
                guestAddrs.erase(guestAddrs.begin(), guestAddrs.begin() + static_cast<std::ptrdiff_t>(clamped));
            }
            else
            {
                guestAddrs.clear();
            }
        }

        std::vector<MpegRegisteredCallback> matchingStreamCallbacks(uint32_t mpegAddr, uint32_t streamType)
        {
            std::vector<MpegRegisteredCallback> out;
            auto it = g_mpeg_stub_state.callbacksByMpeg.find(mpegAddr);
            if (it == g_mpeg_stub_state.callbacksByMpeg.end())
            {
                return out;
            }

            for (const MpegRegisteredCallback &callback : it->second)
            {
                if (callback.stream && callback.type == streamType)
                {
                    out.push_back(callback);
                }
            }
            return out;
        }

        void queueStreamCallbackEvent(uint32_t mpegAddr,
                                      uint32_t streamType,
                                      uint32_t dataAddr,
                                      uint32_t len,
                                      std::vector<MpegStreamCallbackEvent> &callbackEvents,
                                      int64_t pts90k = -1,
                                      int64_t dts90k = -1)
        {
            // [audio-probe] SFD/OP 的音频包统计：与 criadxi（BGM）分开记，
            // 用来确认 OP 的声音到底走哪条链路、量有多大。
            if (streamType == kMpegStrADPCM || streamType == kMpegStrPCM)
            {
                static std::atomic<uint64_t> s_audioEvents{0u};
                static std::atomic<uint64_t> s_audioBytes{0u};
                static std::atomic<int64_t> s_lastReportNs{0};
                const uint64_t events = ++s_audioEvents;
                const uint64_t bytes = (s_audioBytes += len);
                const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count();
                int64_t last = s_lastReportNs.load(std::memory_order_relaxed);
                if (last == 0)
                {
                    s_lastReportNs.store(nowNs, std::memory_order_relaxed);
                }
                else if (nowNs - last >= 2000000000LL &&
                         s_lastReportNs.compare_exchange_strong(last, nowNs))
                {
                    std::fprintf(stderr, "[audio] sfdPkts=%llu sfdKB=%llu\n",
                                 (unsigned long long)events, (unsigned long long)(bytes >> 10));
                    std::fflush(stderr);
                }
            }
            MpegStreamCallbackEvent event{};
            event.mpegAddr = mpegAddr;
            event.streamType = streamType;
            event.dataAddr = dataAddr;
            event.len = len;
            event.pts = pts90k >= 0 ? static_cast<uint64_t>(pts90k) : 0xFFFFFFFFFFFFFFFFull;
            event.dts = dts90k >= 0 ? static_cast<uint64_t>(dts90k) : 0xFFFFFFFFFFFFFFFFull;
            event.callbacks = matchingStreamCallbacks(mpegAddr, streamType);
            if (!event.callbacks.empty())
            {
                callbackEvents.push_back(std::move(event));
            }
        }

        void processPssBuffer(uint32_t mpegAddr,
                              MpegPlaybackState &playback,
                              std::vector<MpegStreamCallbackEvent> &callbackEvents,
                              bool &audioFed,
                              bool finalChunk = false)
        {
            std::vector<uint8_t> &buffer = playback.pssBuffer;
            // 只有第一个 mpeg 上下文负责喂宿主音频；本调用内所有音频包都要喂。
            const bool feedAudioInThisCall = !audioFed;

            while (true)
            {
                if (playback.streamEnded)
                {
                    erasePssPrefix(playback, buffer.size());
                    return;
                }

                const size_t start = findStartCode(buffer, 0u);
                if (start == kStartCodeNotFound)
                {
                    if (finalChunk)
                    {
                        erasePssPrefix(playback, buffer.size());
                        return;
                    }
                    if (buffer.size() > 3u)
                    {
                        erasePssPrefix(playback, buffer.size() - 3u);
                    }
                    return;
                }

                if (start > 0u)
                {
                    erasePssPrefix(playback, start);
                }

                if (buffer.size() < 4u)
                {
                    return;
                }

                const uint8_t streamId = buffer[3u];

                // [audio-probe] OP/SFD 里到底有哪些 PES 流、各出现多少次：
                // 用来确认"OP 没有音频包"是数据里真没有，还是我们的解析漏了。
                {
                    static std::mutex s_idMutex;
                    static std::array<uint32_t, 256> s_idCount{};
                    std::lock_guard<std::mutex> lock(s_idMutex);
                    if (s_idCount[streamId]++ < 4u)
                    {
                        std::fprintf(stderr, "[mpeg:pss] id=0x%02x n=%u pktLen=%u buf=%zu\n",
                                     streamId, s_idCount[streamId] - 1u,
                                     readBe16(buffer.data() + 4u), buffer.size());
                        // 私有流（0xBD..0xC1）很可能是音频：dump 载荷头，区分 PS2 ADPCM / MPEG 音频。
                        if (streamId >= 0xBDu && streamId <= 0xC1u && buffer.size() >= 22u)
                        {
                            std::fprintf(stderr, "[mpeg:pss]   head:");
                            for (size_t i = 6u; i < 22u; ++i)
                                std::fprintf(stderr, " %02x", buffer[i]);
                            std::fprintf(stderr, "\n");
                        }
                        std::fflush(stderr);
                    }
                }

                if (streamId == kMpegProgramEnd)
                {
                    playback.streamEnded = true;
                    playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;
                    ps2x::movie_audio::reset();
                    flushDecoderIfEnded(playback);
                    erasePssPrefix(playback, buffer.size());
                    return;
                }

                if (streamId == kMpegPackHeader)
                {
                    if (buffer.size() < 12u)
                    {
                        if (finalChunk)
                        {
                            erasePssPrefix(playback, buffer.size());
                        }
                        return;
                    }

                    size_t packSize = 12u;
                    if ((buffer[4u] & 0xC0u) == 0x40u)
                    {
                        if (buffer.size() < 14u)
                        {
                            if (finalChunk)
                            {
                                erasePssPrefix(playback, buffer.size());
                            }
                            return;
                        }
                        packSize = 14u + static_cast<size_t>(buffer[13u] & 0x07u);
                    }
                    if (buffer.size() < packSize)
                    {
                        if (finalChunk)
                        {
                            erasePssPrefix(playback, buffer.size());
                        }
                        return;
                    }
                    erasePssPrefix(playback, packSize);
                    continue;
                }

                if (buffer.size() < 6u)
                {
                    if (finalChunk)
                    {
                        erasePssPrefix(playback, buffer.size());
                    }
                    return;
                }

                const uint16_t packetLength = readBe16(buffer.data() + 4u);
                if (isLengthPrefixedHeader(streamId))
                {
                    const size_t packetEnd = 6u + static_cast<size_t>(packetLength);
                    if (buffer.size() < packetEnd)
                    {
                        if (finalChunk)
                        {
                            erasePssPrefix(playback, buffer.size());
                        }
                        return;
                    }
                    erasePssPrefix(playback, packetEnd);
                    continue;
                }

                size_t packetEnd = 0u;
                if (packetLength != 0u)
                {
                    packetEnd = 6u + static_cast<size_t>(packetLength);
                    if (buffer.size() < packetEnd)
                    {
                        if (!finalChunk)
                        {
                            return;
                        }
                        packetEnd = buffer.size();
                    }
                }
                else
                {
                    const size_t next = findStartCode(buffer, 6u);
                    if (next == kStartCodeNotFound)
                    {
                        if (!finalChunk)
                        {
                            return;
                        }
                        packetEnd = buffer.size();
                    }
                    else
                    {
                        packetEnd = next;
                    }
                }

                // [psspay] 负载长度探针：确认主机在卡死前是否只投递了“残片”（docs §20.36）。
                // 只对音视频负载、且只在小负载或每 400 包时打印，输出量可控。
                if (isVideoStreamId(streamId) || isAudioStreamId(streamId))
                {
                    static std::atomic<uint32_t> s_pay{0u};
                    const uint32_t np = s_pay.fetch_add(1u);
                    const MpegPesHeader ph = parsePesHeader(buffer.data(), packetEnd);
                    const size_t plen = (ph.payloadOffset < packetEnd) ? (packetEnd - ph.payloadOffset) : 0u;
                    if (plen < 0x100u || (np % 400u) == 0u)
                    {
                        RUNTIME_LOG("[psspay] n=" << std::dec << np
                                                  << (isVideoStreamId(streamId) ? " vid" : " aud")
                                                  << " len=0x" << std::hex << plen
                                                  << " pkt=0x" << packetEnd
                                                  << " buf=0x" << buffer.size()
                                                  << " final=" << (finalChunk ? 1 : 0)
                                                  << std::dec << std::endl);
                    }
                }

                if (isVideoStreamId(streamId))
                {
                    const MpegPesHeader pes = parsePesHeader(buffer.data(), packetEnd);
                    const size_t payloadStart = pes.payloadOffset;
                    if (payloadStart < packetEnd)
                    {
                        if (payloadStart < playback.pssGuestAddrs.size())
                        {
                            queueStreamCallbackEvent(
                                mpegAddr,
                                kMpegStrM2V,
                                playback.pssGuestAddrs[payloadStart],
                                static_cast<uint32_t>(packetEnd - payloadStart),
                                callbackEvents,
                                pes.pts90k,
                                pes.dts90k);
                        }
                        feedElementaryStream(
                            playback,
                            buffer.data() + payloadStart,
                            packetEnd - payloadStart,
                            pes.pts90k,
                            pes.dts90k);
                    }
                }
                else if (isAudioStreamId(streamId))
                {
                    const MpegPesHeader pes = parsePesHeader(buffer.data(), packetEnd);
                    const size_t payloadStart = pes.payloadOffset;
                    // 宿主侧直接解 ADX 并出声：guest 是否注册流回调都不影响 OP/过场音频。
                    // 默认数据源已改为 guest 音频环的 mode1 投递，这里只作兜底。
                    if (feedAudioInThisCall && payloadStart < packetEnd && !movieAudioFromRing())
                    {
                        ps2x::movie_audio::feed(streamId,
                                                buffer.data() + payloadStart,
                                                packetEnd - payloadStart);
                        audioFed = true;
                    }
                    if (payloadStart < packetEnd && payloadStart < playback.pssGuestAddrs.size())
                    {
                        // 入队记账已改到音频环的 mode1 投递处（按实际落环长度记，见 §20.37），
                        // 这里只保留 guest 侧的两个回调事件。
                        queueStreamCallbackEvent(
                            mpegAddr,
                            kMpegStrPCM,
                            playback.pssGuestAddrs[payloadStart],
                            static_cast<uint32_t>(packetEnd - payloadStart),
                            callbackEvents,
                            pes.pts90k,
                            pes.dts90k);
                        queueStreamCallbackEvent(
                            mpegAddr,
                            kMpegStrADPCM,
                            playback.pssGuestAddrs[payloadStart],
                            static_cast<uint32_t>(packetEnd - payloadStart),
                            callbackEvents,
                            pes.pts90k,
                            pes.dts90k);
                    }
                    // [audio-probe] 音频包是否真的走到了派发这一步（payload 有效范围）。
                    {
                        static std::mutex s_audMutex;
                        static std::array<uint32_t, 256> s_audCount{};
                        std::lock_guard<std::mutex> lock(s_audMutex);
                        if (s_audCount[streamId]++ < 8u)
                        {
                            std::fprintf(stderr, "[mpeg:aud] id=0x%02x n=%u payload=%zu send=0x%08x",
                                         streamId, s_audCount[streamId] - 1u,
                                         packetEnd - payloadStart,
                                         payloadStart < playback.pssGuestAddrs.size()
                                             ? playback.pssGuestAddrs[payloadStart]
                                             : 0u);
                            if (payloadStart < packetEnd)
                            {
                                std::fprintf(stderr, " head:");
                                for (size_t i = payloadStart; i < std::min(packetEnd, payloadStart + 12u); ++i)
                                    std::fprintf(stderr, " %02x", buffer[i]);
                            }
                            std::fprintf(stderr, "\n");
                            std::fflush(stderr);
                        }
                    }
                }

                erasePssPrefix(playback, packetEnd);
            }
        }

        void finishPlaybackStream(uint32_t mpegAddr, MpegPlaybackState &playback)
        {
            std::vector<MpegStreamCallbackEvent> ignoredCallbacks;
            bool audioFed = false;
            processPssBuffer(mpegAddr, playback, ignoredCallbacks, audioFed, true);
            ps2x::movie_audio::reset();
            playback.streamEnded = true;
            playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;
            flushDecoderIfEnded(playback);
        }

        void finalizeCdStreamEofUnlocked(std::vector<uint32_t> &completedMpegIds, bool &changed)
        {
            g_mpeg_stub_state.cdStreamEofPending = false;
            g_mpeg_stub_state.currentCdStreamEofSeen = true;
            for (auto &[mpegAddr, playback] : g_mpeg_stub_state.playbackByMpeg)
            {
                completedMpegIds.push_back(mpegAddr);
                if (!playback.sawInput || playback.streamEnded)
                {
                    continue;
                }

                finishPlaybackStream(mpegAddr, playback);
                changed = true;
            }
        }

        bool mpegDemuxBackpressured(const MpegPlaybackState &playback)
        {
            // Let EOF finalization drain any tail that is already in the guest
            // ring, otherwise bound decode lead to a handful of pictures.
            //
            // Important: do not park sceMpegDemuxPss/Ring here. Code Veronica
            // explicitly wakes its video thread before every demux call and that
            // thread sleeps again after presenting one picture. A single host
            // decoder feed can enqueue more than kMaxDecodedPicturesAhead frames;
            // parking the producer then leaves the consumer asleep after draining
            // just one frame, with nobody left to issue the next WakeupThread.
            // Returning 0 bytes consumed instead leaves the guest ring intact and
            // lets the game's producer loop wake the consumer again. Backpressure
            // still propagates naturally to sceCdStRead because the ring does not
            // advance while this is true.
            return !g_mpeg_stub_state.currentCdStreamEofSeen &&
                   playback.decodedFrames.size() >= kMaxDecodedPicturesAhead;
        }

        void recordCdStreamBytesDemuxedUnlocked(
            size_t consumed,
            std::vector<uint32_t> &completedMpegIds,
            bool &changed)
        {
            g_mpeg_stub_state.cdStreamBytesDemuxed += consumed;
            if (g_mpeg_stub_state.cdStreamEofPending &&
                g_mpeg_stub_state.cdStreamBytesDemuxed >= g_mpeg_stub_state.cdStreamBytesProduced)
            {
                finalizeCdStreamEofUnlocked(completedMpegIds, changed);
            }
        }

        void appendPssBytes(uint32_t mpegAddr,
                            MpegPlaybackState &playback,
                            const uint8_t *data,
                            size_t size,
                            uint32_t guestAddr,
                            std::vector<MpegStreamCallbackEvent> &callbackEvents,
                            bool &audioFed)
        {
            if (!data || size == 0)
            {
                return;
            }

            // 同一份码流会喂给多个 mpeg 上下文（旧上下文没删时 states=2），
            // 但宿主侧音频只有一路，只能喂一次，否则同一段音频会被重复解码。
            const bool doFeedAudio = !audioFed;
            if (playback.sawInput && playback.cdStreamGeneration != g_mpeg_stub_state.cdStreamGeneration)
            {
                playback = makeFreshPlaybackState();
                if (doFeedAudio)
                    ps2x::movie_audio::reset();
            }

            if (playback.streamEnded)
            {
                if (playback.cdStreamGeneration == g_mpeg_stub_state.cdStreamGeneration)
                {
                    playback.sawInput = true;
                    return;
                }

                playback = makeFreshPlaybackState();
                if (doFeedAudio)
                    ps2x::movie_audio::reset();
            }

            if (!playback.sawInput)
            {
                playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;
            }
            playback.sawInput = true;

            playback.pssBuffer.insert(playback.pssBuffer.end(), data, data + size);
            playback.pssGuestAddrs.reserve(playback.pssGuestAddrs.size() + size);
            for (size_t i = 0; i < size; ++i)
            {
                playback.pssGuestAddrs.push_back(guestAddr + static_cast<uint32_t>(i));
            }
            processPssBuffer(mpegAddr, playback, callbackEvents, audioFed);
        }

        size_t appendGuestBytes(uint32_t mpegAddr,
                                MpegPlaybackState &playback,
                                const uint8_t *rdram,
                                uint32_t addr,
                                size_t size,
                                std::vector<MpegStreamCallbackEvent> &callbackEvents)
        {
            size_t copied = 0u;
            while (copied < size)
            {
                const uint32_t curAddr = addr + static_cast<uint32_t>(copied);
                const uint32_t offset = curAddr & PS2_RAM_MASK;
                size_t chunk = std::min<size_t>(size - copied, PS2_RAM_SIZE - offset);
                if (chunk == 0u)
                {
                    break;
                }

                const uint8_t *src = getConstMemPtr(rdram, curAddr);
                if (!src)
                {
                    break;
                }

                bool audioFed = false;
                appendPssBytes(
                    mpegAddr,
                    playback,
                    src,
                    chunk,
                    curAddr,
                    callbackEvents,
                    audioFed);
                copied += chunk;
            }
            return copied;
        }

        size_t appendGuestRingBytes(uint32_t mpegAddr,
                                    MpegPlaybackState &playback,
                                    const uint8_t *rdram,
                                    uint32_t dataAddr,
                                    uint32_t byteCount,
                                    uint32_t ringBaseAddr,
                                    uint32_t ringSize,
                                    std::vector<MpegStreamCallbackEvent> &callbackEvents)
        {
            if (byteCount == 0u)
            {
                return 0u;
            }

            const uint32_t base = ringBaseAddr & PS2_RAM_MASK;
            const uint32_t data = dataAddr & PS2_RAM_MASK;
            if (ringBaseAddr != 0u && ringSize != 0u && ringSize <= PS2_RAM_SIZE)
            {
                const uint32_t ringOffset = (data - base) & PS2_RAM_MASK;
                if (ringOffset < ringSize)
                {
                    const uint32_t first = std::min<uint32_t>(byteCount, ringSize - ringOffset);
                    size_t copied = appendGuestBytes(
                        mpegAddr,
                        playback,
                        rdram,
                        dataAddr,
                        first,
                        callbackEvents);
                    if (copied < first)
                    {
                        return copied;
                    }

                    const uint32_t remaining = byteCount - first;
                    if (remaining != 0u)
                    {
                        copied += appendGuestBytes(
                            mpegAddr,
                            playback,
                            rdram,
                            ringBaseAddr,
                            remaining,
                            callbackEvents);
                    }
                    return copied;
                }
            }

            return appendGuestBytes(mpegAddr, playback, rdram, dataAddr, byteCount, callbackEvents);
        }

        bool writeMpegCallbackData(uint8_t *rdram, uint32_t addr, const MpegStreamCallbackEvent &event)
        {
            if (!rdram || addr == 0u)
            {
                return false;
            }

            uint8_t *data = getMemPtr(rdram, addr);
            if (!data)
            {
                return false;
            }

            std::memset(data, 0, kMpegCallbackDataSize);
            *reinterpret_cast<uint32_t *>(data + 0x00u) = event.streamType;
            *reinterpret_cast<uint32_t *>(data + 0x08u) = event.dataAddr;
            *reinterpret_cast<uint32_t *>(data + 0x0Cu) = event.len;
            *reinterpret_cast<uint64_t *>(data + 0x10u) = event.pts;
            *reinterpret_cast<uint64_t *>(data + 0x18u) = event.dts;
            return true;
        }

        void dispatchGuestStreamCallback(uint8_t *rdram,
                                         R5900Context *callerCtx,
                                         PS2Runtime *runtime,
                                         const MpegStreamCallbackEvent &event,
                                         const MpegRegisteredCallback &callback)
        {
            if (!rdram || !callerCtx || !runtime || callback.func == 0u || !runtime->hasFunction(callback.func))
            {
                return;
            }

            const uint32_t cbDataAddr = runtime->guestMalloc(kMpegCallbackDataSize, 16u);
            if (cbDataAddr == 0u)
            {
                return;
            }
            if (!writeMpegCallbackData(rdram, cbDataAddr, event))
            {
                runtime->guestFree(cbDataAddr);
                return;
            }

            R5900Context callbackCtx = *callerCtx;
            SET_GPR_U32(&callbackCtx, 4, event.mpegAddr);
            SET_GPR_U32(&callbackCtx, 5, cbDataAddr);
            SET_GPR_U32(&callbackCtx, 6, callback.data);
            SET_GPR_U32(&callbackCtx, 7, 0u);
            SET_GPR_U32(&callbackCtx, 29, 0u);
            SET_GPR_U32(&callbackCtx, 31, 0u);
            callbackCtx.pc = callback.func;

            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::RpcCallback;
            invocation.context = callbackCtx;
            invocation.onComplete = [runtime, cbDataAddr](const R5900Context &, R5900Context &)
            {
                runtime->guestFree(cbDataAddr);
            };
            runtime->eeScheduler().queueInvocation(std::move(invocation));
        }

        void dispatchStreamCallbacks(uint8_t *rdram,
                                     R5900Context *ctx,
                                     PS2Runtime *runtime,
                                     const std::vector<MpegStreamCallbackEvent> &events)
        {
            if (events.empty())
            {
                return;
            }

            for (const MpegStreamCallbackEvent &event : events)
            {
                for (const MpegRegisteredCallback &callback : event.callbacks)
                {
                    dispatchGuestStreamCallback(rdram, ctx, runtime, event, callback);
                }
            }
        }

        void dispatchStreamCallbacksUnlocked(uint8_t *rdram,
                                             R5900Context *ctx,
                                             PS2Runtime *runtime,
                                             const std::vector<MpegStreamCallbackEvent> &events)
        {
            if (events.empty())
            {
                return;
            }

            dispatchStreamCallbacks(rdram, ctx, runtime, events);
        }

        void writeBlankMpegFrame(uint8_t *rdram, uint32_t destAddr, uint32_t width, uint32_t height)
        {
            if (!rdram || destAddr == 0u)
            {
                return;
            }

            const uint32_t outWidth = align16(width == 0u ? kStubMovieWidth : width);
            const uint32_t outHeight = align16(height == 0u ? kStubMovieHeight : height);
            const uint32_t macroblockColumns = outWidth / 16u;
            for (uint32_t mbx = 0u; mbx < macroblockColumns; ++mbx)
            {
                const size_t stripOffset =
                    static_cast<size_t>(mbx) * static_cast<size_t>(outHeight) * 16u * 4u;
                for (uint32_t y = 0u; y < outHeight; ++y)
                {
                    uint8_t *dst = getMemPtr(
                        rdram,
                        destAddr + static_cast<uint32_t>(stripOffset + static_cast<size_t>(y) * 16u * 4u));
                    if (!dst)
                    {
                        continue;
                    }
                    for (uint32_t x = 0u; x < 16u; ++x)
                    {
                        dst[x * 4u + 0u] = 0u;
                        dst[x * 4u + 1u] = 0u;
                        dst[x * 4u + 2u] = 0u;
                        dst[x * 4u + 3u] = 0x80u;
                    }
                }
            }
        }

        void writeDecodedFrameToGuest(uint8_t *rdram, uint32_t destAddr, const MpegDecodedFrame &frame)
        {
            if (!rdram || destAddr == 0u || frame.rgba.empty() || frame.width <= 0 || frame.height <= 0)
            {
                return;
            }

            const uint32_t width = static_cast<uint32_t>(frame.width);
            const uint32_t height = static_cast<uint32_t>(frame.height);
            const uint32_t outWidth = align16(width);
            const uint32_t outHeight = align16(height);
            const uint32_t macroblockColumns = outWidth / 16u;

            for (uint32_t mbx = 0u; mbx < macroblockColumns; ++mbx)
            {
                const size_t stripOffset =
                    static_cast<size_t>(mbx) * static_cast<size_t>(outHeight) * 16u * 4u;
                for (uint32_t y = 0u; y < outHeight; ++y)
                {
                    uint8_t *dst = getMemPtr(
                        rdram,
                        destAddr + static_cast<uint32_t>(stripOffset + static_cast<size_t>(y) * 16u * 4u));
                    if (!dst)
                    {
                        continue;
                    }

                    for (uint32_t x = 0u; x < 16u; ++x)
                    {
                        const uint32_t srcX = mbx * 16u + x;
                        const uint8_t *src = nullptr;
                        if (srcX < width && y < height)
                        {
                            src = frame.rgba.data() +
                                  (static_cast<size_t>(y) * static_cast<size_t>(width) + srcX) * 4u;
                        }

                        if (src)
                        {
                            dst[x * 4u + 0u] = src[0u];
                            dst[x * 4u + 1u] = src[1u];
                            dst[x * 4u + 2u] = src[2u];
                            dst[x * 4u + 3u] = 0x80u;
                        }
                        else
                        {
                            dst[x * 4u + 0u] = 0u;
                            dst[x * 4u + 1u] = 0u;
                            dst[x * 4u + 2u] = 0u;
                            dst[x * 4u + 3u] = 0x80u;
                        }
                    }
                }
            }
        }

        void resetMpegStubStateUnlocked()
        {
            g_mpeg_stub_state.initialized = false;
            g_mpeg_stub_state.nextCallbackHandle = 1u;
            g_mpeg_stub_state.cdStreamGeneration = 0u;
            g_mpeg_stub_state.cdStreamBytesProduced = 0u;
            g_mpeg_stub_state.cdStreamBytesDemuxed = 0u;
            g_mpeg_stub_state.cdStreamEofPending = false;
            g_mpeg_stub_state.currentCdStreamEofSeen = false;
            g_mpeg_stub_state.feedEsTraceCount = 0u;
            g_mpeg_stub_state.demuxPssTraceCount = 0u;
            g_mpeg_stub_state.demuxRingTraceCount = 0u;
            g_mpeg_stub_state.getPictureWaitTraceCount = 0u;
            g_mpeg_stub_state.pictureTraceCount = 0u;
            g_mpeg_stub_state.isEndTraceCount = 0u;
            g_mpeg_stub_state.callbacksByMpeg.clear();
            g_mpeg_stub_state.playbackByMpeg.clear();
        }
    }

    void resetMpegStubState()
    {
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        resetMpegStubStateUnlocked();
    }

    void enqueueMpegDecodedFrameForTesting(uint32_t mpegAddr)
    {
        constexpr int kTestFrameWidth = 16;
        constexpr int kTestFrameHeight = 16;

        MpegDecodedFrame frame;
        frame.width = kTestFrameWidth;
        frame.height = kTestFrameHeight;
        frame.rgba.resize(static_cast<size_t>(kTestFrameWidth * kTestFrameHeight * 4), 0x80u);

        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        MpegPlaybackState &playback = getPlaybackState(mpegAddr);
        playback.sawInput = true;
        playback.decodedFrames.push_back(std::move(frame));
    }

    void notifyMpegCdStreamStart(PS2Runtime *runtime)
    {
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        ++g_mpeg_stub_state.cdStreamGeneration;
        g_mpeg_stub_state.cdStreamBytesProduced = 0u;
        g_mpeg_stub_state.cdStreamBytesDemuxed = 0u;
        g_mpeg_stub_state.cdStreamEofPending = false;
        g_mpeg_stub_state.currentCdStreamEofSeen = false;
        g_mpeg_stub_state.feedEsTraceCount = 0u;
        g_mpeg_stub_state.demuxPssTraceCount = 0u;
        g_mpeg_stub_state.demuxRingTraceCount = 0u;
        g_mpeg_stub_state.getPictureWaitTraceCount = 0u;
        g_mpeg_stub_state.pictureTraceCount = 0u;
        g_mpeg_stub_state.isEndTraceCount = 0u;

        for (auto &[mpegAddr, playback] : g_mpeg_stub_state.playbackByMpeg)
        {
            playback = makeFreshPlaybackStatePreservingConfig(playback);
        }
        PS2_IF_AGRESSIVE_LOGS({
            std::cerr << "[MPEG:CdStreamStart] generation=" << g_mpeg_stub_state.cdStreamGeneration
                      << " reopened=" << g_mpeg_stub_state.playbackByMpeg.size() << std::endl;
        });
    }

    void notifyMpegCdStreamDataProduced(uint32_t byteCount, bool endOfStream)
    {
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        g_mpeg_stub_state.cdStreamBytesProduced += byteCount;
        if (endOfStream)
        {
            g_mpeg_stub_state.cdStreamEofPending = true;
        }
    }

    void notifyMpegCdStreamEof(PS2Runtime *runtime)
    {
        std::vector<uint32_t> completedMpegIds;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            finalizeCdStreamEofUnlocked(completedMpegIds, changed);
        }

        if (changed)
        {
            static uint32_t s_eofLogCount = 0u;
            if (s_eofLogCount < 8u)
            {
                PS2_IF_AGRESSIVE_LOGS({
                    std::cerr << "[MPEG:CdStreamEof] finalized active MPEG playback" << std::endl;
                });
                ++s_eofLogCount;
            }
        }
        if (runtime)
        {
            for (const uint32_t mpegAddr : completedMpegIds)
            {
                runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_OK);
            }
        }
    }

    // [EXPERIMENT] PSS 顺序流 LBN 水位线：guest 读泵与 HLE 预读共用，避免同一段数据被喂两次。
    static uint32_t g_pssFedLbnEnd = 0u;
    static bool g_pssWatermarkValid = false;

    static bool pssShouldFeedLbn(uint32_t lbn, uint32_t sectors)
    {
        const uint32_t end = lbn + sectors;
        // 水位线之后很远（说明换了一部影片/重新开始）就重置
        if (!g_pssWatermarkValid || (lbn < g_pssFedLbnEnd && (g_pssFedLbnEnd - lbn) > 0x4000u))
        {
            g_pssFedLbnEnd = end;
            g_pssWatermarkValid = true;
            return true;
        }
        if (end <= g_pssFedLbnEnd)
        {
            return false;
        }
        g_pssFedLbnEnd = end;
        return true;
    }

    // [pssfeed] 该游戏的影片播放器自行解析 PSS，从不调用 sceMpegDemuxPss(Ring) /
    // sceMpegAddBs，因此在这里直接从 sceCdRead 落入 guest 的读缓冲里嗅探 PSS/MPEG
    // 码流并喂给 HLE 解码器，避免 sceMpegGetPicture 永远等不到帧。
    void notifyMpegPssData(uint8_t *rdram, uint32_t guestAddr, uint32_t byteCount, uint32_t lbn, uint32_t sectors, PS2Runtime *runtime, bool viaStread)
    {
        if (!rdram || byteCount == 0u)
        {
            return;
        }

        // 已识别为影片文件的 LBN 区间；同区间/紧邻的后续读块即使不以起始码开头也继续喂。
        struct PssFileRegion
        {
            uint32_t begin;
            uint32_t end;
        };
        static std::vector<PssFileRegion> s_pssRegions;
        static constexpr uint32_t kPssRegionGap = 64u;

        bool regionHit = false;
        for (const PssFileRegion &region : s_pssRegions)
        {
            if (lbn >= region.begin && lbn <= region.end + kPssRegionGap)
            {
                regionHit = true;
                break;
            }
        }

        std::vector<uint32_t> wakeMpegs;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            if (g_mpeg_stub_state.playbackByMpeg.empty())
            {
                return;
            }

            const uint8_t *data = getConstMemPtr(rdram, guestAddr);
            if (!data)
            {
                return;
            }

            const size_t sniff = std::min<size_t>(byteCount, 16u);
            bool isPss = false;
            size_t pssOffset = 0u;
            bool isEs = false;
            for (size_t i = 0; i + 3u < sniff; ++i)
            {
                if (data[i] != 0u || data[i + 1u] != 0u || data[i + 2u] != 1u)
                {
                    continue;
                }
                const uint8_t sid = data[i + 3u];
                // PSS 包/PES 包（含后续续块，其起始通常不是 pack header）
                if (!isPss && (sid == 0xBAu || sid == 0xBDu || (sid >= 0xE0u && sid <= 0xEFu)))
                {
                    isPss = true;
                    pssOffset = i;
                }
                if (sid == 0xB3u || sid == 0x00u || sid == 0xB8u)
                {
                    isEs = true;
                }
            }
            {
                static std::atomic<uint32_t> s_scanProbe{0u};
                const uint32_t scanIdx = s_scanProbe.fetch_add(1u);
                if (scanIdx < 48u)
                {
                    RUNTIME_LOG("[pssscan] n=" << std::dec << scanIdx
                                << " addr=0x" << std::hex << guestAddr
                                << " size=0x" << byteCount
                                << " lbn=0x" << lbn
                                << " sec=0x" << sectors
                                << " first4=" << std::hex
                                << static_cast<uint32_t>(data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3])
                                << " hit=" << (regionHit ? 1 : 0)
                                << " fed=" << ((isPss || regionHit) ? 1 : (isEs ? 2 : 0)) << std::dec
                                << std::endl);
                }
            }
            if (!isPss && !isEs && !regionHit)
            {
                return;
            }

            // 新的影片文件开始读（不在已知区间里的 PSS pack）：先停掉菜单/标题 BGM。
            // 有的播片没有音频流，不能等 [movie:adx] 才开始停。
            if (isPss && !regionHit)
                ps2x::bgm_audio::stop();

            // 记录/扩展影片 LBN 区间，后续续块按区间继续喂。
            if (isPss || regionHit)
            {
                const uint32_t newBegin = lbn;
                const uint32_t newEnd = lbn + sectors;
                bool merged = false;
                for (PssFileRegion &region : s_pssRegions)
                {
                    if (newBegin <= region.end + kPssRegionGap && newEnd + kPssRegionGap >= region.begin)
                    {
                        region.begin = std::min(region.begin, newBegin);
                        region.end = std::max(region.end, newEnd);
                        merged = true;
                        break;
                    }
                }
                if (!merged && s_pssRegions.size() < 8u)
                {
                    s_pssRegions.push_back(PssFileRegion{newBegin, newEnd});
                }
            }

            static std::atomic<uint32_t> s_feedProbe{0u};
            const uint32_t n = s_feedProbe.fetch_add(1u);
            if (n < 24u || (n % 400u) == 0u)
            {
                RUNTIME_LOG("[pssfeed] n=" << std::dec << n
                            << " addr=0x" << std::hex << guestAddr
                            << " size=" << std::dec << byteCount
                            << " lbn=0x" << std::hex << lbn
                            << " pss=" << isPss << " es=" << isEs
                            << " hit=" << regionHit
                            << " via=" << (viaStread ? "stread" : "read")
                            << " states=" << std::dec << g_mpeg_stub_state.playbackByMpeg.size()
                            << std::endl);
            }

            // [EXPERIMENT] 该读块若已被 HLE 预读喂过，则跳过，避免重复喂包
            const bool feedThisRead = (!isPss && !regionHit) ? true : pssShouldFeedLbn(lbn, sectors);
            bool audioFed = false;
            for (auto &[mpegAddr, playback] : g_mpeg_stub_state.playbackByMpeg)
            {
                if (!feedThisRead)
                {
                    break;
                }
                std::vector<MpegStreamCallbackEvent> callbackEvents;
                const size_t framesBefore = playback.decodedFrames.size();
                if (isPss || (regionHit && !isEs))
                {
                    appendPssBytes(mpegAddr,
                                   playback,
                                   data + pssOffset,
                                   static_cast<size_t>(byteCount) - pssOffset,
                                   guestAddr + static_cast<uint32_t>(pssOffset),
                                   callbackEvents,
                                   audioFed);
                }
                else
                {
                    feedElementaryStream(playback, data, byteCount);
                }
                if (playback.decodedFrames.size() != framesBefore ||
                    playback.streamEnded ||
                    playback.decoderFailed)
                {
                    wakeMpegs.push_back(mpegAddr);
                }
            }
        }

        for (const uint32_t mpegAddr : wakeMpegs)
        {
            if (runtime != nullptr)
            {
                runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_OK);
            }
        }
    }

    // [EXPERIMENT] 该游戏的影片播放器在 sceMpegGetPicture 之后会 WaitSema(解码完成信号)，
    // 而在真机上这个信号由 MPEG/IPU 解码线程发出。HLE 是同步出图，因此在这里"补发"一次，
    // 让 WaitSema 立即返回，避免影片线程永久阻塞。
    bool notifyMpegGuestSemaWait(uint32_t semaId, uint32_t ra, PS2Runtime *runtime)
    {
        // 影片播放器包装层 0x594CA0～0x5963FF 里的信号量等待视为"解码完成"。
        if (ra < 0x594000u || ra > 0x596400u)
        {
            return false;
        }
        g_movieSemaId.store(static_cast<int>(semaId));

        bool shouldSignal = false;
        size_t pendingTotal = 0u;
        size_t playbacks = 0u;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            playbacks = g_mpeg_stub_state.playbackByMpeg.size();
            for (auto &[mpegAddr, playback] : g_mpeg_stub_state.playbackByMpeg)
            {
                pendingTotal += static_cast<size_t>(playback.pendingGuestDecodeAcks);
                if (playback.pendingGuestDecodeAcks > 0u && !shouldSignal)
                {
                    --playback.pendingGuestDecodeAcks;
                    shouldSignal = true;
                }
            }
        }

        if (semProbeEnabled())
        {
            static std::atomic<uint32_t> s_probe{0u};
            const uint32_t n = s_probe.fetch_add(1u);
            if (n < 200u || (n % 50u) == 0u)
            {
                RUNTIME_LOG("[mpegsem] n=" << std::dec << n
                            << " id=" << semaId
                            << " ra=0x" << std::hex << ra << std::dec
                            << " signal=" << (shouldSignal ? 1 : 0)
                            << " pending=" << pendingTotal
                            << " movies=" << playbacks
                            << std::endl);
            }
        }

        if (shouldSignal && runtime != nullptr)
        {
            runtime->eeScheduler().signalSemaphore(static_cast<int>(semaId), false);
        }
        return shouldSignal;
    }

    // [EXPERIMENT] HLE 侧 PSS 预读。
    // 实测：guest 自己的 PSS 读泵（0x58D8A0 一系）内部环形账目会走岔（读指针跑到写指针前面
    // 0xD000 字节），此后不再发 sceCdRead，解码器断粮、sceMpegGetPicture 永久等待。
    // 这里按 LBN 顺序直接从光盘映像续读并喂 HLE 解码器，使取图不再依赖 guest 的读泵。
    void feedMpegPssReadAhead(uint8_t *rdram, PS2Runtime *runtime)
    {
        if (!rdram || !runtime || !g_pssWatermarkValid)
        {
            return;
        }

        constexpr uint32_t kSectorsPerChunk = 0x100u; // 128 KiB
        constexpr uint32_t kChunkBytes = kSectorsPerChunk * 2048u;
        static uint32_t s_guestBuf = 0u;
        static uint32_t s_chunks = 0u;

        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        if (g_mpeg_stub_state.playbackByMpeg.empty())
        {
            return;
        }

        // 待解帧少于 8 帧就补货（之前设 <2 太严：实测 GetPicture 只被调用 27 次，
        // 队列始终剩 2 帧，从未触发预读）
        bool needData = false;
        for (const auto &[addr, playback] : g_mpeg_stub_state.playbackByMpeg)
        {
            if (!playback.streamEnded && !playback.decoderFailed && playback.decodedFrames.size() < 8u)
            {
                needData = true;
                break;
            }
        }
        if (!needData)
        {
            return;
        }

        if (s_guestBuf == 0u)
        {
            s_guestBuf = runtime->guestMalloc(kChunkBytes, 16u);
            if (s_guestBuf == 0u)
            {
                return;
            }
        }

        const uint32_t lbn = g_pssFedLbnEnd;
        uint8_t *dst = rdram + (s_guestBuf & PS2_RAM_MASK);
        if (!cdReadSectorsToGuest(lbn, kSectorsPerChunk, dst, kChunkBytes))
        {
            g_pssWatermarkValid = false;
            RUNTIME_LOG("[pssra] stop, read failed lbn=0x" << std::hex << lbn << std::dec << std::endl);
            return;
        }

        bool looksPss = false;
        for (uint32_t i = 0u; i + 3u < 64u; ++i)
        {
            if (dst[i] == 0u && dst[i + 1u] == 0u && dst[i + 2u] == 1u)
            {
                const uint8_t sid = dst[i + 3u];
                if (sid == 0xBAu || sid == 0xBBu || sid == 0xBDu || (sid >= 0xC0u && sid <= 0xEFu))
                {
                    looksPss = true;
                    break;
                }
            }
        }
        if (!looksPss)
        {
            g_pssWatermarkValid = false;
            RUNTIME_LOG("[pssra] stop, no start code lbn=0x" << std::hex << lbn << std::dec << std::endl);
            return;
        }

        g_pssFedLbnEnd = lbn + kSectorsPerChunk;
        bool audioFed = false;
        for (auto &[mpegAddr, playback] : g_mpeg_stub_state.playbackByMpeg)
        {
            std::vector<MpegStreamCallbackEvent> callbackEvents;
            appendPssBytes(mpegAddr, playback, dst, kChunkBytes, s_guestBuf, callbackEvents, audioFed);
        }

        ++s_chunks;
        if (s_chunks < 8u || (s_chunks % 64u) == 0u)
        {
            RUNTIME_LOG("[pssra] n=" << std::dec << s_chunks
                        << " lbn=0x" << std::hex << lbn
                        << " next=0x" << g_pssFedLbnEnd
                        << " frames=" << std::dec
                        << (g_mpeg_stub_state.playbackByMpeg.empty()
                                ? 0u
                                : static_cast<uint32_t>(g_mpeg_stub_state.playbackByMpeg.begin()->second.decodedFrames.size()))
                        << std::endl);
        }
    }

    void sceMpegFlush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        bool wakePictureWaiter = false;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            MpegPlaybackState &playback = getPlaybackState(mpegAddr);
            const size_t framesBefore = playback.decodedFrames.size();
            if (playback.decoder)
            {
                playback.decoder->flush(playback.decodedFrames);
            }
            wakePictureWaiter = playback.decodedFrames.size() != framesBefore ||
                                playback.streamEnded ||
                                playback.decoderFailed;
        }
        if (wakePictureWaiter)
        {
            runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_OK);
        }
        setReturnS32(ctx, 0);
    }

    void sceMpegAddBs(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t dataAddr = getRegU32(ctx, 5);
        const uint32_t byteCount = getRegU32(ctx, 6);

        size_t copied = 0u;
        bool wakePictureWaiter = false;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            MpegPlaybackState &playback = getPlaybackState(mpegAddr);
            const size_t framesBefore = playback.decodedFrames.size();
            while (copied < byteCount)
            {
                const uint32_t curAddr = dataAddr + static_cast<uint32_t>(copied);
                const uint32_t offset = curAddr & PS2_RAM_MASK;
                const size_t chunk = std::min<size_t>(static_cast<size_t>(byteCount) - copied, PS2_RAM_SIZE - offset);
                const uint8_t *src = getConstMemPtr(rdram, curAddr);
                if (!src || chunk == 0u)
                {
                    break;
                }
                feedElementaryStream(playback, src, chunk);
                copied += chunk;
            }
            wakePictureWaiter = playback.decodedFrames.size() != framesBefore || playback.streamEnded || playback.decoderFailed;
        }

        if (wakePictureWaiter)
        {
            runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_OK);
        }
        setReturnS32(ctx, static_cast<int32_t>(copied));
    }

    void sceMpegAddCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t callbackType = getRegU32(ctx, 5);
        const uint32_t callbackFunc = getRegU32(ctx, 6);
        const uint32_t callbackData = getRegU32(ctx, 7);

        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        g_mpeg_stub_state.initialized = true;
        (void)getPlaybackState(mpegAddr);

        const uint32_t handle = g_mpeg_stub_state.nextCallbackHandle++;
        g_mpeg_stub_state.callbacksByMpeg[mpegAddr].push_back(
            MpegRegisteredCallback{callbackType, 0u, callbackFunc, callbackData, handle, false});

        // [audio-probe] 普通回调注册（含"一帧解完"通知）。
        std::fprintf(stderr, "[mpeg:cb] mpeg=0x%08x type=0x%x fn=0x%08x data=0x%08x\n",
                     mpegAddr, callbackType, callbackFunc, callbackData);
        std::fflush(stderr);

        setReturnU32(ctx, handle);
    }

    void sceMpegAddStrCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t streamType = getRegU32(ctx, 5);
        const uint32_t streamId = getRegU32(ctx, 6);
        const uint32_t callbackFunc = getRegU32(ctx, 7);
        const uint32_t callbackData = readAbiArg4(rdram, ctx);

        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        g_mpeg_stub_state.initialized = true;
        (void)getPlaybackState(mpegAddr);
        const uint32_t handle = g_mpeg_stub_state.nextCallbackHandle++;
        g_mpeg_stub_state.callbacksByMpeg[mpegAddr].push_back(
            MpegRegisteredCallback{streamType, streamId, callbackFunc, callbackData, handle, true});

        // [audio-probe] 流回调注册：streamType=1(PCM)/2(ADPCM) 就是 OP 音频的落点。
        std::fprintf(stderr, "[mpeg:strcb] mpeg=0x%08x type=0x%x id=0x%x fn=0x%08x data=0x%08x\n",
                     mpegAddr, streamType, streamId, callbackFunc, callbackData);
        std::fflush(stderr);

        setReturnU32(ctx, 0u);
    }

    void sceMpegClearRefBuff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)ctx;
        (void)runtime;
        static const uint32_t kRefGlobalAddrs[] = {
            0x171800u, 0x17180Cu, 0x171818u, 0x171804u, 0x171810u, 0x17181Cu};
        for (uint32_t addr : kRefGlobalAddrs)
        {
            uint8_t *p = getMemPtr(rdram, addr);
            if (!p)
                continue;
            uint32_t ptr = *reinterpret_cast<uint32_t *>(p);
            if (ptr != 0u)
            {
                uint8_t *q = getMemPtr(rdram, ptr + 0x28u);
                if (q)
                    *reinterpret_cast<uint32_t *>(q) = 0u;
            }
        }
        setReturnU32(ctx, 1u);
    }

    static void mpegGuestWrite32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        if (uint8_t *p = getMemPtr(rdram, addr))
            *reinterpret_cast<uint32_t *>(p) = value;
    }
    // C-135 [EXPERIMENT] PS2X_MOVIE_QALIGN：宿主解码不经过 guest 读环，guest 的
    // 输入队列计数（[mp+0x1128+0xC]）会跌破 3，就绪判定 func_596318 恒 0，
    // 影片播放器停止步进（C-132/C-133）。开启后在每次 HLE 出帧时把该计数托底到 3，
    // 流结束时置 EOF 标志 [mp+0x1128+0x20]=1，与 guest 自己的结束路径一致。
    // 默认 0（关闭），仅用于 A/B 验证；确认有效后需重新评估是否保留。
    static bool movieQueueAlignEnabled()
    {
        static const bool s_enabled = []()
        {
            const char *v = std::getenv("PS2X_MOVIE_QALIGN");
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        }();
        return s_enabled;
    }

    static void mpegGuestWrite64(uint8_t *rdram, uint32_t addr, uint64_t value)
    {
        if (uint8_t *p = getMemPtr(rdram, addr))
        {
            *reinterpret_cast<uint32_t *>(p) = static_cast<uint32_t>(value);
            *reinterpret_cast<uint32_t *>(p + 4) = static_cast<uint32_t>(value >> 32);
        }
    }

    // OP 播完不进标题的根因（docs §20.41）：
    // CRI 的 SJ 层用 sceMpegAddCallback(type=1) 注册“一帧解完”回调（guest 0x595B68）。
    // 该回调在“无在途帧、无待出图”时把 [mp+0x1140] 置 1，作为“影片结束”闩锁；
    // 0x595F90 看到闩锁后返回 1，影片循环才会退出。此前 HLE 只派发流回调
    // （callback.stream），这条非流回调从未被调用，闩锁恒 0 → 播完卡在影片状态。
    // 这里在“流已结束且最后一帧已交付”的时点补上：先按真实 ABI 调一次回调，
    // 再直接把闩锁置 1（回调内“待出图==0”的检查在该时点可能尚未满足，但影片确实已播完）。
    static void notifyMpegPictureEndUnlocked(uint8_t *rdram,
                                             R5900Context *ctx,
                                             PS2Runtime *runtime,
                                             uint32_t mpegAddr)
    {
        auto it = g_mpeg_stub_state.callbacksByMpeg.find(mpegAddr);
        if (it == g_mpeg_stub_state.callbacksByMpeg.end())
        {
            return;
        }
        MpegStreamCallbackEvent event{};
        event.mpegAddr = mpegAddr;
        for (const MpegRegisteredCallback &callback : it->second)
        {
            if (callback.stream || callback.type != 1u || callback.func == 0u)
            {
                continue;
            }
            // 回调里按 guest 0x595B80 取 mp = [[data]+0x1FC0]。
            uint32_t mpegHandle = 0u;
            if (uint8_t *dataPtr = getMemPtr(rdram, callback.data + 0x1FC0u))
            {
                mpegHandle = *reinterpret_cast<uint32_t *>(dataPtr);
            }
            if (mpegHandle >= 0x100000u && mpegHandle < 0x02000000u && (mpegHandle & 3u) == 0u)
            {
                mpegGuestWrite32(rdram, mpegHandle + 0x1140u, 1u);
            }
            dispatchGuestStreamCallback(rdram, ctx, runtime, event, callback);
        }
        // 影片模块“播放中”总开关：guest 0x586850 返回 [0x7B4A20]，主循环据此决定
        // 是否每帧驱动影片模块（0x586A70/0x586890）。游戏自己的置位路径没跑到，
        // 重编译产物里曾用常量 1 硬顶，导致播完永远退不出影片模式。
        // 由宿主按真实状态维护：出帧时置 1，结束闩锁时置 0。
        mpegGuestWrite32(rdram, 0x7B4A20u, 0u);

        // 影片会话完成链（docs §20.43）：上层场景机 0x10A6A0 只接受影片槽
        // [slot+4] == 3/4；任务层 0x586740 只有在“设备状态字节 +1 == 4”时才把
        // [slot+4] 置 4。实测播完时设备只走到 3（[ptick] dev1=3），收尾那一步
        // （0x5477B0）没被走到，所以会话永远不结束。这里按真实的下一状态补上：
        // 当前槽指针由 guest 自己发布在 0x7B6008，设备指针在 slot+0x40。
        uint32_t movieSlot = 0u;
        if (uint8_t *slotPtr = getMemPtr(rdram, 0x7B6008u))
        {
            movieSlot = *reinterpret_cast<uint32_t *>(slotPtr);
        }
        if (movieSlot >= 0x100000u && movieSlot < 0x02000000u && (movieSlot & 3u) == 0u)
        {
            uint32_t movieDevice = 0u;
            if (uint8_t *devPtr = getMemPtr(rdram, movieSlot + 0x40u))
            {
                movieDevice = *reinterpret_cast<uint32_t *>(devPtr);
            }
            if (movieDevice >= 0x100000u && movieDevice < 0x02000000u)
            {
                if (uint8_t *statePtr = getMemPtr(rdram, movieDevice + 1u))
                {
                    *statePtr = 4u;
                }
            }
            mpegGuestWrite32(rdram, movieSlot + 4u, 4u);
            RUNTIME_LOG("[mpeg:end] slot=0x" << std::hex << movieSlot
                        << " dev=0x" << movieDevice << std::dec << std::endl);
        }
        RUNTIME_LOG("[mpeg:end] signaled picture-end callbacks mpeg=0x" << std::hex << mpegAddr
                    << std::dec << std::endl);
    }

    void sceMpegCreate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        PS2X_STUB_ONCE("sceMpegCreate");
        installMovieAudioRingHooks(runtime);
        const uint32_t param_1 = getRegU32(ctx, 4); // a0
        const uint32_t param_2 = getRegU32(ctx, 5); // a1
        const uint32_t param_3 = getRegU32(ctx, 6); // a2

        const uint32_t uVar3 = (param_2 + 3u) & 0xFFFFFFFCu;
        const int32_t iVar2_signed = static_cast<int32_t>(param_3) - static_cast<int32_t>(uVar3 - param_2);

        if (iVar2_signed <= 0x117)
        {
            setReturnU32(ctx, 0u);
            return;
        }

        // 影片初始化即进入“影片模式”：主循环靠 guest 0x586850 返回 [0x7B4A20] 决定
        // 是否每帧驱动影片模块，置位必须早于首帧（否则取不到数据会死锁）。
        // 播完由结束闩锁路径置 0（docs §20.42）。
        mpegGuestWrite32(rdram, 0x7B4A20u, 1u);

        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            getPlaybackState(param_1) = makeFreshPlaybackState();
        }

        const uint32_t puVar4 = uVar3 + 0x108u;
        const uint32_t innerSize = static_cast<uint32_t>(iVar2_signed) - 0x118u;

        mpegGuestWrite32(rdram, param_1 + 0x40, uVar3);

        const uint32_t a1_init = uVar3 + 0x118u;
        mpegGuestWrite32(rdram, puVar4 + 0x0, a1_init);
        mpegGuestWrite32(rdram, puVar4 + 0x4, innerSize);
        mpegGuestWrite32(rdram, puVar4 + 0x8, a1_init);
        mpegGuestWrite32(rdram, puVar4 + 0xC, a1_init);

        const uint32_t allocResult = runtime ? runtime->guestMalloc(0x600, 8u) : (uVar3 + 0x200u);
        mpegGuestWrite32(rdram, uVar3 + 0x44, allocResult);

        // param_1[0..2] = 0; param_1[4..0xe] = 0xffffffff/0 as per decompilation
        mpegGuestWrite32(rdram, param_1 + 0x00, 0);
        mpegGuestWrite32(rdram, param_1 + 0x04, 0);
        mpegGuestWrite32(rdram, param_1 + 0x08, 0);
        mpegGuestWrite64(rdram, param_1 + 0x10, 0xFFFFFFFFFFFFFFFFULL);
        mpegGuestWrite64(rdram, param_1 + 0x18, 0xFFFFFFFFFFFFFFFFULL);
        mpegGuestWrite64(rdram, param_1 + 0x20, 0);
        mpegGuestWrite64(rdram, param_1 + 0x28, 0xFFFFFFFFFFFFFFFFULL);
        mpegGuestWrite64(rdram, param_1 + 0x30, 0xFFFFFFFFFFFFFFFFULL);
        mpegGuestWrite64(rdram, param_1 + 0x38, 0);

        static const unsigned s_zeroOffsets[] = {
            0xB4, 0xB8, 0xBC, 0xC0, 0xC4, 0xC8, 0xCC, 0xD0, 0xD4, 0xD8, 0xDC, 0xE0, 0xE4, 0xE8, 0xF8,
            0x0C, 0x14, 0x2C, 0x34, 0x3C,
            0x48, 0xFC, 0x100, 0x104, 0x70, 0x90, 0xAC};
        for (unsigned off : s_zeroOffsets)
            mpegGuestWrite32(rdram, uVar3 + off, 0u);
        mpegGuestWrite64(rdram, uVar3 + 0x78, 0);
        mpegGuestWrite64(rdram, uVar3 + 0x88, 0);

        mpegGuestWrite64(rdram, uVar3 + 0xF0, 0xFFFFFFFFFFFFFFFFULL);
        mpegGuestWrite32(rdram, uVar3 + 0x1C, 0x1209F8u);
        mpegGuestWrite32(rdram, uVar3 + 0x24, 0x120A08u);
        mpegGuestWrite32(rdram, uVar3 + 0xB0, 1u);
        mpegGuestWrite32(rdram, uVar3 + 0x9C, 0xFFFFFFFFu);
        mpegGuestWrite32(rdram, uVar3 + 0x80, 0xFFFFFFFFu);
        mpegGuestWrite32(rdram, uVar3 + 0x94, 0xFFFFFFFFu);
        mpegGuestWrite32(rdram, uVar3 + 0x98, 0xFFFFFFFFu);

        mpegGuestWrite32(rdram, 0x1717BCu, param_1);

        static const uint32_t s_refValues[] = {
            0x171A50u, 0x171C58u, 0x171CC0u, 0x171D28u, 0x171D90u,
            0x171AB8u, 0x171B20u, 0x171B88u, 0x171BF0u};
        for (unsigned i = 0; i < 9u; ++i)
            mpegGuestWrite32(rdram, 0x171800u + i * 4u, s_refValues[i]);

        uint32_t setDynamicRet = a1_init;
        if (uint8_t *p = getMemPtr(rdram, puVar4 + 8))
            setDynamicRet = *reinterpret_cast<uint32_t *>(p);
        mpegGuestWrite32(rdram, puVar4 + 12, setDynamicRet);

        setReturnU32(ctx, setDynamicRet);
    }

    void sceMpegDelete(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;

        const uint32_t mpegAddr = getRegU32(ctx, 4);
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            g_mpeg_stub_state.callbacksByMpeg.erase(mpegAddr);
            g_mpeg_stub_state.playbackByMpeg.erase(mpegAddr);
        }
        runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_WAIT_DELETE);
        // 视频对象被销毁时，音轨也必须立刻停；否则跳过播放后已解码的 PCM 会继续放。
        ps2x::movie_audio::reset();
        setReturnU32(ctx, 0u);
    }

    void sceMpegDemuxPss(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t dataAddr = getRegU32(ctx, 5);
        const uint32_t byteCount = getRegU32(ctx, 6);
        {
            static std::atomic<uint32_t> s_demuxEntryCount{0u};
            const uint32_t entryIdx = s_demuxEntryCount.fetch_add(1u, std::memory_order_relaxed);
            if (entryIdx < 8u)
            {
                RUNTIME_LOG("[demuxpss] n=" << std::dec << entryIdx
                            << " mpeg=0x" << std::hex << mpegAddr
                            << " data=0x" << dataAddr
                            << " bytes=0x" << byteCount
                            << " ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl);
            }
        }
        std::vector<MpegStreamCallbackEvent> callbackEvents;
        std::vector<uint32_t> completedMpegIds;
        size_t consumed = 0u;
        size_t decodedBefore = 0u;
        size_t decodedCount = 0u;
        uint32_t traceIdx = 0u;
        bool eofChanged = false;
        bool backpressured = false;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            MpegPlaybackState &playback = getPlaybackState(mpegAddr);
            decodedBefore = playback.decodedFrames.size();
            backpressured = mpegDemuxBackpressured(playback);
            if (!backpressured)
            {
                consumed = appendGuestBytes(mpegAddr, playback, rdram, dataAddr, byteCount, callbackEvents);
                recordCdStreamBytesDemuxedUnlocked(consumed, completedMpegIds, eofChanged);
            }
            decodedCount = playback.decodedFrames.size();
            traceIdx = g_mpeg_stub_state.demuxPssTraceCount++;
        }

        if (backpressured)
        {
            if (traceIdx < 32u)
            {
                PS2_IF_AGRESSIVE_LOGS({
                    std::cerr << "[MPEG:DemuxPss:BACKPRESSURE] mpeg=0x" << std::hex << mpegAddr << std::dec << " decoded=" << decodedCount << std::endl;
                });
            }
            setReturnS32(ctx, 0);
            return;
        }
        const bool currentStreamCompleted = std::find(completedMpegIds.begin(), completedMpegIds.end(), mpegAddr) != completedMpegIds.end();
        if (decodedCount != decodedBefore || eofChanged || currentStreamCompleted)
        {
            runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_OK);
        }
        for (const uint32_t completedMpegId : completedMpegIds)
        {
            if (completedMpegId != mpegAddr)
            {
                runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, completedMpegId, KE_OK);
            }
        }

        if (traceIdx < 32u)
        {
            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[MPEG:DemuxPss] mpeg=0x" << std::hex << mpegAddr
                          << " data=0x" << dataAddr << std::dec
                          << " bytes=" << byteCount
                          << " consumed=" << consumed
                          << " decoded=" << decodedCount
                          << " callbacks=" << callbackEvents.size()
                          << std::endl;
            });
        }

        dispatchStreamCallbacksUnlocked(rdram, ctx, runtime, callbackEvents);
        setReturnS32(ctx, static_cast<int32_t>(consumed));
    }

    void sceMpegDemuxPssRing(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static std::atomic<uint32_t> s_demuxRingEntryCount{0u};
        const uint32_t entryIdx = s_demuxRingEntryCount.fetch_add(1u, std::memory_order_relaxed);
        if (entryIdx < 4u)
        {
            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[MPEG:DemuxPssRing:ENTER] call #" << entryIdx
                          << " pc=0x" << std::hex << ctx->pc
                          << " ra=0x" << getRegU32(ctx, 31)
                          << std::dec << std::endl;
            });
        }

        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t dataAddr = getRegU32(ctx, 5);
        const uint32_t availableBytes = getRegU32(ctx, 6);
        const uint32_t ringBaseAddr = getRegU32(ctx, 7);
        const uint32_t ringSize = readAbiArg4(rdram, ctx);
        if (entryIdx < 8u)
        {
            RUNTIME_LOG("[demuxring] n=" << std::dec << entryIdx
                        << " mpeg=0x" << std::hex << mpegAddr
                        << " data=0x" << dataAddr
                        << " avail=0x" << availableBytes
                        << " ring=0x" << ringBaseAddr
                        << " ringSize=0x" << ringSize
                        << " ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl);
        }

        std::vector<MpegStreamCallbackEvent> callbackEvents;
        std::vector<uint32_t> completedMpegIds;
        size_t consumed = 0u;
        size_t decodedBefore = 0u;
        size_t decodedCount = 0u;
        uint32_t traceIdx = 0u;
        bool eofChanged = false;
        bool backpressured = false;
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            MpegPlaybackState &playback = getPlaybackState(mpegAddr);
            decodedBefore = playback.decodedFrames.size();
            backpressured = mpegDemuxBackpressured(playback);
            if (!backpressured)
            {
                consumed = appendGuestRingBytes(
                    mpegAddr,
                    playback,
                    rdram,
                    dataAddr,
                    availableBytes,
                    ringBaseAddr,
                    ringSize,
                    callbackEvents);
                recordCdStreamBytesDemuxedUnlocked(consumed, completedMpegIds, eofChanged);
            }
            decodedCount = playback.decodedFrames.size();
            traceIdx = g_mpeg_stub_state.demuxRingTraceCount++;
        }

        if (backpressured)
        {
            if (traceIdx < 32u)
            {
                PS2_IF_AGRESSIVE_LOGS({
                    std::cerr << "[MPEG:DemuxPssRing:BACKPRESSURE] mpeg=0x" << std::hex << mpegAddr
                              << std::dec << " decoded=" << decodedCount
                              << " avail=" << availableBytes << std::endl;
                });
            }
            setReturnS32(ctx, 0);
            return;
        }
        const bool currentStreamCompleted = std::find(completedMpegIds.begin(), completedMpegIds.end(), mpegAddr) != completedMpegIds.end();
        if (decodedCount != decodedBefore || eofChanged || currentStreamCompleted)
        {
            runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, mpegAddr, KE_OK);
        }
        for (const uint32_t completedMpegId : completedMpegIds)
        {
            if (completedMpegId != mpegAddr)
            {
                runtime->eeScheduler().completeExternalWait(kMpegPictureWaitType, completedMpegId, KE_OK);
            }
        }

        if (traceIdx < 32u)
        {
            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[MPEG:DemuxPssRing] mpeg=0x" << std::hex << mpegAddr
                          << " data=0x" << dataAddr
                          << " ring=0x" << ringBaseAddr << std::dec
                          << " avail=" << availableBytes
                          << " consumed=" << consumed
                          << " decoded=" << decodedCount
                          << " callbacks=" << callbackEvents.size()
                          << std::endl;
            });
        }

        dispatchStreamCallbacksUnlocked(rdram, ctx, runtime, callbackEvents);
        setReturnS32(ctx, static_cast<int32_t>(consumed));
    }

    void sceMpegDispCenterOffX(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void sceMpegDispCenterOffY(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void sceMpegDispHeight(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        setReturnU32(ctx, getPlaybackState(mpegAddr).height);
    }

    void sceMpegDispWidth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        setReturnU32(ctx, getPlaybackState(mpegAddr).width);
    }

    void sceMpegGetDecodeMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        setReturnU32(ctx, getPlaybackState(mpegAddr).decodeMode);
    }

    void sceMpegGetPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        PS2X_STUB_ONCE("sceMpegGetPicture");
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t imageAddr = getRegU32(ctx, 5);
        // [EXPERIMENT] 确认卡死时 guest 是否仍在请求图片（此前 mpegwait/mpegstarve 都是 0，
        // 无法区分"没被调用"和"一直被喂帧"）。
        {
            static std::atomic<uint32_t> s_gpic{0u};
            const uint32_t ng = s_gpic.fetch_add(1u, std::memory_order_relaxed);
            if (ng < 300u || (ng % 20u) == 0u)
            {
                std::lock_guard<std::mutex> probeLock(g_mpeg_stub_mutex);
                MpegPlaybackState &pb = getPlaybackState(mpegAddr);
                RUNTIME_LOG("[gpic] n=" << std::dec << ng
                            << " mpeg=0x" << std::hex << mpegAddr
                            << " img=0x" << imageAddr
                            << " q=" << std::dec << pb.decodedFrames.size()
                            << " served=" << pb.picturesServed
                            << " ended=" << pb.streamEnded
                            << " failed=" << pb.decoderFailed
                            << " eof=" << g_mpeg_stub_state.currentCdStreamEofSeen
                            << " pssBuf=" << pb.pssBuffer.size()
                            << " tid=" << runtime->eeScheduler().currentThreadId()
                            << " ra=0x" << std::hex << getRegU32(ctx, 31)
                            << std::endl);
            }
        }
        // [EXPERIMENT] C-143：确认 ring 基址。guest 传入的是 core+0x1150，而 HLE 多处按
        // mpegAddr+0x1128 读写（差 0x128）。只读，不改行为。
        {
            static std::atomic<uint32_t> s_ringBaseProbe{0u};
            const uint32_t nb = s_ringBaseProbe.fetch_add(1u, std::memory_order_relaxed);
            if (nb < 30u && mpegAddr > 0x1150u && mpegAddr < 0x02000000u)
            {
                const uint32_t core = mpegAddr - 0x1150u;
                const uint32_t bs = mpegAddr + 0x48u;
                RUNTIME_LOG("[ringbase] n=" << std::dec << nb
                            << " core=0x" << std::hex << core
                            << " c1128=" << FAST_READ32(core + 0x1128u)
                            << " c112C=" << FAST_READ32(core + 0x112Cu)
                            << " c1130=" << FAST_READ32(core + 0x1130u)
                            << " c1134=" << FAST_READ32(core + 0x1134u)
                            << " bs0=" << FAST_READ32(bs)
                            << " bs8=" << FAST_READ32(bs + 0x8u)
                            << " bsC=" << FAST_READ32(bs + 0xCu)
                            << " bs10=" << FAST_READ32(bs + 0x10u)
                            << " bs14=" << FAST_READ32(bs + 0x14u)
                            << " bs18=" << FAST_READ32(bs + 0x18u)
                            << " mpeg0=" << FAST_READ32(mpegAddr)
                            << " mpeg8=" << FAST_READ32(mpegAddr + 0x8u)
                            << std::dec << std::endl);
            }
        }
        // [EXPERIMENT] 取图前先补数据，避免 guest 读泵停摆后永久等帧
        feedMpegPssReadAhead(rdram, runtime);
        uint32_t width = kStubMovieWidth;
        uint32_t height = kStubMovieHeight;
        uint32_t frameCount = 0u;
        bool haveFrame = false;
        MpegDecodedFrame frame;
        {
            std::unique_lock<std::mutex> lock(g_mpeg_stub_mutex);
            MpegPlaybackState &playback = getPlaybackState(mpegAddr);
            if (playback.decodedFrames.empty() &&
                !g_mpeg_stub_state.currentCdStreamEofSeen &&
                !playback.streamEnded &&
                !playback.decoderFailed)
            {
                if (g_mpeg_stub_state.getPictureWaitTraceCount < 32u)
                {
                    PS2_IF_AGRESSIVE_LOGS({
                        std::cerr << "[MPEG:GetPicture] waiting for frames, mpeg=0x" << std::hex << mpegAddr
                                  << std::dec << " ended=" << playback.streamEnded
                                  << " failed=" << playback.decoderFailed
                                  << " sawInput=" << playback.sawInput << std::endl;
                    });
                    ++g_mpeg_stub_state.getPictureWaitTraceCount;
                }
                {
                    static std::atomic<uint32_t> s_waitProbe{0u};
                    const uint32_t nWait = s_waitProbe.fetch_add(1u, std::memory_order_relaxed);
                    if (nWait < 24u || (nWait % 100u) == 0u)
                    {
                        RUNTIME_LOG("[mpegwait] n=" << std::dec << nWait
                                    << " mpeg=0x" << std::hex << mpegAddr
                                    << " frames=" << std::dec << playback.decodedFrames.size()
                                    << " eofSeen=" << g_mpeg_stub_state.currentCdStreamEofSeen
                                    << " eofPending=" << g_mpeg_stub_state.cdStreamEofPending
                                    << " ended=" << playback.streamEnded
                                    << " failed=" << playback.decoderFailed
                                    << " sawIn=" << playback.sawInput
                                    << " prod=" << g_mpeg_stub_state.cdStreamBytesProduced
                                    << " demuxed=" << g_mpeg_stub_state.cdStreamBytesDemuxed
                                    << " pssBuf=" << playback.pssBuffer.size()
                                    << std::endl);
                    }
                }
                lock.unlock();
                runtime->eeScheduler().waitExternal(
                    EeWaitReason::Mpeg,
                    kMpegPictureWaitType,
                    mpegAddr,
                    [rdram, runtime](R5900Context &resumeContext)
                    {
                        if (static_cast<int32_t>(getRegU32(&resumeContext, 2)) < 0)
                        {
                            return;
                        }
                        sceMpegGetPicture(rdram, &resumeContext, runtime);
                    });
            }

            if (!playback.decodedFrames.empty())
            {
                const uint64_t currentTick = runtime->eeScheduler().currentVSyncTick();
                const uint64_t currentTickQ32 = currentTick << 32u;
                const MpegDecodedFrame &nextFrame = playback.decodedFrames.front();
                const uint64_t frameIntervalQ32 = decodedFrameIntervalQ32(playback, nextFrame);
                uint64_t presentationTargetQ32 = presentationTickForFrame(playback, nextFrame, currentTickQ32);

                if (currentTickQ32 > presentationTargetQ32 && currentTickQ32 - presentationTargetQ32 >= frameIntervalQ32)
                {
                    const uint64_t correction = currentTickQ32 - presentationTargetQ32;
                    presentationTargetQ32 = currentTickQ32;
                    if (nextFrame.pts90k >= 0 && playback.firstPresentedPts90k >= 0)
                    {
                        playback.ptsPresentationBaseTickQ32 += correction;
                    }
                    playback.nextPictureTickQ32 = currentTickQ32;
                }

                // 速率微差不能累积：影片 PTS 折算出的目标与 guest 自己 2 场/帧的节奏
                // 存在 0.1% 级差异（实测约每 33 秒攒够 2 场）。一旦目标领先超过一帧，
                // 就把基准拉回来，最多只提前一帧交付；否则约 37 秒后 GetPicture 开始
                // 逐帧等 VSync，出帧从 30fps 掉到 20~23fps，取数泵与音频一起被拖慢。
                if (presentationTargetQ32 > currentTickQ32 + frameIntervalQ32)
                {
                    const uint64_t excess = presentationTargetQ32 - currentTickQ32 - frameIntervalQ32;
                    presentationTargetQ32 = currentTickQ32 + frameIntervalQ32;
                    if (nextFrame.pts90k >= 0 && playback.firstPresentedPts90k >= 0)
                    {
                        playback.ptsPresentationBaseTickQ32 =
                            playback.ptsPresentationBaseTickQ32 > excess
                                ? playback.ptsPresentationBaseTickQ32 - excess
                                : 0u;
                    }
                }

                // 交付提前量：不要“到点才给帧”，要“提前一个帧间隔给帧”。
                // guest 拿到帧后还要做全屏 blit 并等自己的 VSync（实测约 1 场），
                // 若按 target 卡点交付，每帧都会被推迟约一场；而 PTS 与场钟存在 0.1%
                // 级时钟差，目标一旦领先 2 场就会锁成 3 场/帧（30→20fps），
                // 影片取数泵随之掉到 2/3，声音欠载（OP 37 秒处卡顿）。
                // 提前一帧交付后，guest 自己按 2 场/帧运行，且最多只提前 33ms 展示。
                const uint64_t handoffTargetQ32 =
                    presentationTargetQ32 > frameIntervalQ32 ? presentationTargetQ32 - frameIntervalQ32 : 0u;

                if (currentTickQ32 < handoffTargetQ32)
                {
                    // [EXPERIMENT] 画面冻结时 GetPicture 是否卡在这里等 VSync。
                    // 若日志出现 picwait 但 served 不再增长，说明是出帧节奏（pts/时钟）被推到很远的将来。
                    {
                        static std::atomic<uint32_t> s_picwait{0u};
                        const uint32_t npw = s_picwait.fetch_add(1u, std::memory_order_relaxed);
                        if (npw < 40u || (npw % 20u) == 0u)
                        {
                            RUNTIME_LOG("[picwait] n=" << std::dec << npw
                                        << " tick=" << (currentTickQ32 >> 32u)
                                        << " targetTick=" << (presentationTargetQ32 >> 32u)
                                        << " handoffTick=" << (handoffTargetQ32 >> 32u)
                                        << " q=" << playback.decodedFrames.size()
                                        << " served=" << playback.picturesServed
                                        << " pts=" << nextFrame.pts90k
                                        << std::endl);
                        }
                    }
                    const uint64_t eligibleTick = (handoffTargetQ32 + kPictureClockOne - 1u) >> 32u;
                    lock.unlock();
                    {
                        static std::atomic<uint32_t> s_arm{0u};
                        const uint32_t na = s_arm.fetch_add(1u, std::memory_order_relaxed);
                        if (na < 40u || (na % 20u) == 0u)
                        {
                            RUNTIME_LOG("[picarm] n=" << std::dec << na
                                        << " tick=" << (currentTickQ32 >> 32u)
                                        << " waitUntil=" << (eligibleTick - 1u)
                                        << std::endl);
                        }
                    }
                    runtime->eeScheduler().waitVSync(
                        eligibleTick - 1u,
                        -1,
                        [rdram, runtime](R5900Context &resumeContext)
                        {
                            {
                                static std::atomic<uint32_t> s_cb{0u};
                                const uint32_t nc = s_cb.fetch_add(1u, std::memory_order_relaxed);
                                if (nc < 40u || (nc % 20u) == 0u)
                                {
                                    RUNTIME_LOG("[piccb] n=" << std::dec << nc
                                                << " v0=" << static_cast<int32_t>(getRegU32(&resumeContext, 2))
                                                << std::endl);
                                }
                            }
                            if (static_cast<int32_t>(getRegU32(&resumeContext, 2)) < 0)
                            {
                                return;
                            }
                            sceMpegGetPicture(rdram, &resumeContext, runtime);
                        });
                }

                frame = std::move(playback.decodedFrames.front());
                playback.decodedFrames.pop_front();
                playback.width = static_cast<uint32_t>(frame.width);
                playback.height = static_cast<uint32_t>(frame.height);
                width = playback.width;
                height = playback.height;
                frameCount = playback.picturesServed;
                playback.picturesServed += 1u;
                ++playback.pendingGuestDecodeAcks;
                playback.nextPictureTickQ32 = presentationTargetQ32 + frameIntervalQ32;
                playback.presentationEndTickQ32 = playback.nextPictureTickQ32;
                haveFrame = true;
                // 影片播放中：把 guest 的“影片模式”总开关置 1（guest 0x586850 读
                // [0x7B4A20]）。播完由结束闩锁路径置 0，主循环才能退出影片模式。
                mpegGuestWrite32(rdram, 0x7B4A20u, 1u);
                // C-135 [EXPERIMENT] 队列记账对齐（PS2X_MOVIE_QALIGN=1 才生效）。
                if (movieQueueAlignEnabled())
                {
                    const uint32_t qp = mpegAddr + 0x1128u;
                    if (uint8_t *qcPtr = getMemPtr(rdram, qp + 0xCu))
                    {
                        const uint32_t qc = *reinterpret_cast<uint32_t *>(qcPtr);
                        if (qc < 3u)
                        {
                            *reinterpret_cast<uint32_t *>(qcPtr) = 3u;
                        }
                    }
                    if (playback.streamEnded && playback.decodedFrames.empty())
                    {
                        mpegGuestWrite32(rdram, qp + 0x20u, 1u);
                    }
                }
                // 最后一帧交付完且流已结束：补发 guest 的“一帧解完”回调并置结束闩锁，
                // 否则影片循环不会退出（docs §20.41）。
                if (playback.streamEnded && playback.decodedFrames.empty() && !playback.endLatchSignaled)
                {
                    playback.endLatchSignaled = true;
                    notifyMpegPictureEndUnlocked(rdram, ctx, runtime, mpegAddr);
                }
                if (g_mpeg_stub_state.pictureTraceCount < 32u)
                {
                    PS2_IF_AGRESSIVE_LOGS({
                        std::cerr << "[MPEG:GetPicture:FRAME] mpeg=0x" << std::hex << mpegAddr
                                  << std::dec << " generation=" << g_mpeg_stub_state.cdStreamGeneration
                                  << " frame=" << frameCount
                                  << " queued=" << playback.decodedFrames.size()
                                  << " size=" << width << "x" << height << std::endl;
                    });
                    ++g_mpeg_stub_state.pictureTraceCount;
                }
            }
            else
            {
                // [EXPERIMENT] 队列空却不等帧：说明 HLE 认为流已结束/解码失败，
                // 此时 GetPicture 会一直空转、画面冻结。打印是哪个标志位导致的。
                {
                    static std::atomic<uint32_t> s_starve{0u};
                    const uint32_t ns = s_starve.fetch_add(1u, std::memory_order_relaxed);
                    if (ns < 8u || (ns % 200u) == 0u)
                    {
                        RUNTIME_LOG("[mpegstarve] n=" << std::dec << ns
                                    << " mpeg=0x" << std::hex << mpegAddr
                                    << " eofSeen=" << g_mpeg_stub_state.currentCdStreamEofSeen
                                    << " eofPending=" << g_mpeg_stub_state.cdStreamEofPending
                                    << " ended=" << playback.streamEnded
                                    << " failed=" << playback.decoderFailed
                                    << " sawIn=" << playback.sawInput
                                    << " prod=" << g_mpeg_stub_state.cdStreamBytesProduced
                                    << " demuxed=" << g_mpeg_stub_state.cdStreamBytesDemuxed
                                    << " pssBuf=" << playback.pssBuffer.size()
                                    << " served=" << playback.picturesServed
                                    << std::dec << std::endl);
                    }
                }
                width = playback.width;
                height = playback.height;
                frameCount = playback.picturesServed;
                // 队列已空且流已结束（多一次兜底：若 guest 还来取图，就在这里置结束闩锁）。
                if (playback.streamEnded && !playback.endLatchSignaled)
                {
                    playback.endLatchSignaled = true;
                    notifyMpegPictureEndUnlocked(rdram, ctx, runtime, mpegAddr);
                }
            }
        }

        mpegGuestWrite32(rdram, mpegAddr + 0x00u, width);
        mpegGuestWrite32(rdram, mpegAddr + 0x04u, height);
        mpegGuestWrite32(rdram, mpegAddr + 0x08u, frameCount);

        if (uint8_t *base = getMemPtr(rdram, mpegAddr))
        {
            const uint32_t iVar1 = *reinterpret_cast<uint32_t *>(base + 0x40);
            if (uint8_t *inner = getMemPtr(rdram, iVar1))
            {
                *reinterpret_cast<uint32_t *>(inner + 0xb0) = 1;
                *reinterpret_cast<uint32_t *>(inner + 0xd8) = (getRegU32(ctx, 5) & 0x0FFFFFFFu) | 0x20000000u;
                *reinterpret_cast<uint32_t *>(inner + 0xe4) = getRegU32(ctx, 6);
                *reinterpret_cast<uint32_t *>(inner + 0xdc) = 0;
                *reinterpret_cast<uint32_t *>(inner + 0xe0) = 0;
            }
        }

        if (haveFrame)
        {
            writeDecodedFrameToGuest(rdram, imageAddr, frame);
            // [EXPERIMENT] 同步出图后立即补发"解码完成"信号，唤醒影片线程。
            const int movieSemaId = g_movieSemaId.load();
            if (movieSemaId >= 0 && runtime != nullptr)
            {
                runtime->eeScheduler().signalSemaphore(movieSemaId, false);
                if (semProbeEnabled())
                {
                    static std::atomic<uint32_t> s_serveProbe{0u};
                    const uint32_t n = s_serveProbe.fetch_add(1u);
                    if (n < 24u || (n % 100u) == 0u)
                    {
                        RUNTIME_LOG("[mpegsem] serve n=" << std::dec << n
                                    << " id=" << movieSemaId
                                    << " frame=" << frameCount << std::endl);
                    }
                }
            }
        }
        else if (frameCount == 0u)
        {
            writeBlankMpegFrame(rdram, imageAddr, width, height);
        }

        setReturnS32(ctx, 0);
    }

    void sceMpegGetPictureRAW8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceMpegGetPictureRAW8", rdram, ctx, runtime);
    }

    void sceMpegGetPictureRAW8xy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceMpegGetPictureRAW8xy", rdram, ctx, runtime);
    }

    void sceMpegInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        PS2X_STUB_ONCE("sceMpegInit");
        installMovieAudioRingHooks(runtime);
        (void)rdram;
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        const uint64_t cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;
        const uint64_t cdStreamBytesProduced = g_mpeg_stub_state.cdStreamBytesProduced;
        const uint64_t cdStreamBytesDemuxed = g_mpeg_stub_state.cdStreamBytesDemuxed;
        const bool cdStreamEofPending = g_mpeg_stub_state.cdStreamEofPending;
        const bool currentCdStreamEofSeen = g_mpeg_stub_state.currentCdStreamEofSeen;
        resetMpegStubStateUnlocked();
        g_mpeg_stub_state.initialized = true;
        g_mpeg_stub_state.cdStreamGeneration = cdStreamGeneration;
        g_mpeg_stub_state.cdStreamBytesProduced = cdStreamBytesProduced;
        g_mpeg_stub_state.cdStreamBytesDemuxed = cdStreamBytesDemuxed;
        g_mpeg_stub_state.cdStreamEofPending = cdStreamEofPending;
        g_mpeg_stub_state.currentCdStreamEofSeen = currentCdStreamEofSeen;
        setReturnU32(ctx, 0u);
    }

    void sceMpegIsEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        const uint32_t mpegAddr = getRegU32(ctx, 4);

        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        g_mpeg_stub_state.initialized = true;
        MpegPlaybackState &playback = getPlaybackState(mpegAddr);
        // Only the producer/demux EOF is authoritative. A sequence_end_code can
        // be observed while more PSS data is still buffered, and a decoder
        // failure before producer EOF may still recover on a later sequence.
        const bool producerEnded =
            g_mpeg_stub_state.currentCdStreamEofSeen &&
            playback.cdStreamGeneration == g_mpeg_stub_state.cdStreamGeneration;
        const bool ended = producerEnded &&
                           (playback.streamEnded || (playback.decoderFailed && playback.sawInput));
        const uint64_t presentationEnd = playback.presentationEndTickQ32;
        const uint64_t currentTickQ32 = runtime != nullptr
                                            ? (runtime->eeScheduler().currentVSyncTick() << 32u)
                                            : std::numeric_limits<uint64_t>::max();
        const bool presentationComplete =
            presentationEnd == std::numeric_limits<uint64_t>::max() ||
            currentTickQ32 >= presentationEnd;

        // [EXPERIMENT] CG 不播时，guest 是否在轮询 IsEnd（等"影片结束"而不是取图）。
        {
            static std::atomic<uint32_t> s_probe{0u};
            const uint32_t np = s_probe.fetch_add(1u, std::memory_order_relaxed);
            if (np < 60u || (np % 50u) == 0u)
            {
                RUNTIME_LOG("[mpegend] n=" << std::dec << np
                            << " mpeg=0x" << std::hex << mpegAddr
                            << " q=" << std::dec << playback.decodedFrames.size()
                            << " eof=" << g_mpeg_stub_state.currentCdStreamEofSeen
                            << " ended=" << playback.streamEnded
                            << " sawIn=" << playback.sawInput
                            << " ret=" << ((ended && playback.decodedFrames.empty() && presentationComplete) ? 1 : 0)
                            << std::dec);
            }
        }

        if (g_mpeg_stub_state.isEndTraceCount < 16u)
        {
            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[MPEG:IsEnd] mpeg=0x" << std::hex << mpegAddr << std::dec
                          << " ended=" << ended
                          << " producerEof=" << producerEnded
                          << " seqEnd=" << playback.sawSequenceEnd
                          << " streamEnded=" << playback.streamEnded
                          << " presentationComplete=" << presentationComplete
                          << " frames=" << playback.decodedFrames.size()
                          << " sawInput=" << playback.sawInput << std::endl;
            });
            ++g_mpeg_stub_state.isEndTraceCount;
        }

        setReturnS32(ctx, (ended && playback.decodedFrames.empty() && presentationComplete) ? 1 : 0);
    }

    void sceMpegIsRefBuffEmpty(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        const MpegPlaybackState &playback = getPlaybackState(mpegAddr);
        // [EXPERIMENT] 与 [mpegend] 配合：判断 guest 是否卡在"参考缓冲未清空"的等待循环。
        {
            static std::atomic<uint32_t> s_probe{0u};
            const uint32_t np = s_probe.fetch_add(1u, std::memory_order_relaxed);
            if (np < 60u || (np % 50u) == 0u)
            {
                RUNTIME_LOG("[refempty] n=" << std::dec << np
                            << " mpeg=0x" << std::hex << mpegAddr
                            << " q=" << std::dec << playback.decodedFrames.size()
                            << " ret=" << (playback.decodedFrames.empty() ? 1 : 0));
            }
        }
        setReturnS32(ctx, playback.decodedFrames.empty() ? 1 : 0);
    }

    void sceMpegReset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t param_1 = getRegU32(ctx, 4);
        {
            std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
            MpegPlaybackState &playback = getPlaybackState(param_1);
            MpegPlaybackState resetState = makeFreshPlaybackStatePreservingConfig(playback);
            if (playback.streamEnded || playback.decoderFailed)
            {
                resetState.sawInput = true;
                resetState.streamEnded = true;
                resetState.cdStreamGeneration = playback.cdStreamGeneration;
            }
            playback = std::move(resetState);
        }
        // 重置视频对象即视为这次播放结束：立即掐掉仍然缓冲着的音轨。
        ps2x::movie_audio::reset();
        uint8_t *base = getMemPtr(rdram, param_1);
        if (!base)
        {
            return;
        }
        uint32_t inner = *reinterpret_cast<uint32_t *>(base + 0x40);
        if (inner == 0u)
            return;
        mpegGuestWrite32(rdram, param_1 + 0x00u, 0u);
        mpegGuestWrite32(rdram, param_1 + 0x04u, 0u);
        mpegGuestWrite32(rdram, param_1 + 0x08u, 0u);
        mpegGuestWrite32(rdram, inner + 0x00, 0u);
        mpegGuestWrite32(rdram, inner + 0x04, 0u);
        mpegGuestWrite32(rdram, inner + 0x08, 0u);
        mpegGuestWrite32(rdram, param_1 + 0x08, 0u);
        mpegGuestWrite32(rdram, inner + 0x80, 0xFFFFFFFFu);
        mpegGuestWrite32(rdram, inner + 0xAC, 0u);
        mpegGuestWrite32(rdram, 0x171904u, 0u);
    }

    void sceMpegResetDefaultPtsGap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void sceMpegSetDecodeMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t mode = getRegU32(ctx, 5);
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        getPlaybackState(mpegAddr).decodeMode = mode;
        setReturnS32(ctx, 0);
    }

    void sceMpegSetDefaultPtsGap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void sceMpegSetImageBuff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t mpegAddr = getRegU32(ctx, 4);
        const uint32_t imageBufferAddr = getRegU32(ctx, 5);
        std::lock_guard<std::mutex> lock(g_mpeg_stub_mutex);
        getPlaybackState(mpegAddr).imageBufferAddr = imageBufferAddr;
        setReturnS32(ctx, 0);
    }
}
