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

        // [实验] C-097：HLE 消费补账，默认关。
        // 宿主接管影片 ADX 播放后，guest 音频环的消费侧不再前进（写侧停在 0x4000）。
        // 打开后，在位置获取入口把宿主“已实际播放”的 PCM 字节补回 guest 的空闲字节链表
        // （头节点 +0xC），让环的空闲量随真实播放恢复，等价于真机音频 DMA 的消费记账。
        bool movieAudioConsumeEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_AUDIO_CONSUME");
                return value != nullptr && value[0] == '1' && value[1] == '\0';
            }();
            return s_enabled;
        }

        void movieRingProbeRecord(uint8_t *rdram, PS2Runtime *runtime, uint32_t ring, int op, int side, uint32_t bytes)
        {
            if (!isMovieRing(ring))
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

        // 只读探针：0x589CF0 的流槽分流门槛。用它确认音频槽到底是因为
        // [slot+4]==0 还是 [slot+0x14]==0，被挡在 publish(mode0) 之外。
        // 槽位算法由 0x589D18..0x589D5C 反推：slot = obj + 0x1310 + 0x74*type。
        void movieStreamSlotProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x589CF0u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t type = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t a2 = freshEntry ? getRegU32(ctx, 6) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            const bool plausible = obj >= 0x00100000u && obj < 0x02000000u && type < 16u;
            const uint32_t slot = plausible ? (obj + 0x1310u + 0x74u * type) : 0u;
            const uint32_t f4 = plausible ? FAST_READ32(slot + 4u) : 0u;
            const uint32_t f14 = plausible ? FAST_READ32(slot + 0x14u) : 0u;

            sub_00589CF0_0x589cf0(rdram, ctx, runtime);

            if (freshEntry && plausible)
            {
                static std::atomic<uint32_t> s_n{0u};
                static std::atomic<uint32_t> s_audio{0u};
                const uint32_t k = s_n.fetch_add(1u);
                const bool isAudioSlot = isMovieRing(f14) && f14 != kMovieVideoRingAddr;
                const uint32_t ka = isAudioSlot ? s_audio.fetch_add(1u) : 0u;
                if ((isAudioSlot && ka < 40u) || (k % 800u) == 0u)
                {
                    RUNTIME_LOG("[slot] n=" << std::dec << k
                                            << " type=" << type
                                            << " audio=" << (isAudioSlot ? 1 : 0)
                                            << " a2=0x" << std::hex << a2
                                            << " ra=0x" << ra
                                            << " f4=0x" << f4
                                            << " f14=0x" << f14
                                            << " ret=0x" << getRegU32(ctx, 2)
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

        // PS2X_MOVIE_FEEDER_PROBE=1：只读观察喂入器（0x567308，虚槽 0x56D588 的实际实现）。
        // 用来确认 guest 交出来的数据是 ADX 码流、PCM，还是 SPU ADPCM。
        void movieFeederProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x567308u);
            uint32_t obj = 0u;
            uint32_t ptr = 0u;
            uint32_t len = 0u;
            if (freshEntry)
            {
                obj = getRegU32(ctx, 4);
                ptr = getRegU32(ctx, 5);
                len = getRegU32(ctx, 6);
            }

            sub_00567088_0x567088(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n >= 8u)
            {
                return;
            }
            char bytes[3u * 24u + 1u] = {};
            const uint32_t capped = len < 24u ? len : 24u;
            if (const uint8_t *p = getMemPtr(rdram, ptr))
            {
                for (uint32_t i = 0u; i < capped; ++i)
                {
                    std::snprintf(bytes + i * 3u, 4u, "%02x ", p[i]);
                }
            }
            RUNTIME_LOG("[feeder] n=" << std::dec << n
                                      << " obj=0x" << std::hex << obj
                                      << " cfg=0x" << (obj != 0u ? FAST_READ32(obj + 0x8u) : 0u)
                                      << " base=0x" << (obj != 0u ? FAST_READ32(obj + 0x10u) : 0u)
                                      << " f14=0x" << (obj != 0u ? FAST_READ32(obj + 0x14u) : 0u)
                                      << " f18=0x" << (obj != 0u ? FAST_READ32(obj + 0x18u) : 0u)
                                      << " ptr=0x" << ptr
                                      << std::dec << " len=" << len
                                      << " ret=" << static_cast<int32_t>(getRegU32(ctx, 2))
                                      << " bytes=" << bytes << std::endl);
        }

        // PS2X_MOVIE_SINK_PROBE=1：0x5570E0 是共用派发器，打印调用者 ra 与参数；
        // 对来自影片线程范围（0x547000–0x548000）的调用额外 dump a2 指向的数据。
        void movieSinkCallProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x5570E0u);
            uint32_t ra = 0u;
            uint32_t a1 = 0u;
            uint32_t a2 = 0u;
            if (freshEntry)
            {
                ra = getRegU32(ctx, 31);
                a1 = getRegU32(ctx, 5);
                a2 = getRegU32(ctx, 6);
            }

            sub_005570E0_0x5570e0(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            static std::atomic<uint32_t> s_pump{0u};
            const bool pumpCall = (ra >= 0x547000u && ra < 0x548000u);
            const uint32_t n = s_n.fetch_add(1u);
            const uint32_t pn = pumpCall ? s_pump.fetch_add(1u) : 0u;
            if (!pumpCall && n >= 12u)
            {
                return;
            }
            char bytes[3u * 24u + 1u] = {};
            if (pumpCall && pn < 6u && a2 < 0x2000000u && a2 + 24u <= 0x2000000u)
            {
                if (const uint8_t *p = getMemPtr(rdram, a2))
                {
                    for (uint32_t i = 0u; i < 24u; ++i)
                    {
                        std::snprintf(bytes + i * 3u, 4u, "%02x ", p[i]);
                    }
                }
            }
            RUNTIME_LOG("[sinkprobe] n=" << std::dec << n
                                         << " pump=" << (pumpCall ? 1 : 0)
                                         << " ra=0x" << std::hex << ra
                                         << " a1=0x" << a1
                                         << " a2=0x" << a2
                                         << std::dec << " ret=" << static_cast<int32_t>(getRegU32(ctx, 2))
                                         << " bytes=" << bytes << std::endl);
        }

        // 0x542110 内部 jalr [0x998F40]：运行期注册的回调。指针为空时整个调用被跳过。
        // 探针用来确认它是否被注册、是否被调用，以及调用时的参数。
        void movieOutCallbackProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x542110u);
            const uint32_t callback = FAST_READ32(0x998F40u);
            const uint32_t cbHi = FAST_READ32(0x998F44u);
            const uint32_t f30 = FAST_READ32(0x998F30u);
            const uint32_t f38 = FAST_READ32(0x998F38u);
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);

            sub_00542110_0x542110(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[outcb] n=" << std::dec << n
                                         << " cb=0x" << std::hex << callback
                                         << ":0x" << cbHi
                                         << " f30=0x" << f30
                                         << " f38=0x" << f38
                                         << " a0=0x" << a0
                                         << " a1=0x" << a1
                                         << " a2=0x" << a2
                                         << std::dec << " ret=" << getRegU32(ctx, 2) << std::endl);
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

        bool movieTraceEnabled()
        {
            const MovieTraceConfig &cfg = movieTraceConfig();
            return !cfg.sampleAddrs.empty() || !cfg.regions.empty();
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

        // 0x592880 = SJ 影片每帧步进（GetPicture 的唯一调用者）。
        // 它先调 0x592B38 做前置检查：[[obj+0x1FC0]+0x168] 为 0 且 0x594618()==0 时，
        // 整帧提前返回、不取图。这里只观察入口处的对象状态，用来判断卡住时该全局字段
        // 是否为空（B/C 卡住 vs D 正常 的对照）。
        void movieStepProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x592880u);
            const uint32_t obj = getRegU32(ctx, 4);
            sub_00592880_0x592880(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            static uint32_t s_n = 0u;
            const uint32_t n = s_n++;
            uint32_t s0 = 0u;
            uint32_t f168 = 0u;
            // [PROBE] 0x595778 的提前返回条件就是 [[obj+0x1FC0]+0x1128]!=0；
            // 卡住时取图会停，所以把 0x1128 / 0x113C / 0x1140 一起打出来看谁先翻位。
            uint32_t f1128 = 0u;
            uint32_t f113c = 0u;
            uint32_t f1140 = 0u;
            if (obj >= 0x100000u && obj < 0x2000000u)
            {
                s0 = FAST_READ32(obj + 0x1FC0u);
                if (s0 >= 0x100000u && s0 < 0x2000000u)
                {
                    f168 = FAST_READ32(s0 + 0x168u);
                    f1128 = FAST_READ32(s0 + 0x1128u);
                    f113c = FAST_READ32(s0 + 0x113Cu);
                    f1140 = FAST_READ32(s0 + 0x1140u);
                }
            }
            static uint32_t s_last = 0xFFFFFFFFu;
            if (f1128 != s_last || (n % 60u) == 0u)
            {
                s_last = f1128;
                RUNTIME_LOG("[mstep] n=" << std::dec << n
                                          << " obj=0x" << std::hex << obj
                                          << " s0=0x" << s0
                                          << " f168=0x" << f168
                                          << " f1128=0x" << f1128
                                          << " f113c=0x" << f113c
                                          << " f1140=0x" << f1140
                                          << std::dec << std::endl);
            }
        }

        // 0x594618 = 0x592B38 里“数据是否就绪”的辅助检查。
        // 0x592B38 的提前返回条件是 [[obj+0x1FC0]+0x168]==0 且本函数返回 0；
        // 实测 f168 在 B（卡）和 D（正常）都是 0，所以判别量落在这个返回值上。
        void movieReadyCheckProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x594618u);
            const uint32_t a0 = getRegU32(ctx, 4);
            sub_00594618_0x594618(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            const uint32_t ret = getRegU32(ctx, 2);
            static uint32_t s_n = 0u;
            const uint32_t n = s_n++;
            static uint32_t s_last = 0xFFFFFFFFu;
            if (ret != s_last || (n % 60u) == 0u)
            {
                s_last = ret;
                RUNTIME_LOG("[mready] n=" << std::dec << n
                                           << " a0=0x" << std::hex << a0
                                           << " ret=0x" << ret << std::dec << std::endl);
            }
            // [mready-x] 槽位数组状态：[obj+0x1FC0]+0x178 是数量，+0x180 起步长 0xF0。
            // 0x594618 找到“零值槽”就把它置 1 并返回该槽地址（非 0 → 本帧不解码）。
            if (n < 24u || (n % 60u) == 0u)
            {
                uint32_t inner = 0u, cnt = 0u, e0 = 0u, e1 = 0u, e2 = 0u, e3 = 0u;
                uint32_t q0 = 0u, q1 = 0u;
                if (a0 >= 0x100000u && a0 < 0x2000000u)
                {
                    inner = FAST_READ32(a0 + 0x1FC0u);
                    if (inner >= 0x100000u && inner < 0x2000000u)
                    {
                        cnt = FAST_READ32(inner + 0x178u);
                        e0 = FAST_READ32(inner + 0x180u);
                        e1 = FAST_READ32(inner + 0x180u + 0xF0u);
                        e2 = FAST_READ32(inner + 0x180u + 0x1E0u);
                        e3 = FAST_READ32(inner + 0x180u + 0x2D0u);
                        // +0x58 是“显示可领取”标志：0x594738 要求它 == -1 且 state==2/4。
                        q0 = FAST_READ32(inner + 0x180u + 0x58u);
                        q1 = FAST_READ32(inner + 0x180u + 0xF0u + 0x58u);
                        if (g_ps2SlotWatchBase == 0u)
                        {
                            g_ps2SlotWatchBase = inner + 0x178u;
                            RUNTIME_LOG("[slotwatch-on] base=0x" << std::hex << g_ps2SlotWatchBase
                                                                  << " inner=0x" << inner << std::dec << std::endl);
                        }
                    }
                }
                RUNTIME_LOG("[mready-x] n=" << std::dec << n
                                            << " inner=0x" << std::hex << inner
                                            << " cb=0x" << FAST_READ32(0x99BFA0u)
                                            << " cnt=" << std::dec << cnt
                                            << " e=" << e0 << "/" << e1 << "/" << e2 << "/" << e3
                                            << " q=0x" << std::hex << q0 << "/0x" << q1
                                            << " ret=0x" << ret
                                            << " stop=0x" << ctx->pc << std::dec << std::endl);
            }
        }

        // 0x592B38 = 影片步进的前置检查（带协程式重入标签）。
        // 直接测它本身的返回值：非 0 会让调用者整帧提前返回、不调 GetPicture。
        void movieStepCheckProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x592B38u);
            const uint32_t obj = getRegU32(ctx, 4);
            sub_00592B38_0x592b38(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            const uint32_t ret = getRegU32(ctx, 2);
            const uint32_t s0 = obj != 0u ? FAST_READ32(obj + 0x1FC0u) : 0u;
            const uint32_t f168 = s0 != 0u ? FAST_READ32(s0 + 0x168u) : 0u;
            static uint32_t s_n = 0u;
            const uint32_t n = s_n++;
            static uint32_t s_last = 0xFFFFFFFFu;
            if (ret != s_last || (n % 120u) == 0u)
            {
                s_last = ret;
                RUNTIME_LOG("[mcheck] n=" << std::dec << n
                                           << " obj=0x" << std::hex << obj
                                           << " s0=0x" << s0
                                           << " f168=0x" << f168
                                           << " ret=0x" << ret << std::dec << std::endl);
            }
            // [mcheck-x] 函数没回到 0x5928E0 就退出：说明内部某一跳被截断/卡住。
            if (ctx->pc != 0x5928E0u && (n < 24u || (n % 100u) == 0u))
            {
                RUNTIME_LOG("[mcheck-x] n=" << std::dec << n
                                            << " stop=0x" << std::hex << ctx->pc
                                            << " ra=0x" << getRegU32(ctx, 31)
                                            << " ret=0x" << ret << std::dec << std::endl);
            }
        }

        // [relcnt] 槽位释放链（显示/呈现）各入口的调用计数：
        // 0x58F638 -> 0x58FBD8 -> 0x593CC8 -> 0x594068 -> 0x5946E0（把槽位清 0）。
        // 用来判断“卡死之后这条释放链还在不在跑”。
        void movieReleaseCountProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            switch (pc)
            {
            case 0x58F638u: sub_0058F638_0x58f638(rdram, ctx, runtime); break;
            case 0x58FBD8u: sub_0058FBD8_0x58fbd8(rdram, ctx, runtime); break;
            case 0x593CC8u: sub_00593CC8_0x593cc8(rdram, ctx, runtime); break;
            case 0x594068u: sub_00594068_0x594068(rdram, ctx, runtime); break;
            case 0x5946E0u: sub_005946E0_0x5946e0(rdram, ctx, runtime); break;
            default: return;
            }
            static const uint32_t kPcs[5] = {0x58F638u, 0x58FBD8u, 0x593CC8u, 0x594068u, 0x5946E0u};
            static uint32_t s_n[5] = {};
            for (int i = 0; i < 5; ++i)
            {
                if (kPcs[i] != pc)
                {
                    continue;
                }
                const uint32_t n = s_n[i]++;
                if (n < 12u || (n % 60u) == 0u)
                {
                    RUNTIME_LOG("[relcnt] pc=0x" << std::hex << pc
                                                 << " n=" << std::dec << n << std::endl);
                }
                break;
            }
        }

        // [relent] 本轮探针：释放函数 sub_00594068 的全部函数表入口 + 0x593AF8 + 0x57C1C8。
        // 入口一律在调用前打印（函数内可能 checkpoint 让出，调用后打印会丢失）。
        void movieReleaseEntryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            int idx = -1;
            switch (pc)
            {
            case 0x594068u: idx = 0; break;
            case 0x5940A0u: idx = 1; break;
            case 0x5940D8u: idx = 2; break;
            case 0x5940E8u: idx = 3; break;
            case 0x594128u: idx = 4; break;
            case 0x59416Cu: idx = 5; break;
            case 0x593AF8u: idx = 6; break;
            case 0x57C1C8u: idx = 7; break;
            default: return;
            }
            static std::atomic<uint32_t> s_n[8];
            const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
            if (n < 12u || (n % 120u) == 0u)
            {
                uint32_t cnt = 0u, s0 = 0u, s1 = 0u;
                const uint32_t inner = FAST_READ32(0x19CAD60u + 0x1FC0u);
                if (inner >= 0x100000u && inner < 0x2000000u)
                {
                    cnt = FAST_READ32(inner + 0x178u);
                    s0 = FAST_READ32(inner + 0x180u);
                    s1 = FAST_READ32(inner + 0x180u + 0xF0u);
                }
                const uint32_t a0 = getRegU32(ctx, 4);
                uint32_t s188 = 0u;
                if (a0 >= 0x100000u && a0 < 0x2000000u)
                {
                    s188 = FAST_READ32(a0 + 0x188u);
                }
                RUNTIME_LOG("[relent] pc=0x" << std::hex << pc
                                           << " n=" << std::dec << n
                                           << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                           << " a0=0x" << a0
                                           << " s188=0x" << s188
                                           << " cnt=" << std::dec << cnt
                                           << " s=" << s0 << "/" << s1
                                           << std::dec << std::endl);
            }
            switch (pc)
            {
            case 0x594068u:
            case 0x5940A0u:
            case 0x5940D8u:
            case 0x5940E8u:
            case 0x594128u:
            case 0x59416Cu: sub_00594068_0x594068(rdram, ctx, runtime); break;
            case 0x593AF8u: sub_00593AF8_0x593af8(rdram, ctx, runtime); break;
            case 0x57C1C8u: sub_0057C1B0_0x57c1b0(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [vcall] 虚表分发器 0x59C820 入口探针：记录“谁在调 present/release 方法”。
        // 分发器：vt = READ32(a0 + a1*0x44 + 0x1F3C)；method = READ32(vt + a2*4)（a2 是方法序号）。
        // 只打印目标为 0x594008/0x593D40/0x593E00/0x594738 的调用；另有前 5 条 [vcall-raw] 验证取址。
        void movieVtableDispatchProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x59C820u);
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t a3 = getRegU32(ctx, 7);
            const uint32_t ra = getRegU32(ctx, 31);
            if (freshEntry && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                const uint32_t vt = FAST_READ32(a0 + a1 * 0x44u + 0x1F3Cu);
                uint32_t method = 0u;
                if (vt >= 0x100000u && vt < 0x2000000u && a2 < 64u)
                {
                    method = FAST_READ32(vt + a2 * 4u);
                }
                if (a1 == 2u && a0 == 0x19CAD60u && method != 0u)
                {
                    static std::atomic<uint32_t> s_r2{0u};
                    const uint32_t n2 = s_r2.fetch_add(1u, std::memory_order_relaxed);
                    if (n2 < 24u || (n2 % 120u) == 0u)
                    {
                        RUNTIME_LOG("[vcall-r2] n=" << std::dec << n2
                                                    << " sel=" << a2
                                                    << " method=0x" << std::hex << method
                                                    << " ra=0x" << ra
                                                    << " a0=0x" << a0
                                                    << " a3=0x" << a3
                                                    << std::dec << std::endl);
                    }
                }
                static std::atomic<uint32_t> s_raw{0u};
                const uint32_t rawN = s_raw.fetch_add(1u, std::memory_order_relaxed);
                if (rawN < 5u)
                {
                    RUNTIME_LOG("[vcall-raw] ra=0x" << std::hex << ra
                                                    << " a0=0x" << a0
                                                    << " idx=" << std::dec << a1
                                                    << " sel=" << a2
                                                    << " vt=0x" << std::hex << vt
                                                    << " method=0x" << method
                                                    << std::dec << std::endl);
                }
                if (method == 0x594008u || method == 0x593D40u || method == 0x593E00u || method == 0x594738u || method == 0x59DB28u || method == 0x58A840u)
                {
                    static std::atomic<uint32_t> s_n[6];
                    const int idx = (method == 0x594008u) ? 0 : (method == 0x593D40u) ? 1
                                  : (method == 0x593E00u) ? 2 : (method == 0x594738u) ? 3
                                  : (method == 0x59DB28u) ? 4 : 5;
                    const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                    if (n < 40u || (n % 120u) == 0u)
                    {
                        uint32_t i20d8 = 0u, f4 = 0u, f4c = 0u;
                        if (method == 0x59DB28u && a0 >= 0x100000u && a0 < 0x2000000u)
                        {
                            i20d8 = FAST_READ32(a0 + 0x20D8u);
                            const uint32_t t1 = a0 + 0x1310u + i20d8 * 0x74u;
                            if (t1 >= 0x100000u && t1 < 0x2000000u)
                            {
                                f4 = FAST_READ32(t1 + 4u);
                                f4c = FAST_READ32(t1 + 0x4Cu);
                            }
                        }
                        RUNTIME_LOG("[vcall] method=0x" << std::hex << method
                                                        << " n=" << std::dec << n
                                                        << " ra=0x" << std::hex << ra
                                                        << " a0=0x" << a0
                                                        << " s48=" << std::dec << FAST_READ32(a0 + 0x48u)
                                                        << " idx=" << a1
                                                        << " sel=" << a2
                                                        << " i20d8=" << i20d8
                                                        << " f4=" << f4
                                                        << " f4c=" << f4c
                                                        << " a3=0x" << std::hex << a3
                                                        << std::dec << std::endl);
                    }
                }
            }
            switch (ctx->pc)
            {
            case 0x59C820u: sub_0059C820_0x59c820(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [f58a] 释放助手 func_58A7E0 入口探针：每帧是否进入、a1(行号) 与槽表项 [t1+4]/[t1+0x4C]。
        void movieReleaseHelperProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 40u || (n % 120u) == 0u)
            {
                uint32_t f4 = 0u, f4c = 0u, m11 = 0u, m12 = 0u;
                const uint32_t t1 = a0 + 0x1310u + a1 * 0x74u;
                if (a0 >= 0x100000u && a0 < 0x2000000u && t1 >= 0x100000u && t1 < 0x2000000u)
                {
                    f4 = FAST_READ32(t1 + 4u);
                    f4c = FAST_READ32(t1 + 0x4Cu);
                    if (f4c < 0x1000u)
                    {
                        const uint32_t vtRow = FAST_READ32(a0 + f4c * 0x44u + 0x1F3Cu);
                        if (vtRow >= 0x100000u && vtRow < 0x2000000u)
                        {
                            m11 = FAST_READ32(vtRow + 0x2Cu);
                            m12 = FAST_READ32(vtRow + 0x30u);
                        }
                    }
                }
                RUNTIME_LOG("[f58a] pc=0x" << std::hex << pc
                                           << " n=" << std::dec << n
                                           << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                           << " a0=0x" << a0
                                           << " a1=" << std::dec << a1
                                           << " f4=" << f4
                                           << " f4c=0x" << std::hex << f4c
                                           << " m11=0x" << m11
                                           << " m12=0x" << m12
                                           << std::dec << std::endl);
            }
            switch (pc)
            {
            case 0x58A7E0u:
            case 0x58A840u: sub_0058A7E0_0x58a7e0(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [dgate] 显示线程 sub_0057F130 的释放闸门探针（C-028）：
        //   0x57F1B4 present 之后读 *sp（包指针）与 [display+0x54]（非零则跳过释放循环）；
        //   0x57F1E8 func_57FB08 返回后（需 ==1 才释放）；
        //   0x57F1F8 释放调用之后（到达即说明本次进了释放分支）。
        // 只挂函数 switch 里的 resume 点，避免 ctx->pc 回退到函数头。
        void movieDisplayTickProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t s0 = getRegU32(ctx, 16);
            const uint32_t sp = getRegU32(ctx, 29);
            int idx = -1;
            switch (pc)
            {
            case 0x57F1B4u: idx = 0; break;
            case 0x57F1E8u: idx = 1; break;
            case 0x57F1F8u: idx = 2; break;
            default: break;
            }
            if (idx >= 0)
            {
                static std::atomic<uint32_t> s_n[3];
                const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                if (n < 30u || (n % 120u) == 0u)
                {
                    const bool objOk = (s0 >= 0x100000u && s0 < 0x2000000u);
                    const uint32_t f54 = objOk ? FAST_READ32(s0 + 0x54u) : 0u;
                    const uint32_t f18 = objOk ? FAST_READ32(s0 + 0x18u) : 0u;
                    const uint32_t f84 = objOk ? FAST_READ32(s0 + 0x84u) : 0u;
                    const bool spOk = (sp >= 0x100000u && sp < 0x2000000u);
                    const uint32_t pkt = spOk ? FAST_READ32(sp) : 0u;
                    RUNTIME_LOG("[dgate] pc=0x" << std::hex << pc
                                                << " n=" << std::dec << n
                                                << " s0=0x" << std::hex << s0
                                                << " f54=0x" << f54
                                                << " f18=" << std::dec << f18
                                                << " f84=0x" << std::hex << f84
                                                << " s3=" << std::dec << getRegU32(ctx, 19)
                                                << " s4=" << getRegU32(ctx, 20)
                                                << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                                << " sp=0x" << sp
                                                << " pkt=0x" << pkt
                                                << std::dec << std::endl);
                }
            }
            switch (pc)
            {
            case 0x57F1B4u:
            case 0x57F1E8u:
            case 0x57F1F8u: sub_0057F130_0x57f130(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [rtick] 释放 tick sub_00598920 探针（C-028）：
        //   入口计数（是否每帧进入）、0x59896C 看 func_5989C8 返回（非零则跳过释放分发）。
        // 只挂函数 switch 里的 resume 点。
        void movieReleaseTickProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            // 入口 0x598920 尚未执行 prologue（s0 未赋值），取 a0；0x59896C 时对象已在 s0。
            const uint32_t obj = (pc == 0x598920u) ? a0 : getRegU32(ctx, 16);
            int idx = -1;
            switch (pc)
            {
            case 0x598920u: idx = 0; break;
            case 0x59896Cu: idx = 1; break;
            default: break;
            }
            if (idx >= 0)
            {
                static std::atomic<uint32_t> s_n[2];
                const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                if (n < 30u || (n % 120u) == 0u)
                {
                    uint32_t f48 = 0u, f44 = 0u, f20d8 = 0u, f968 = 0u, f96c = 0u;
                    if (obj >= 0x100000u && obj < 0x2000000u)
                    {
                        f48 = FAST_READ32(obj + 0x48u);
                        f44 = FAST_READ32(obj + 0x44u);
                        f20d8 = FAST_READ32(obj + 0x20D8u);
                        f968 = FAST_READ32(obj + 0x968u);
                        f96c = FAST_READ32(obj + 0x96Cu);
                    }
                    RUNTIME_LOG("[rtick] pc=0x" << std::hex << pc
                                                << " n=" << std::dec << n
                                                << " a0=0x" << std::hex << a0
                                                << " obj=0x" << obj
                                                << " ra=0x" << getRegU32(ctx, 31)
                                                << " v0=0x" << getRegU32(ctx, 2)
                                                << " f48=" << std::dec << f48
                                                << " f44=" << f44
                                                << " f20d8=" << f20d8
                                                << " f968=" << f968
                                                << " f96c=" << f96c
                                                << std::dec << std::endl);
                }
            }
            switch (pc)
            {
            case 0x598920u:
            case 0x59896Cu: sub_00598920_0x598920(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [mupd] 影片更新循环 sub_0058FBD8（C-031）：
        //   0x58FC00 看 func_58FC58 返回（非零则不再调 0x590408）；
        //   0x58FC20 看 0x590408 返回；同时打印 [sp+0xC] 循环继续标志。
        void movieUpdateLoopProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t sp = getRegU32(ctx, 29);
            int idx = -1;
            switch (pc)
            {
            case 0x58FC00u: idx = 0; break;
            case 0x58FC20u: idx = 1; break;
            default: break;
            }
            if (idx >= 0)
            {
                static std::atomic<uint32_t> s_n[2];
                const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    const bool spOk = (sp >= 0x100000u && sp < 0x2000000u);
                    RUNTIME_LOG("[mupd] pc=0x" << std::hex << pc
                                               << " n=" << std::dec << n
                                               << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                               << " s0=0x" << getRegU32(ctx, 16)
                                               << " w0=0x" << (spOk ? FAST_READ32(sp + 0u) : 0u)
                                               << " w4=0x" << (spOk ? FAST_READ32(sp + 4u) : 0u)
                                               << " w8=0x" << (spOk ? FAST_READ32(sp + 8u) : 0u)
                                               << " wC=0x" << (spOk ? FAST_READ32(sp + 12u) : 0u)
                                               << std::dec << std::endl);
                }
            }
            switch (pc)
            {
            case 0x58FC00u:
            case 0x58FC20u: sub_0058FBD8_0x58fbd8(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [drel] 释放驱动 sub_0057FA50（C-035）：入口计数与闸门计数器
        //   [s3+0x7C]（已产出）/ [s3+0x80]（已消费）/ [s3+0x78]；0x57FAD8 证明释放已执行。
        void movieReleaseDriverProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            uint32_t s3 = getRegU32(ctx, 19);
            if (pc == 0x57FA50u) s3 = getRegU32(ctx, 4);
            int idx = -1;
            switch (pc)
            {
            case 0x57FA50u: idx = 0; break;
            case 0x57FAD8u: idx = 1; break;
            default: break;
            }
            if (idx >= 0)
            {
                static std::atomic<uint32_t> s_n[2];
                const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                if (n < 30u || (n % 120u) == 0u)
                {
                    const bool ok = (s3 >= 0x100000u && s3 < 0x2000000u);
                    RUNTIME_LOG("[drel] pc=0x" << std::hex << pc
                                               << " n=" << std::dec << n
                                               << " s3=0x" << std::hex << s3
                                               << " f78=" << (ok ? FAST_READ32(s3 + 0x78u) : 0u)
                                               << " f7c=" << (ok ? FAST_READ32(s3 + 0x7Cu) : 0u)
                                               << " f80=" << (ok ? FAST_READ32(s3 + 0x80u) : 0u)
                                               << std::dec << std::endl);
                }
            }
            switch (pc)
            {
            case 0x57FA50u:
            case 0x57FAD8u: sub_0057FA50_0x57fa50(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [mchk] 影片步进闸门 func_5921A8（C-034）：0x590408 只有它返回 0 才调 0x592880。
        // 逐个 resume 点打印子检查返回：0x2F/0x27 状态、592408/592458/5924A8/5922A0/592588。
        void movieStepGateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            // C-117：0x590640 直接调入口 0x5921A8（内部 resume 点只有协程重入才到），
            // 这里在真入口打印调用次数/返回值/调用点，判定“没人调”还是“返回非 0 挡掉步进”。
            if (pc == 0x5921A8u)
            {
                const uint32_t a0 = getRegU32(ctx, 4);
                const uint32_t a1 = getRegU32(ctx, 5);
                const uint32_t ra = getRegU32(ctx, 31);
                sub_005921A8_0x5921a8(rdram, ctx, runtime);
                const uint32_t ret = getRegU32(ctx, 2);
                // C-131：直接读输入队列计数（inner=[a0+0x1FC0]，p=inner+0x1128）。
                uint32_t qc = 0xFFFFFFFFu, eof = 0xFFFFFFFFu;
                if (a0 >= 0x100000u && a0 < 0x2000000u)
                {
                    const uint32_t inner = FAST_READ32(a0 + 0x1FC0u);
                    if (inner >= 0x100000u && inner < 0x2000000u)
                    {
                        qc = FAST_READ32(inner + 0x1128u + 0xCu);
                        eof = FAST_READ32(inner + 0x1128u + 0x20u);
                    }
                }
                static std::atomic<uint32_t> s_gateN{0u};
                static uint32_t s_gateLast = 0xFFFFFFFFu;
                const uint32_t gn = s_gateN.fetch_add(1u, std::memory_order_relaxed);
                if ((gn % 30u) == 0u || ret != s_gateLast)
                {
                    s_gateLast = ret;
                    RUNTIME_LOG("[mgate] n=" << std::dec << gn
                                             << " a0=0x" << std::hex << a0
                                             << " a1=0x" << a1
                                             << " ra=0x" << ra
                                             << " ret=0x" << ret
                                             << " qc=0x" << qc
                                             << " eof=0x" << eof
                                             << std::dec << std::endl);
                }
                return;
            }
            int idx = -1;
            switch (pc)
            {
            case 0x5921DCu: idx = 0; break; // func_59A008(s0,0x2F)
            case 0x5921F0u: idx = 1; break; // func_59A008(s0,0x27)
            case 0x592218u: idx = 2; break; // func_592408
            case 0x59222Cu: idx = 3; break; // func_592458
            case 0x592240u: idx = 4; break; // func_5924A8
            case 0x592250u: idx = 5; break; // func_5922A0
            case 0x592264u: idx = 6; break; // func_592588
            default: break;
            }
            if (idx >= 0)
            {
                static std::atomic<uint32_t> s_n[7];
                const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    RUNTIME_LOG("[mchk] pc=0x" << std::hex << pc
                                               << " n=" << std::dec << n
                                               << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                               << " s3=" << std::dec << getRegU32(ctx, 19)
                                               << " s1=0x" << std::hex << getRegU32(ctx, 17)
                                               << " s2=0x" << getRegU32(ctx, 18)
                                               << std::dec << std::endl);
                }
            }
            switch (pc)
            {
            case 0x5921DCu:
            case 0x5921F0u:
            case 0x592218u:
            case 0x59222Cu:
            case 0x592240u:
            case 0x592250u:
            case 0x592264u: sub_005921A8_0x5921a8(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [dstep] 解码步进调用链（C-037）：0x595AC8 -> 0x595E60 -> 0x595F90(GetPicture)。
        // 入口计数即可判断是“没人调”还是“被调用但内部早退”。
        void movieDecodeStepProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            int idx = -1;
            switch (pc)
            {
            case 0x595AC8u: idx = 0; break;
            case 0x595E60u: idx = 1; break;
            default: break;
            }
            if (idx >= 0)
            {
                static std::atomic<uint32_t> s_n[2];
                const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    RUNTIME_LOG("[dstep] pc=0x" << std::hex << pc
                                                << " n=" << std::dec << n
                                                << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                                << " a1=0x" << getRegU32(ctx, 5)
                                                << " ra=0x" << getRegU32(ctx, 31)
                                                << std::dec << std::endl);
                }
            }
            switch (pc)
            {
            case 0x595AC8u: sub_00595AC8_0x595ac8(rdram, ctx, runtime); break;
            case 0x595E60u: sub_00595E60_0x595e60(rdram, ctx, runtime); break;
            default: return;
            }
        }

        // [stepent] 步进入口/闸门（C-038）：0x592880 入口打印 ra（谁调它），
        // 0x590648 打印 func_5921A8 返回与 s1（确认 s1&2 分支是否走到）。
        void movieStepEntryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            if (pc == 0x592880u)
            {
                static std::atomic<uint32_t> s_n{0u};
                const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    RUNTIME_LOG("[stepent] pc=0x" << std::hex << pc
                                                 << " n=" << std::dec << n
                                                 << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                                 << " a0=0x" << getRegU32(ctx, 4)
                                                 << std::dec << std::endl);
                }
                sub_00592880_0x592880(rdram, ctx, runtime);
                return;
            }
            if (pc == 0x590648u)
            {
                static std::atomic<uint32_t> s_n{0u};
                const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    RUNTIME_LOG("[stepent] pc=0x" << std::hex << pc
                                                 << " n=" << std::dec << n
                                                 << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                                 << " s1=0x" << getRegU32(ctx, 17)
                                                 << " s0=0x" << getRegU32(ctx, 16)
                                                 << std::dec << std::endl);
                }
                sub_00590408_0x590408(rdram, ctx, runtime);
                return;
            }
        }

        // [sgate] 步进早退闸门（C-039）：0x5928E0 看 func_592B38 返回值与 inner+0x168；
        // 0x592B88 看 func_594618 返回值。非零即 0x592880 在调 GetPicture 前早退。
        void movieStepEarlyExitProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            if (pc == 0x5928E0u)
            {
                const uint32_t inner = getRegU32(ctx, 19);
                const bool ok = (inner >= 0x100000u && inner < 0x2000000u);
                static std::atomic<uint32_t> s_n{0u};
                const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    RUNTIME_LOG("[sgate] pc=0x" << std::hex << pc
                                                << " n=" << std::dec << n
                                                << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                                << " inner=0x" << inner
                                                << " f168=0x" << (ok ? (uint32_t)READ32(inner + 0x168u) : 0u)
                                                << " f16c=0x" << (ok ? (uint32_t)READ32(inner + 0x16Cu) : 0u)
                                                << " f2c=0x" << (ok ? (uint32_t)READ32(inner + 0x2Cu) : 0u)
                                                << std::dec << std::endl);
                }
                sub_00592880_0x592880(rdram, ctx, runtime);
                return;
            }
            if (pc == 0x592B88u)
            {
                static std::atomic<uint32_t> s_n{0u};
                const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
                if ((n % 30u) == 0u)
                {
                    RUNTIME_LOG("[sgate] pc=0x" << std::hex << pc
                                                << " n=" << std::dec << n
                                                << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                                << std::dec << std::endl);
                }
                sub_00592B38_0x592b38(rdram, ctx, runtime);
                return;
            }
        }

        // [pkt] present 产包点（C-042）：0x593E2C 是 func_594500 的返回点，
        // 打印其返回值（应为包指针，写到 [a2]）；a2/sp 同为 0x1fffdf0 时，v0 直接决定 pkt。
        void moviePacketProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x593E2Cu)
            {
                static std::atomic<uint32_t> s_n{0u};
                const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
                if (n < 30u || (n % 120u) == 0u)
                {
                    RUNTIME_LOG("[pkt] pc=0x" << std::hex << ctx->pc
                                              << " n=" << std::dec << n
                                              << " v0=0x" << std::hex << getRegU32(ctx, 2)
                                              << " slot=0x" << getRegU32(ctx, 19)
                                              << " outp=0x" << getRegU32(ctx, 18)
                                              << std::dec << std::endl);
                }
                sub_00593E00_0x593e00(rdram, ctx, runtime);
                return;
            }
        }

        // [pq] 包队列闸门（C-045）：0x59BAC0(obj,a1=[pkt+0x14],a2=[pkt+0x18]) 的返回值决定
        // present 是否保留包（0x593DAC 处非零才保留）。打印队列字 +0xFBC/+0xFC0 与 +0xA44。
        void moviePacketQueueProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = getRegU32(ctx, 4);
            const bool ok = (obj >= 0x100000u && obj < 0x2000000u);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            sub_0059BAC0_0x59bac0(rdram, ctx, runtime);
            const uint32_t ret = getRegU32(ctx, 2);
            if (n < 30u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[pq] n=" << std::dec << n
                                      << " obj=0x" << std::hex << obj
                                      << " a1=0x" << getRegU32(ctx, 5)
                                      << " a2=0x" << getRegU32(ctx, 6)
                                      << " fA44=0x" << (ok ? (uint32_t)READ32(obj + 0xA44u) : 0u)
                                      << " fFBC=0x" << (ok ? (uint32_t)READ32(obj + 0xFBCu) : 0u)
                                      << " fFC0=0x" << (ok ? (uint32_t)READ32(obj + 0xFC0u) : 0u)
                                      << " ret=0x" << ret
                                      << std::dec << std::endl);
            }
        }

        // [aq] 队列字段更新源（C-047）：0x59B428 的 func_59A928 经 a1/a2 输出新值，
        // 随后 0x59B438/0x59B43C 写入 sub-obj+0x28C/0x290（= 影片对象 +0xFBC/+0xFC0）。
        void movieQueueStateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t o1 = getRegU32(ctx, 5);
            const uint32_t o2 = getRegU32(ctx, 6);
            const bool ok1 = (o1 >= 0x100000u && o1 < 0x2000000u);
            const bool ok2 = (o2 >= 0x100000u && o2 < 0x2000000u);
            const uint32_t inb1 = ok1 ? FAST_READ32(o1) : 0u;
            const uint32_t inb2 = ok2 ? FAST_READ32(o2) : 0u;
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            sub_0059A928_0x59a928(rdram, ctx, runtime);
            if (n < 30u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[aq] n=" << std::dec << n
                                      << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                      << " o1=0x" << o1 << " o2=0x" << o2
                                      << " in1=0x" << inb1 << " in2=0x" << inb2
                                      << " out1=0x" << (ok1 ? (uint32_t)FAST_READ32(o1) : 0u)
                                      << " out2=0x" << (ok2 ? (uint32_t)FAST_READ32(o2) : 0u)
                                      << " v0=0x" << getRegU32(ctx, 2)
                                      << std::dec << std::endl);
            }
        }

        // [q3] 队列字段写入者入口（C-049）：0x59B3E0 入口打印 ra/a0/a1/a2/sp 与 [sp]/[sp+4]。
        // 入口钩子可靠（不依赖返回地址分发）。
        void movieQueueWriterEntryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t sp = getRegU32(ctx, 29);
            const bool ok = (sp >= 0x100000u && sp < 0x2000000u);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 30u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[q3] n=" << std::dec << n
                                      << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                      << " a0=0x" << getRegU32(ctx, 4)
                                      << " a1=0x" << getRegU32(ctx, 5)
                                      << " a2=0x" << getRegU32(ctx, 6)
                                      << " sp=0x" << sp
                                      << " s0=0x" << (ok ? (uint32_t)READ32(sp) : 0u)
                                      << " s4=0x" << (ok ? (uint32_t)READ32(sp + 4u) : 0u)
                                      << std::dec << std::endl);
            }
            sub_0059B3E0_0x59b3e0(rdram, ctx, runtime);
        }

        // [q8] 0x59A808 的调用者：0x59A808 入口（它尾调 0x59B3E0，入口钩子可靠），打印 ra/a0。
        // 追加 C-074 闸门读数：obj+0x48/0x50/0x970 与 inner(=obj+0xD30)+0x2A8/0x2AC/0x2CC。
        // 读数在调用 sub_0059A808 之前取，即 func_59A8C8/59A858 看到的同一帧初值。
        void movieQueueWriterCallerProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            static uint32_t s_prev[6] = {};
            static bool s_havePrev = false;
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            const uint32_t obj = getRegU32(ctx, 4);
            uint32_t f48 = 0u, f50 = 0u, f970 = 0u, i2A8 = 0u, i2AC = 0u, i2CC = 0u;
            if (obj >= 0x100000u && obj + 0x974u < 0x2000000u)
            {
                f48 = FAST_READ32(obj + 0x48u);
                f50 = FAST_READ32(obj + 0x50u);
                f970 = FAST_READ32(obj + 0x970u);
                const uint32_t inner = obj + 0xD30u;
                i2A8 = FAST_READ32(inner + 0x2A8u);
                i2AC = FAST_READ32(inner + 0x2ACu);
                i2CC = FAST_READ32(inner + 0x2CCu);
            }
            const uint32_t cur[6] = {f48, f50, f970, i2A8, i2AC, i2CC};
            bool changed = !s_havePrev;
            for (int i = 0; i < 6; ++i)
            {
                if (cur[i] != s_prev[i])
                {
                    changed = true;
                    s_prev[i] = cur[i];
                }
            }
            s_havePrev = true;
            if (n < 30u || changed || (n % 120u) == 0u)
            {
                // 时钟源读数（C-076 后续）：59AE00→588750 的输出 = max(tick, obj+0x11A8)，
                // 存入 stream+0x28C（=[obj+0xFBC]，即 f13 的来源）。
                uint64_t q11A8 = 0u, g6B20 = 0u;
                uint32_t f1020 = 0u, p2004 = 0u, s24 = 0u, s28 = 0u, g6B28 = 0u, g6B2C = 0u;
                if (obj >= 0x100000u && obj + 0x2008u < 0x2000000u)
                {
                    f1020 = FAST_READ32(obj + 0x1020u);
                    q11A8 = READ64(obj + 0x11A8u);
                    p2004 = FAST_READ32(obj + 0x2004u);
                    if (p2004 >= 0x100000u && p2004 + 0x2Cu < 0x2000000u)
                    {
                        s24 = FAST_READ32(p2004 + 0x24u);
                        s28 = FAST_READ32(p2004 + 0x28u);
                    }
                }
                g6B20 = READ64(0x7B6B20u);
                g6B28 = FAST_READ32(0x7B6B28u);
                g6B2C = FAST_READ32(0x7B6B2Cu);
                RUNTIME_LOG("[q8] n=" << std::dec << n
                                      << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                      << " a0=0x" << obj
                                      << " a1=0x" << getRegU32(ctx, 5)
                                      << " a2=0x" << getRegU32(ctx, 6)
                                      << " sp=0x" << getRegU32(ctx, 29)
                                      << " f48=" << std::dec << f48
                                      << " f50=" << f50
                                      << " f970=" << f970
                                      << " i2A8=" << i2A8
                                      << " i2AC=" << i2AC
                                      << " i2CC=" << i2CC
                                      << " f1020=" << f1020
                                      << " q11A8=0x" << std::hex << q11A8
                                      << " p2004=0x" << p2004
                                      << " s24=" << std::dec << s24
                                      << " s28=" << s28
                                      << " g6B20=0x" << std::hex << g6B20
                                      << " g6B28=" << std::dec << g6B28
                                      << " g6B2C=" << g6B2C
                                      << std::dec << std::endl);
            }
            sub_0059A808_0x59a808(rdram, ctx, runtime);
        }

        // [clk] 时钟链定位（C-077）：5A2630 返回 tick，59CAF0 用 max(tick, [obj+0x11A8]) 产出位置。
        void movieClockTickProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t sp = getRegU32(ctx, 29);
            const bool inRamSp = sp >= 0x100000u && sp < 0x2000000u;
            const uint32_t sp0 = inRamSp ? FAST_READ32(sp) : 0u;
            const uint32_t sp30 = inRamSp ? FAST_READ32(sp + 0x30u) : 0u;
            const uint32_t sp34 = inRamSp ? FAST_READ32(sp + 0x34u) : 0u;
            const bool movieSp = sp >= 0x780000u && sp < 0x790000u;
            const uint32_t tid = runtime != nullptr ? runtime->eeScheduler().currentThreadId() : 0;
            sub_005A2630_0x5a2630(rdram, ctx, runtime);
            static std::atomic<uint32_t> s_n{0u};
            static std::atomic<uint32_t> s_nm{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            const uint32_t nm = movieSp ? s_nm.fetch_add(1u, std::memory_order_relaxed) : 0u;
            if (n < 8u || (n % 120u) == 0u || (movieSp && (nm < 8u || (nm % 60u) == 0u)))
            {
                RUNTIME_LOG("[clk] tick n=" << std::dec << n
                                            << " nm=" << nm
                                            << " tid=" << tid
                                            << " sp=0x" << std::hex << sp
                                            << " sp0=0x" << sp0
                                            << " sp30=0x" << sp30
                                            << " sp34=0x" << sp34
                                            << " ret=0x" << std::hex << getRegU32(ctx, 2)
                                            << " f7CCB34=0x" << FAST_READ32(0x7CCB34u)
                                            << " f7B6B28=" << std::dec << FAST_READ32(0x7B6B28u)
                                            << std::endl);
            }
        }

        void movieClockCalcProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t a3 = getRegU32(ctx, 7);
            const uint32_t ra = getRegU32(ctx, 31);
            const bool ok = (a1 >= 0x100000u && a1 < 0x2000000u) &&
                            (a2 >= 0x100000u && a2 < 0x2000000u) &&
                            (a3 >= 0x100000u && a3 < 0x2000000u);
            const uint64_t qA1 = ok ? READ64(a1) : 0u;
            const uint64_t qA2 = ok ? READ64(a2) : 0u;
            const uint32_t fA2_8 = ok ? FAST_READ32(a2 + 8u) : 0u;
            const uint32_t m8 = ok ? FAST_READ32(a1 + 8u) : 0u;
            const uint32_t m30 = ok ? FAST_READ32(a1 + 0x30u) : 0u;
            const uint32_t m34 = ok ? FAST_READ32(a1 + 0x34u) : 0u;
            const uint32_t tid = runtime != nullptr ? runtime->eeScheduler().currentThreadId() : 0;
            // [实验] C-092：绕开 549738 注入被 resume 覆盖的问题，直接在 59CAF0 入口
            // 把 a1（位置目标）按墙钟写一遍，验证“位置输入是否为 OP 冻结的闸门”。
            uint32_t forced = 0u;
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
                forced = static_cast<uint32_t>((us * 44100ull) / 1000000ull);
                FAST_WRITE32(a1, forced);
            }
            sub_0059CAF0_0x59caf0(rdram, ctx, runtime);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 8u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[clk] calc n=" << std::dec << n
                                            << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                            << " ra=0x" << ra
                                            << " a1p=0x" << a1
                                            << " a2p=0x" << a2
                                            << " a3p=0x" << a3
                                            << " qA1=0x" << qA1
                                            << " qA2=0x" << qA2
                                            << " m8=0x" << m8
                                            << " m30=0x" << m30
                                            << " m34=0x" << m34
                                            << " forced=" << std::dec << forced
                                            << " tid=" << std::dec << tid
                                            << " fA2p8=" << std::dec << fA2_8
                                            << " out=0x" << std::hex << (ok ? READ64(a3) : 0u)
                                            << std::dec << std::endl);
            }
        }

        // [clk] t38：5496E8→549738 产出位置与速率（549738 是 libsd 传输计时）。
        void movieAudioClockProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t h = getRegU32(ctx, 4);
            const uint32_t o1 = getRegU32(ctx, 5);
            const uint32_t o2 = getRegU32(ctx, 6);
            const uint32_t ra = getRegU32(ctx, 31);
            const uint32_t tid = runtime != nullptr ? runtime->eeScheduler().currentThreadId() : 0;
            const bool ok = (h >= 0x100000u && h < 0x2000000u) &&
                            (o1 >= 0x100000u && o1 < 0x2000000u) &&
                            (o2 >= 0x100000u && o2 < 0x2000000u);
            uint32_t h88 = 0u, h9C = 0u, h158 = 0u, h160 = 0u, h168 = 0u, hA0 = 0u;
            // C-093：5495A0 的 state∈{3,4} 分支还直接加 [h+0xA4]、[h+0xA8]。
            uint32_t hA4 = 0u, hA8 = 0u;
            // C-084：5495A0 的位置公式经由 543D00/543B68/5426C0/54A7B0 读下面这些字段。
            // 这里在调用前一次性取出，判定“DMA 计数”到底是不是真 0、在哪一层断掉。
            uint32_t p4 = 0u, p4b = 0u, p4b14 = 0u, p4_2C = 0u;
            uint32_t p4_34 = 0u, p4b90 = 0u, p4b94 = 0u;
            uint32_t pC = 0u, pC8 = 0u, pC8b = 0u, pC8bM24 = 0u;
            uint32_t h18 = 0u, h18Vt = 0u, h18M24 = 0u;
            uint32_t gAEB8 = 0u, gAEB0 = 0u;
            const auto inRam = [](uint32_t addr) { return addr >= 0x100000u && addr < 0x2000000u; };
            if (ok)
            {
                h88 = FAST_READ32(h + 0x88u);
                h9C = FAST_READ32(h + 0x9Cu);
                h158 = FAST_READ32(h + 0x158u);
                h160 = FAST_READ32(h + 0x160u);
                h168 = FAST_READ32(h + 0x168u);
                hA0 = FAST_READ32(h + 0xA0u);
                hA4 = FAST_READ32(h + 0xA4u);
                hA8 = FAST_READ32(h + 0xA8u);
                // 543D00(p4) → [[p4+4]+0x14]；543B68(p4) → [p4+0x2C]
                p4 = FAST_READ32(h + 4u);
                if (inRam(p4))
                {
                    p4b = FAST_READ32(p4 + 4u);
                    p4_2C = FAST_READ32(p4 + 0x2Cu);
                    p4_34 = FAST_READ32(p4 + 0x34u);
                    if (inRam(p4b))
                    {
                        p4b14 = FAST_READ32(p4b + 0x14u);
                        // 0x5434C0 的提交闸门：可用量 = [stream+0x94] - [group+0x34]，
                        // 写入块大小取 min([stream+0x90], 可用量)。两个游标不动 → 提交停。
                        p4b90 = FAST_READ32(p4b + 0x90u);
                        p4b94 = FAST_READ32(p4b + 0x94u);
                    }
                }
                // 5426C0(pC) → 561AB0：pC+8 → obj+8 → vtable+0x24（a1=0）
                pC = FAST_READ32(h + 0xCu);
                if (inRam(pC))
                {
                    pC8 = FAST_READ32(pC + 8u);
                    if (inRam(pC8))
                    {
                        pC8b = FAST_READ32(pC8 + 8u);
                        if (inRam(pC8b))
                        {
                            const uint32_t vt = FAST_READ32(pC8b);
                            pC8bM24 = inRam(vt) ? FAST_READ32(vt + 0x24u) : 0u;
                        }
                    }
                }
                // 54A7B0(h,0)：h+0x18 → obj → vtable+0x24（a1=1）
                h18 = FAST_READ32(h + 0x18u);
                if (inRam(h18))
                {
                    h18Vt = FAST_READ32(h18);
                    h18M24 = inRam(h18Vt) ? FAST_READ32(h18Vt + 0x24u) : 0u;
                }
                // 561AB0 的全局闸门（[0x7BAEB8]==1 时再看 [0x7BAEB0]）
                gAEB8 = FAST_READ32(0x7BAEB8u);
                gAEB0 = FAST_READ32(0x7BAEB0u);
            }
            sub_00549738_0x549738(rdram, ctx, runtime);
            // [实验] C-090/C-091：只改位置 out1，不改其他字段；默认关。
            uint32_t expPos = 0u;
            bool expApplied = false;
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
                    expPos = static_cast<uint32_t>((us * 44100ull) / 1000000ull);
                    FAST_WRITE32(o1, expPos);
                    expApplied = true;
                }
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 8u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[clk] t38 n=" << std::dec << n
                                           << " h=0x" << std::hex << h
                                           << " h88=" << std::dec << h88
                                           << " h9C=" << h9C
                                           << " h158=" << h158
                                           << " h160=" << h160
                                           << " h168=" << h168
                                           << " hA0=" << hA0
                                           << " hA4=" << hA4
                                           << " hA8=" << hA8
                                           << " h0=0x" << std::hex << (ok ? FAST_READ32(h) : 0u)
                                           << " h70=0x" << (ok ? FAST_READ32(h + 0x70u) : 0u)
                                           << " g789028=" << std::dec << FAST_READ32(0x789028u)
                                           << " g795620=" << FAST_READ32(0x795620u)
                                           << " out1=0x" << std::hex << (ok ? FAST_READ32(o1) : 0u)
                                           << " out2=0x" << (ok ? FAST_READ32(o2) : 0u)
                                           << " o1p=0x" << o1
                                           << " o2p=0x" << o2
                                           << " ra=0x" << ra
                                           << " tid=" << std::dec << tid
                                           << " exp=" << std::dec << (expApplied ? expPos : 0u)
                                           << " p4=0x" << p4
                                           << " p4b=0x" << p4b
                                           << " p4b14=" << std::dec << p4b14
                                           << " p42C=" << p4_2C
                                           << " p4_34=" << p4_34
                                           << " p4b90=" << p4b90
                                           << " p4b94=" << p4b94
                                           << " pC=0x" << std::hex << pC
                                           << " pC8=0x" << pC8
                                           << " pC8b=0x" << pC8b
                                           << " pC8bM24=0x" << pC8bM24
                                           << " h18=0x" << h18
                                           << " h18Vt=0x" << h18Vt
                                           << " h18M24=0x" << h18M24
                                           << " gAEB8=" << std::dec << gAEB8
                                           << " gAEB0=" << gAEB0
                                           << std::dec << std::endl);
            }
        }

        // [pos] C-093：5495A0 位置公式两项的直接读数（state∈{3,4} 分支）。
        // out1 = [p4+0x2C] - 5426C0(h+0xC) + [h+0xA8] - 54A7B0(h,0) + [h+0xA4]，再 +[h+0x88] 后钳到 ≥0。
        // [实验] C-113：原版消费入口 0x5806F0/0x580720 在产物里不可达（C-112）。
        // 0x580368(a0=影片对象) 内部 0x580504 会把 [0x7B4A08] 递增（实测 1→2）。
        // 这里记录最近一次请求对象，由 0x563FD0 钩子代跑消费：清零标志后以同一对象
        // 再调一次 0x580368。PS2X_MOVIE_START_CONSUME=1 开启，默认关。
        std::atomic<uint32_t> g_movieRequestObj{0u};

        bool movieStartConsumeEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_START_CONSUME");
                return value != nullptr && value[0] == '1' && value[1] == '\0';
            }();
            return s_enabled;
        }

        void movieRequestObjProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x580368u)
            {
                g_movieRequestObj.store(getRegU32(ctx, 4), std::memory_order_relaxed);
            }
            sub_00580368_0x580368(rdram, ctx, runtime);
        }

        // 5426C0(h+0xC) = (0x4000 - 563FD0(pC8b,0)) / 2；563FD0 的返回值 = 564018(obj,0)
        //   = 链表 [obj+0x18] 上所有节点 +0xC 的和（消费字节累计）。
        // 注意：563FD0 内部会跨 dispatch 检查点提前返回，包一层读 v0 会读到残值（实测恒 0x563fd0），
        // 因此在入口直接按静态语义遍历链表求和，不依赖返回寄存器。
        // 54A7B0(h,0) = 563230(h18,1) / 2 = [h18+0xC] / 2（写位置）。
        // TODO(remove)：确认 out1 恒 0 的项后移除。
        void moviePosReadPosProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            // [实验] C-113：代跑缺失的消费入口（等价 0x5806F0：清零后以同一对象调 0x580368）。
            if (movieStartConsumeEnabled())
            {
                const uint32_t pending = FAST_READ32(0x7B4A08u);
                const uint32_t startObj = g_movieRequestObj.load(std::memory_order_relaxed);
                if (pending != 0u && startObj != 0u)
                {
                    FAST_WRITE32(0x7B4A08u, 0u);
                    const uint32_t savedA0 = getRegU32(ctx, 4);
                    const uint32_t savedRa = getRegU32(ctx, 31);
                    SET_GPR_U32(ctx, 4, startObj);
                    SET_GPR_U32(ctx, 31, 0x563FD0u);
                    ctx->pc = 0x580368u;
                    sub_00580368_0x580368(rdram, ctx, runtime);
                    SET_GPR_U32(ctx, 4, savedA0);
                    SET_GPR_U32(ctx, 31, savedRa);
                    ctx->pc = 0x563FD0u;
                    RUNTIME_LOG("[startconsume] pending=" << std::dec << pending
                                << " obj=0x" << std::hex << startObj
                                << " f7B4A08=0x" << FAST_READ32(0x7B4A08u)
                                << std::dec << std::endl);
                }
            }
            const uint32_t obj = getRegU32(ctx, 4);
            const auto inRam = [](uint32_t addr) { return addr >= 0x100000u && addr < 0x2000000u; };
            uint32_t f4 = 0u, head = 0u, count = 0u, sum = 0u;
            if (inRam(obj))
            {
                f4 = FAST_READ32(obj + 4u);
                head = FAST_READ32(obj + 0x18u);
                uint32_t node = head;
                for (int i = 0; i < 64 && inRam(node); ++i)
                {
                    sum += FAST_READ32(node + 0xCu);
                    ++count;
                    node = FAST_READ32(node);
                }
            }
            // [实验] C-097：把宿主已实际播放的 PCM 字节补回空闲链表（只在位置公式调用点做，
            // ra=0x561AF4，即 5426C0 的调用者），使 sum 随真实播放恢复，进而推动 out1=sum/2。
            uint32_t consumeAdd = 0u, sumAfter = sum, consumeHead = head;
            uint64_t consumePlayed = 0u;
            if (movieAudioConsumeEnabled() && ra == 0x561AF4u && inRam(obj))
            {
                consumePlayed = ps2x::movie_audio::playedPcmBytes();
                static std::atomic<uint64_t> s_lastPlayed{0u};
                const uint64_t last = s_lastPlayed.load(std::memory_order_relaxed);
                if (consumePlayed > last)
                    s_lastPlayed.store(consumePlayed, std::memory_order_relaxed);
                const uint64_t delta = consumePlayed > last ? consumePlayed - last : 0u;
                // 环容量 0x4000：sum 是空闲字节数，最多补到满。
                const uint32_t cap = sum < 0x4000u ? 0x4000u - sum : 0u;
                consumeAdd = static_cast<uint32_t>(delta < cap ? delta : cap);
                if (consumeAdd != 0u)
                {
                    if (inRam(head))
                    {
                        FAST_WRITE32(head + 0xCu, FAST_READ32(head + 0xCu) + consumeAdd);
                    }
                    else
                    {
                        // 空链表：挂上启动阶段该链表的首节点 0x7AB410。
                        // TODO(re-eval)：确认 guest 空闲池不会同时复用该节点。
                        constexpr uint32_t kScratchNode = 0x7AB410u;
                        static bool s_attached = false;
                        FAST_WRITE32(kScratchNode + 0x0u, 0u);
                        FAST_WRITE32(kScratchNode + 0x8u, 0u);
                        FAST_WRITE32(kScratchNode + 0xCu, consumeAdd);
                        FAST_WRITE32(obj + 0x18u, kScratchNode);
                        consumeHead = kScratchNode;
                        if (!s_attached)
                        {
                            s_attached = true;
                            RUNTIME_LOG("[consume] attach node=0x" << std::hex << kScratchNode
                                                                    << " obj=0x" << obj
                                                                    << std::dec << " add=" << consumeAdd
                                                                    << std::endl);
                        }
                    }
                    sumAfter = sum + consumeAdd;
                }
            }
            sub_00563EF8_0x563ef8(rdram, ctx, runtime);
            if (ra != 0x561AF4u)
            {
                return;
            }
            if (movieAudioConsumeEnabled())
            {
                static std::atomic<uint32_t> s_cn{0u};
                const uint32_t cn = s_cn.fetch_add(1u, std::memory_order_relaxed);
                if (cn < 8u || (cn % 60u) == 0u)
                {
                    RUNTIME_LOG("[consume] n=" << std::dec << cn
                                               << " played=" << consumePlayed
                                               << " add=" << consumeAdd
                                               << " sum=" << sum << "->" << sumAfter
                                               << " head=0x" << std::hex << consumeHead
                                               << std::dec << " listN=" << count << std::endl);
                }
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 8u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[pos] read n=" << std::dec << n
                                            << " obj=0x" << std::hex << obj
                                            << " f4=0x" << f4
                                            << " head=0x" << head
                                            << std::dec << " listN=" << count
                                            << " sum=" << sum
                                            << std::endl);
            }
        }

        void moviePosAuxPosProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            sub_005631B0_0x5631b0(rdram, ctx, runtime);
            if (ra != 0x54A7F8u)
            {
                return;
            }
            const uint32_t ret = getRegU32(ctx, 2);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 8u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[pos] r563230 n=" << std::dec << n
                                               << " obj=0x" << std::hex << a0
                                               << " a1=0x" << a1
                                               << " ret=0x" << ret
                                               << std::dec << std::endl);
            }
        }

        // [pos18] C-095：判定 `563FD0` 是否真的执行到 `564018`（消费链表求和）。
        // 13:06 的 watch 显示链表 0x7B2810 的最后一次写入停在 [mfstep] n≈2，之后 [pos] 仍被调用到 n=120；
        // 但空链表遍历本来就不会产生写入，无法据此区分“空池”与“563FD0 提前返回”。
        // 入口计数：n 继续涨 → 564018 每帧都在跑（缓冲池真空）；n 停在个位数 → 563FD0 在 5623C0 处提前返回/阻塞。
        // TODO(remove)：定位后移除。
        void movieConsumedSumProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            if (ra == 0x563FF8u)
            {
                static std::atomic<uint32_t> s_n{0u};
                const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
                if (n < 8u || (n % 120u) == 0u)
                {
                    RUNTIME_LOG("[pos18] n=" << std::dec << n
                                             << " obj=0x" << std::hex << getRegU32(ctx, 4)
                                             << " a1=0x" << getRegU32(ctx, 5)
                                             << std::dec << std::endl);
                }
            }
            sub_00564018_0x564018(rdram, ctx, runtime);
        }

        // [scr] 消费游标推进链（C-087）：0x5392D8 由 guest 每步调用，
        // 以 [stream+0x58] 除数和子对象写出量重算 [stream+0x90]/[stream+0x94]。
        void movieStreamCursorProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t st = getRegU32(ctx, 4);
            const bool ok = st >= 0x100000u && st < 0x2000000u;
            uint32_t b90 = 0u, b94 = 0u, divisor = 0u, child = 0u, childF10 = 0u;
            if (ok)
            {
                b90 = FAST_READ32(st + 0x90u);
                b94 = FAST_READ32(st + 0x94u);
                divisor = FAST_READ32(st + 0x58u);
                child = FAST_READ32(st + 8u);
                if (child >= 0x100000u && child < 0x2000000u)
                {
                    childF10 = FAST_READ32(child + 0x10u);
                }
            }
            sub_005392D8_0x5392d8(rdram, ctx, runtime);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 24u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[scr] n=" << std::dec << n
                                       << " st=0x" << std::hex << st
                                       << " div=" << std::dec << divisor
                                       << " ch=0x" << std::hex << child
                                       << " chF10=" << std::dec << childF10
                                       << " f90=" << b90 << "->" << (ok ? FAST_READ32(st + 0x90u) : 0u)
                                       << " f94=" << b94 << "->" << (ok ? FAST_READ32(st + 0x94u) : 0u)
                                       << " ret=0x" << std::hex << getRegU32(ctx, 2)
                                       << std::dec << std::endl);
            }
        }

        // [ad] 闸门读数（C-051）：0x59AD68 入口把 obj+0xD30+0x28C/0x290 拷到 out 指针；
        // 在入口直接打这两个源值，确认 func_59BC48 看到的是 1 还是 0xAC44。
        void movieGateReadProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = getRegU32(ctx, 4);
            const uint32_t base = obj + 0xD30u;
            const bool ok = (base >= 0x100000u && base + 0x290u < 0x2000000u);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 30u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[ad] n=" << std::dec << n
                                      << " obj=0x" << std::hex << obj
                                      << " a1=0x" << getRegU32(ctx, 5)
                                      << " a2=0x" << getRegU32(ctx, 6)
                                      << " fFBC=0x" << (ok ? (uint32_t)READ32(base + 0x28Cu) : 0u)
                                      << " fFC0=0x" << (ok ? (uint32_t)READ32(base + 0x290u) : 0u)
                                      << std::dec << std::endl);
            }
            sub_0059AD68_0x59ad68(rdram, ctx, runtime);
        }

        // [bc] 闸门返回（C-052）：0x59BC48(a0=obj,a1,a2,a3=&out) 的 v0 与 out 决定
        // func_59BAC0 是否返回 1；入口可靠（调用方经 dispatch，不是尾调）。
        void movieGateResultProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t out = getRegU32(ctx, 7);
            const bool ok = (out >= 0x100000u && out < 0x2000000u);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            sub_0059BC48_0x59bc48(rdram, ctx, runtime);
            if (n < 30u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[bc] n=" << std::dec << n
                                      << " a1=0x" << std::hex << getRegU32(ctx, 5)
                                      << " a2=0x" << getRegU32(ctx, 6)
                                      << " out=0x" << out
                                      << " ret=0x" << getRegU32(ctx, 2)
                                      << " outv=0x" << (ok ? (uint32_t)READ32(out) : 0u)
                                      << std::dec << std::endl);
            }
        }

        // [bd] 时间分支落点（C-053）：0x59BCD0 → func_59BD98(a0,a1,a2,a3=&out) 的返回值。
        void movieGatePushProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t out = getRegU32(ctx, 7);
            const bool ok = (out >= 0x100000u && out < 0x2000000u);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            sub_0059BD98_0x59bd98(rdram, ctx, runtime);
            if (n < 30u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[bd] n=" << std::dec << n
                                      << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                      << " a1=0x" << getRegU32(ctx, 5)
                                      << " a2=0x" << getRegU32(ctx, 6)
                                      << " out=0x" << out
                                      << " ret=0x" << getRegU32(ctx, 2)
                                      << " outv=0x" << (ok ? (uint32_t)READ32(out) : 0u)
                                      << std::dec << std::endl);
            }
        }

        // [be] 0 的真正来源（C-054）：0x59BD50 → func_59BE10(a0=s2,a1=&out) 的返回值
        // 被 func_59BC48 原样返回（v0），故 n≥3 的 0 来自这里。
        void movieGateFinalProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t out = getRegU32(ctx, 5);
            const bool ok = (out >= 0x100000u && out < 0x2000000u);
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            sub_0059BE10_0x59be10(rdram, ctx, runtime);
            if (n < 30u || (n % 120u) == 0u)
            {
                const uint32_t ac4addr = getRegU32(ctx, 4) + 0xAC4u;
                const uint32_t ac4bits = (ac4addr < 0x2000000u) ? (uint32_t)READ32(ac4addr) : 0u;
                float ac4 = 0.0f;
                std::memcpy(&ac4, &ac4bits, sizeof(ac4));
                RUNTIME_LOG("[be] n=" << std::dec << n
                                      << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                      << " out=0x" << out
                                      << " ret=0x" << getRegU32(ctx, 2)
                                      << " outv=0x" << (ok ? (uint32_t)READ32(out) : 0u)
                                      << " f12=" << std::dec << ctx->f[12]
                                      << " f13=" << ctx->f[13]
                                      << " f0=" << ctx->f[0]
                                      << " ac4=" << ac4
                                      << std::endl);
            }
        }

        // [tick] 流时间累加器入口（C-064）：0x59B8F0 若被调，会把
        // func_58CD00 的 tick 累加进 [obj+0xD30+0x2DC]；同时看上层 0x596468 是否运行。
        void movieStreamTickProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = getRegU32(ctx, 4);
            const uint32_t p = obj + 0xD30u + 0x2DCu;
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 40u || (n % 120u) == 0u)
            {
                RUNTIME_LOG("[tick] n=" << std::dec << n
                                        << " obj=0x" << std::hex << obj
                                        << " t=0x" << (p < 0x2000000u ? (uint32_t)READ32(p) : 0u)
                                        << std::dec << std::endl);
            }
            sub_0059B8F0_0x59b8f0(rdram, ctx, runtime);
        }

        void movieStreamTickCallerProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 20u || (n % 240u) == 0u)
            {
                RUNTIME_LOG("[tick2] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << std::dec << std::endl);
            }
            sub_00596468_0x596468(rdram, ctx, runtime);
        }

        // [tick3] 时间累加链的两个祖先（C-065）：0x596F48（无静态调用者，疑动态分发）
        // 与 0x580D30。谁运行，就从谁往下查为何没能走到 0x596468。
        void movieStreamAncestorProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 20u || (n % 240u) == 0u)
            {
                RUNTIME_LOG("[tick3] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << std::dec << std::endl);
            }
            sub_00596F48_0x596f48(rdram, ctx, runtime);
        }

        void movieStreamAncestor2ProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 20u || (n % 240u) == 0u)
            {
                RUNTIME_LOG("[tick4] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << std::dec << std::endl);
            }
            sub_00580D30_0x580d30(rdram, ctx, runtime);
        }

        // [tick5] 0x596F48 的下一层（C-066）：确认 0x596FB0 是否运行、是否走到 0x596468。
        void movieStreamMidProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 10u)
            {
                RUNTIME_LOG("[tick5] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << std::dec << std::endl);
            }
            sub_00596FB0_0x596fb0(rdram, ctx, runtime);
        }

        // [tick6] 另一个 +0x2DC 写入者（C-066）：无静态调用者，疑动态分发。
        void movieStreamAltProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 10u)
            {
                RUNTIME_LOG("[tick6] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << std::dec << std::endl);
            }
            sub_0059AF60_0x59af60(rdram, ctx, runtime);
        }

        // [flag] +0xB28 置位者（C-067）：PCSX2 存档中该字段=1，我们=-1。
        // 候选写入者 0x2FD1E0（写 s0）、0x2F6D00/0x2FD3A0（写 0）。
        void movieTimeModeFlagProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 12u)
            {
                RUNTIME_LOG("[flag] n=" << std::dec << n
                                        << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                        << " a0=0x" << getRegU32(ctx, 4)
                                        << " s0=0x" << getRegU32(ctx, 16)
                                        << std::dec << std::endl);
            }
            sub_002FD1E0_0x2fd1e0(rdram, ctx, runtime);
        }

        // [flag2] +0xB28 置位链的上层（C-068）：0x2E41B0 / 0x2E4250 若运行，
        // 再判断它们是否以不同参数调 0x2FD1E0。
        void movieFlagChainProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 10u)
            {
                RUNTIME_LOG("[flag2] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << " a1=0x" << getRegU32(ctx, 5)
                                         << std::dec << std::endl);
            }
            sub_002E41B0_0x2e41b0(rdram, ctx, runtime);
        }

        void movieFlagChain2ProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 10u)
            {
                RUNTIME_LOG("[flag3] n=" << std::dec << n
                                         << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                         << " a0=0x" << getRegU32(ctx, 4)
                                         << " a1=0x" << getRegU32(ctx, 5)
                                         << std::dec << std::endl);
            }
            sub_002E4250_0x2e4250(rdram, ctx, runtime);
        }

        // [guard] C-118：0x590408 到 0x590634 的守卫实际结果。
        //   0x596318 = 0x590460 的条件；0x58A1F0 = 0x5904D0 的条件（a2 是输出指针，取 [a2]）；
        //   0x590B10 = 0x590560 的“无包”分支（它开始被调 = 守卫翻转）。
        void movieGuardProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t ra = getRegU32(ctx, 31);
            // C-136/C-139 [EXPERIMENT] PS2X_MOVIE_QALIGN=1：
            //  ① 就绪判定入口把输入队列计数托底到 3（C-136）；
            //  ② 包状态槽 obj+0xAD0（槽 0x31）置 1，让 0x58AC38 返回“有包”，
            //     由宿主解码帧驱动播放器继续步进（C-139，宿主驱动播放的最小切入点）。
            static const bool s_qalign = []()
            {
                const char *v = std::getenv("PS2X_MOVIE_QALIGN");
                return v != nullptr && v[0] == '1' && v[1] == '\0';
            }();
            if (s_qalign && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                // C-141：置 0xAD0=1 会让 0x590408 走 0x590548→0x590550→出口（跳过步进块），
                // 与 C-139 的预期相反，已撤回；包槽不再由宿主写。
                if (pc == 0x596318u)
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
            }
            switch (pc)
            {
            case 0x596318u: sub_00596318_0x596318(rdram, ctx, runtime); break;
            case 0x58A1F0u: sub_0058A1F0_0x58a1f0(rdram, ctx, runtime); break;
            case 0x590B10u: sub_00590B10_0x590b10(rdram, ctx, runtime); break;
            case 0x590728u: sub_00590728_0x590728(rdram, ctx, runtime); break; // 0x590500 s1==0x80 早退分支
            // C-137：包槽 0x31(0xAD0) 的唯一写者；看它是否被执行、写没写。
            case 0x58AB70u: sub_0058AB70_0x58ab70(rdram, ctx, runtime); break;
            // C-138：写者的两个上层调用者。
            case 0x585430u: sub_00585430_0x585430(rdram, ctx, runtime); break;
            case 0x5863B8u: sub_005863B8_0x5863b8(rdram, ctx, runtime); break;
            default: return;
            }
            static std::atomic<uint32_t> s_n[7];
            const int idx = (pc == 0x596318u) ? 0
                          : (pc == 0x58A1F0u) ? 1
                          : (pc == 0x590B10u) ? 2
                          : (pc == 0x590728u) ? 3
                          : (pc == 0x58AB70u) ? 4
                          : (pc == 0x585430u) ? 5 : 6;
            const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
            if ((n % 30u) != 0u)
            {
                return;
            }
            const uint32_t out = (pc == 0x58A1F0u && a2 >= 0x100000u && a2 < 0x2000000u) ? FAST_READ32(a2) : 0u;
            // C-132：就绪判定 0x596318 当场读的队列计数（判 qc 是否真的 ≥3）。
            // C-137：包槽 0x31/0x39（obj+0xAD0/+0xAF0）实时值。
            uint32_t sA0 = 0xFFFFFFFFu, sAF = 0xFFFFFFFFu;
            if (pc == 0x58A1F0u && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                sA0 = FAST_READ32(a0 + 0xAD0u);
                sAF = FAST_READ32(a0 + 0xAF0u);
            }
            uint32_t qc = 0xFFFFFFFFu, eof = 0xFFFFFFFFu;
            if (pc == 0x596318u && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                const uint32_t inner = FAST_READ32(a0 + 0x1FC0u);
                if (inner >= 0x100000u && inner < 0x2000000u)
                {
                    qc = FAST_READ32(inner + 0x1128u + 0xCu);
                    eof = FAST_READ32(inner + 0x1128u + 0x20u);
                }
            }
            RUNTIME_LOG("[guard] pc=0x" << std::hex << pc
                                        << " n=" << std::dec << n
                                        << " a0=0x" << std::hex << a0
                                        << " ra=0x" << ra
                                        << " out=0x" << out
                                        << " ret=0x" << getRegU32(ctx, 2)
                                        << " qc=0x" << qc
                                        << " eof=0x" << eof
                                        << " sA0=0x" << sA0
                                        << " sAF=0x" << sAF
                                        << std::dec << std::endl);
        }

        // [rpump] C-121：影片读泵各阶段返回（每 20 次打印），判停发 CD 读的分叉：
        //   0x58D090 泵入口（返回 0/1）、0x58D248 领流槽、0x58D2B0、0x58DF78、0x58E178 上层闸门、
        //   0x589CF0 事件等待、0x58CA40。
        void movieReadPumpProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t ra = getRegU32(ctx, 31);
            switch (pc)
            {
            case 0x58D090u: sub_0058D090_0x58d090(rdram, ctx, runtime); break;
            case 0x58D248u: sub_0058D248_0x58d248(rdram, ctx, runtime); break;
            case 0x58D2B0u: sub_0058D2B0_0x58d2b0(rdram, ctx, runtime); break;
            case 0x58DF78u: sub_0058DF78_0x58df78(rdram, ctx, runtime); break;
            case 0x58E178u: sub_0058E178_0x58e178(rdram, ctx, runtime); break;
            case 0x589CF0u: sub_00589CF0_0x589cf0(rdram, ctx, runtime); break;
            case 0x58CA40u: sub_0058CA40_0x58ca40(rdram, ctx, runtime); break;
            // C-122 追加：真正调 sceCdRead 的两个 guest 线程函数（入口），判线程是否还在跑。
            case 0x558D38u: sub_00558D38_0x558d38(rdram, ctx, runtime); break;
            case 0x55B918u: sub_0055B918_0x55b918(rdram, ctx, runtime); break;
            // C-123 追加：读线程状态机里的“等待完成”与“取状态”两个调用（state=3 的来源）。
            case 0x558BE8u: sub_00558BE8_0x558be8(rdram, ctx, runtime); break;
            case 0x559588u: sub_00559588_0x559588(rdram, ctx, runtime); break;
            // C-129 追加：0x558658 是读请求的发起点（107 次后停）。
            case 0x558658u: sub_00558658_0x558658(rdram, ctx, runtime); break;
            // C-130：发起者的两个上层函数（demux/影片侧）。
            case 0x55ADD0u: sub_0055ADD0_0x55add0(rdram, ctx, runtime); break;
            case 0x55C9A8u: sub_0055C9A8_0x55c9a8(rdram, ctx, runtime); break;
            // C-130 追加：guest 输入队列的加减点（解析 +[p+0x04]、出图 -1）。
            case 0x5960E8u: sub_005960E8_0x5960e8(rdram, ctx, runtime); break;
            case 0x596300u: sub_00596300_0x596300(rdram, ctx, runtime); break;
            default: return;
            }
            static std::atomic<uint32_t> s_n[16];
            const int idx = (pc == 0x58D090u) ? 0
                          : (pc == 0x58D248u) ? 1
                          : (pc == 0x58D2B0u) ? 2
                          : (pc == 0x58DF78u) ? 3
                          : (pc == 0x58E178u) ? 4
                          : (pc == 0x589CF0u) ? 5
                          : (pc == 0x58CA40u) ? 6
                          : (pc == 0x558D38u) ? 7
                          : (pc == 0x55B918u) ? 8
                          : (pc == 0x558BE8u) ? 9
                          : (pc == 0x558658u) ? 10
                          : (pc == 0x55ADD0u) ? 11
                          : (pc == 0x55C9A8u) ? 12
                          : (pc == 0x5960E8u) ? 13
                          : (pc == 0x596300u) ? 14 : 15;
            const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
            const uint32_t step = (pc == 0x559588u) ? 10u : 20u; // C-126：0x559588 按 a0 看各脚本 id 的返回
            if ((n % step) != 0u)
            {
                return;
            }
            const uint32_t fA24 = (a0 >= 0x100000u && a0 < 0x2000000u) ? FAST_READ32(a0 + 0xA24u) : 0u;
            // C-124：读线程状态机的四个全局（0x558C10 的 [0x7A23BC] 为 0 时直接返回 0）。
            const uint32_t gB8 = FAST_READ32(0x7A23B8u);
            const uint32_t gBC = FAST_READ32(0x7A23BCu);
            const uint32_t gE8 = FAST_READ32(0x7A23E8u);
            const uint32_t gEC = FAST_READ32(0x7A23ECu);
            // C-127：读线程状态机 s1=0x7a2370 的状态字节与驱动字段。
            const bool objOk = (a0 >= 0x100000u && a0 < 0x2000000u);
            const uint32_t s2b = objOk ? FAST_READ8(a0 + 2u) : 0u;
            const uint32_t w4 = objOk ? FAST_READ32(a0 + 4u) : 0u;
            const uint32_t w34 = objOk ? FAST_READ32(a0 + 0x34u) : 0u;
            const uint32_t b15 = objOk ? FAST_READ8(a0 + 0x15u) : 0u;
            // C-128：0x559100 只有在 [s1+1]==2 时才调 0x558F20（真正的读步骤）。
            const uint32_t b1 = objOk ? FAST_READ8(a0 + 1u) : 0u;
            const uint32_t gB0 = FAST_READ32(0x7A23B0u);
            const uint32_t gB4 = FAST_READ32(0x7A23B4u);
            const uint32_t gAC = FAST_READ32(0x7A23ACu);
            RUNTIME_LOG("[rpump] pc=0x" << std::hex << pc
                                        << " n=" << std::dec << n
                                        << " a0=0x" << std::hex << a0
                                        << " a1=0x" << a1
                                        << " fA24=0x" << fA24
                                        << " gB8=0x" << gB8
                                        << " gBC=0x" << gBC
                                        << " gE8=0x" << gE8
                                        << " gEC=0x" << gEC
                                        << " st=0x" << s2b
                                        << " w4=0x" << w4
                                        << " w34=0x" << w34
                                        << " b15=0x" << b15
                                        << " b1=0x" << b1
                                        << " gB0=0x" << gB0
                                        << " gB4=0x" << gB4
                                        << " gAC=0x" << gAC
                                        << " ra=0x" << ra
                                        << " ret=0x" << getRegU32(ctx, 2)
                                        << std::dec << std::endl);
        }

        // [disp] 显示步闸门探针：0x593558 每帧是否被调用、它找对象/a3、以及
        // 0x57C040→0x57C098（按 a3 扫描全局对象表）和 0x579998（state==2 时返回 0）的入参/返回。
        void movieDisplayGateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t a3 = getRegU32(ctx, 7);
            const uint32_t sp = getRegU32(ctx, 29);
            // C-118：0x590408 入块前的守卫字段快照（在 switch 之前读，保证是入口值）。
            // s3=[obj+0x1FB8+8]；v78/v170 是 0x5904A8/0x5904B0 两条守卫比较的字段。
            const uint32_t ra590408 = (pc == 0x590408u) ? getRegU32(ctx, 31) : 0u;
            // C-141：步进块的进入条件靠 s1（bit1 置、bit2/3/6 清）与 s7，入口快照。
            const uint32_t s1e = (pc == 0x590408u) ? getRegU32(ctx, 17) : 0u;
            const uint32_t s6e = (pc == 0x590408u) ? getRegU32(ctx, 22) : 0u;
            const uint32_t s7e = (pc == 0x590408u) ? getRegU32(ctx, 23) : 0u;
            uint32_t s3 = 0u, s3v78 = 0u, s3v170 = 0u;
            if (pc == 0x590408u && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                s3 = FAST_READ32(a0 + 0x1FB8u + 8u);
                if (s3 >= 0x100000u && s3 < 0x2000000u)
                {
                    s3v78 = FAST_READ32(s3 + 0x78u);
                    s3v170 = FAST_READ32(s3 + 0x170u);
                }
            }
            switch (pc)
            {
            case 0x593558u: sub_00593558_0x593558(rdram, ctx, runtime); break;
            case 0x57C040u: sub_0057C040_0x57c040(rdram, ctx, runtime); break;
            case 0x57C098u: sub_0057C098_0x57c098(rdram, ctx, runtime); break;
            case 0x579998u: sub_00579998_0x579998(rdram, ctx, runtime); break;
            case 0x58FC58u: sub_0058FC58_0x58fc58(rdram, ctx, runtime); break;
            case 0x590408u: sub_00590408_0x590408(rdram, ctx, runtime); break;
            // C-141：步进块唯一可达入口是协程 resume 点 0x59063c，单独计数。
            case 0x59063Cu: sub_00590408_0x590408(rdram, ctx, runtime); break;
            default: return;
            }
            if (pc == 0x59063Cu)
            {
                static std::atomic<uint32_t> s_resumeN{0u};
                const uint32_t rn = s_resumeN.fetch_add(1u, std::memory_order_relaxed);
                if (rn < 40u || (rn % 20u) == 0u)
                {
                    RUNTIME_LOG("[resume59063c] n=" << std::dec << rn
                                                    << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                                    << " sp=0x" << getRegU32(ctx, 29)
                                                    << " ret=0x" << getRegU32(ctx, 2)
                                                    << std::dec << std::endl);
                }
            }
            if (pc == 0x590408u)
            {
                static std::atomic<uint32_t> s_n590408{0u};
                const uint32_t qn = s_n590408.fetch_add(1u, std::memory_order_relaxed);
                if ((qn % 30u) == 0u)
                {
                    RUNTIME_LOG("[m590408] n=" << std::dec << qn
                                               << " ra=0x" << std::hex << ra590408
                                               << " a1=0x" << a1
                                               << " a2=0x" << a2
                                               << " a3=0x" << a3
                                               << " s3=0x" << s3
                                               << " v78=0x" << s3v78
                                               << " v170=0x" << s3v170
                                               << " ret=0x" << getRegU32(ctx, 2)
                                               << std::dec << std::endl);
                }
            }
            if ((pc == 0x58FC58u || pc == 0x590408u) && sp >= 0x100000u && sp < 0x2000000u)
            {
                static std::atomic<uint32_t> s_loopN{0u};
                const uint32_t k = s_loopN.fetch_add(1u, std::memory_order_relaxed);
                if (k < 30u || (k % 300u) == 0u)
                {
                    RUNTIME_LOG("[dloop] pc=0x" << std::hex << pc
                                                << " ret=0x" << getRegU32(ctx, 2)
                                                << " w0=0x" << FAST_READ32(sp + 0u)
                                                << " w4=0x" << FAST_READ32(sp + 4u)
                                                << " w8=0x" << FAST_READ32(sp + 8u)
                                                << " wC=0x" << FAST_READ32(sp + 12u)
                                                << std::dec << std::endl);
                }
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            // [实验] 0x579998 返回 0（对象 state==2）时把 state 改成 1，验证“2→1 的
            // 状态迁移缺失”是不是显示不再推进的唯一原因。PS2X_MOVIE_DISP_FORCE=0 可关。
            if (pc == 0x579998u && getRegU32(ctx, 2) == 0u && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                static const bool s_force = []
                {
                    const char *v = std::getenv("PS2X_MOVIE_DISP_FORCE");
                    return v != nullptr && v[0] != '\0' && v[0] != '0';
                }();
                if (s_force && FAST_READ32(a0 + 0x188u) == 2u)
                {
                    FAST_WRITE32(a0 + 0x188u, 1u);
                    if (n < 20u || (n % 120u) == 0u)
                    {
                        RUNTIME_LOG("[disp-force] obj=0x" << std::hex << a0
                                                          << " 2->1 n=" << std::dec << n << std::endl);
                    }
                }
            }
            if (n < 60u || (n % 240u) == 0u)
            {
                RUNTIME_LOG("[disp] pc=0x" << std::hex << pc
                                           << " a0=0x" << a0
                                           << " a1=0x" << a1
                                           << " a2=0x" << a2
                                           << " a3=0x" << a3
                                           << " ret=0x" << getRegU32(ctx, 2)
                                           << std::dec << std::endl);
            }
        }

        // [present] 画面呈现/槽位领取链：0x593D40 是呈现实体的 vtable 方法（只出现在
        // 0x7cbf50 的地址表里，无直接 jal），0x594738 负责从槽数组领取
        // “状态 2/4 且 +0x58==-1”的槽。卡死时两槽 status=2、+0x58=-1，条件已满足；
        // 记录入口 n、ra（谁在每帧调它）、领取结果 rs 与槽状态，用来区分
        // “呈现入口没人调”还是“领取失败”。
        void moviePresentProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t ra = getRegU32(ctx, 31);
            const bool outOk = (pc == 0x593E00u) && a2 >= 0x100000u && a2 < 0x2000000u;
            const uint32_t outBefore = outOk ? FAST_READ32(a2) : 0u;
            switch (pc)
            {
            case 0x593D40u: sub_00593CC8_0x593cc8(rdram, ctx, runtime); break;
            case 0x594738u: sub_00594738_0x594738(rdram, ctx, runtime); break;
            case 0x593E00u:
            case 0x594008u: sub_00593E00_0x593e00(rdram, ctx, runtime); break;
            case 0x598048u: sub_00598048_0x598048(rdram, ctx, runtime); break;
            default: return;
            }
            const uint32_t outAfter = outOk ? FAST_READ32(a2) : 0u;
            static std::atomic<uint32_t> s_n[5];
            const int idx = (pc == 0x593D40u) ? 0 : (pc == 0x594738u) ? 1 : (pc == 0x593E00u) ? 2 : (pc == 0x594008u) ? 3 : 4;
            const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
            if (n >= 20u && (n % 240u) != 0u)
            {
                return;
            }
            const uint32_t ret = getRegU32(ctx, 2);
            uint32_t cnt = 0u, s0 = 0u, s1 = 0u, q0 = 0u, q1 = 0u, t38a = 0u, t38b = 0u;
            const uint32_t inner = FAST_READ32(0x19CAD60u + 0x1FC0u);
            if (inner >= 0x100000u && inner < 0x2000000u)
            {
                cnt = FAST_READ32(inner + 0x178u);
                s0 = FAST_READ32(inner + 0x180u);
                s1 = FAST_READ32(inner + 0x180u + 0xF0u);
                q0 = FAST_READ32(inner + 0x180u + 0x58u);
                q1 = FAST_READ32(inner + 0x180u + 0xF0u + 0x58u);
                t38a = FAST_READ32(inner + 0x180u + 0x38u);
                t38b = FAST_READ32(inner + 0x180u + 0xF0u + 0x38u);
            }
            RUNTIME_LOG("[present] pc=0x" << std::hex << pc
                                          << " n=" << std::dec << n
                                          << " a0=0x" << std::hex << a0
                                          << " a1=0x" << a1
                                          << " a2=0x" << a2
                                          << " ra=0x" << ra
                                          << " ret=0x" << ret
                                          << " outb=0x" << outBefore
                                          << " outa=0x" << outAfter
                                          << " cnt=" << std::dec << cnt
                                          << " s=" << s0 << "/" << s1
                                          << " q=0x" << std::hex << q0 << "/0x" << q1
                                          << " t38=0x" << t38a << "/0x" << t38b
                                          << " m48=0x" << FAST_READ32(0x19CAD60u + 0x48u)
                                          << " m4c=0x" << FAST_READ32(0x19CAD60u + 0x4Cu)
                                          << " m58=0x" << FAST_READ32(0x19CAD60u + 0x58u)
                                          << std::dec << std::endl);
        }

        // 0x595778 = 0x595F90 里判断“这一帧是否要解码”的唯一开关：
        // 返回 [[a0+0x1FC0]+0x1128] != 0，为 0 时整帧走 tail 返回、不调 GetPicture。
        // 这里打印它真实收到的 a0 和计算出的返回值，避免用错指针。
        void movieDecodeFlagProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x595778u);
            const uint32_t a0 = getRegU32(ctx, 4);
            sub_00595778_0x595778(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            const uint32_t ret = getRegU32(ctx, 2);
            static uint32_t s_n = 0u;
            const uint32_t n = s_n++;
            uint32_t inner = 0u;
            uint32_t f1128 = 0u;
            if (a0 >= 0x100000u && a0 < 0x2000000u)
            {
                inner = FAST_READ32(a0 + 0x1FC0u);
                if (inner >= 0x100000u && inner < 0x2000000u)
                {
                    f1128 = FAST_READ32(inner + 0x1128u);
                }
            }
            static uint32_t s_last = 0xFFFFFFFFu;
            if (ret != s_last || (n % 60u) == 0u)
            {
                s_last = ret;
                RUNTIME_LOG("[mflag] n=" << std::dec << n
                                          << " a0=0x" << std::hex << a0
                                          << " inner=0x" << inner
                                          << " f1128=0x" << f1128
                                          << " ret=" << std::dec << ret << std::endl);
            }
        }

        // 0x595F90 = 单帧解码入口。确认它是否真的被调用，以及走的是 GetPicture(模式 2) 还是 RAW8。
        void movieFrameStepEntryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x595F90u);
            const uint32_t obj = getRegU32(ctx, 7);
            sub_00595F90_0x595f90(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            const uint32_t ret = getRegU32(ctx, 2);
            const uint32_t mode = (obj >= 0x100000u && obj < 0x2000000u)
                                      ? FAST_READ32(obj + 0x38u)
                                      : 0u;
            static uint32_t s_n = 0u;
            const uint32_t n = s_n++;
            static uint32_t s_lastKey = 0xFFFFFFFFu;
            const uint32_t key = (mode << 16) ^ (ret & 0xFFFFu);
            if (n < 12u || key != s_lastKey || (n % 60u) == 0u)
            {
                s_lastKey = key;
                RUNTIME_LOG("[mfstep] n=" << std::dec << n
                                          << " obj=0x" << std::hex << obj
                                          << " mode=0x" << mode
                                          << " ret=0x" << ret << std::dec << std::endl);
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

        // 0x5395B0 是音频流每帧的“解码/输出”步进（入参 a0 = 组+4 的流对象）。
        // 它在本函数末尾按 [流对象+0xFC] 回调把 PCM 缓冲（[流对象+0x100]）交出去。
        // 这里只观察：流对象是否被初始化、回调是否已注册、状态/字节数是否推进。
        void movieStreamOutProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x5395B0u);
            const uint32_t obj = getRegU32(ctx, 4);
            // C-116 追加（只读）：0x5395B0 在 [obj+0x98]!=0 时跳过泵 0x539460。
            // ra 是调用点（该入口无静态 caller，应为 vtable 分发），用来区分“没人调 0x5395B0”与“f98 挡掉”。
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;

            static const bool s_pcmDrain = []
            {
                const char *v = std::getenv("PS2X_MOVIE_PCM_DRAIN");
                return v != nullptr && v[0] == '1' && v[1] == '\0';
            }();

            sub_005395B0_0x5395b0(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }

            // C-116：观察每帧输出步进本身是否还在被调用（第 25 帧后全链停）。
            {
                const uint32_t ret = getRegU32(ctx, 2);
                const uint32_t f98 = (obj >= 0x100000u && obj < 0x2000000u) ? FAST_READ16(obj + 0x98u) : 0u;
                static uint32_t s_n = 0u;
                static uint32_t s_lastKey = 0xFFFFFFFFu;
                const uint32_t n = s_n++;
                const uint32_t key = (f98 << 16) ^ (ret & 0xFFFFu);
                if ((n % 32u) == 0u || key != s_lastKey)
                {
                    s_lastKey = key;
                    RUNTIME_LOG("[out] n=" << std::dec << n
                                           << " obj=0x" << std::hex << obj
                                           << " ra=0x" << ra
                                           << " f98=0x" << f98
                                           << " ret=0x" << ret
                                           << std::dec << std::endl);
                }
            }

            // 通用采样/快照：复用本 hook（PS2X_STREAM_PROBE 已安装），不新增 hook。
            movieTraceTick(rdram, runtime);

            // 实验：宿主扮演 IOP 消费端——每帧若流对象停在状态 0（没人叫它继续），
            // 就调一次 0x538F48 把阶段置回 1，观察 guest 能否持续解块。
            // 只做“取走 + 重新上电”的验证，不出声。PS2X_MOVIE_PCM_DRAIN=1 开启。
            if (s_pcmDrain && obj >= 0x100000u && obj < 0x2000000u)
            {
                // 只观察产出，不改 +0x88/+0x8C（docs §20.39：真机 +0x88 是累计帧数，
                // “0x4000 回卷”模型已被真机存档否定；回卷会把累计值弄坏）。
                // 本轮要验证的是“状态停在 0 时重上电，能否继续解”。
                const uint32_t produced = FAST_READ32(obj + 0x88u);
                static std::map<uint32_t, uint32_t> s_lastProduced;
                if (produced != s_lastProduced[obj])
                {
                    s_lastProduced[obj] = produced;
                    const uint32_t consumed = FAST_READ32(obj + 0x8Cu);
                    const uint32_t frames = produced > consumed ? (produced - consumed) : 0u;
                    const uint32_t pcmPtr = FAST_READ32(obj + 0x5Cu);
                    const uint8_t *pcm = getMemPtr(rdram, pcmPtr);
                    uint32_t s0 = 0u;
                    uint32_t s1 = 0u;
                    if (pcm != nullptr && frames >= 2u)
                    {
                        s0 = static_cast<uint32_t>(pcm[0] | (pcm[1] << 8));
                        s1 = static_cast<uint32_t>(pcm[2] | (pcm[3] << 8));
                    }
                    g_drainEvents.fetch_add(1u);
                    g_drainLastFrames.store(frames);
                    if (s0 == 0u && s1 == 0u)
                    {
                        g_drainZeroBatches.fetch_add(1u);
                    }
                    static std::atomic<uint32_t> s_take{0u};
                    const uint32_t tn = s_take.fetch_add(1u);
                    if (tn < 8u || (tn % 128u) == 0u)
                    {
                        RUNTIME_LOG("[drain-take] n=" << std::dec << tn
                                                      << " frames=" << frames
                                                      << " ptr=0x" << std::hex << pcmPtr
                                                      << " s0=0x" << s0
                                                      << " s1=0x" << s1
                                                      << std::dec << std::endl);
                    }
                }
                // 槽位输入环：0x53B010 用 +0x18/+0x1C/+0x20/+0x28/+0x30..+0x38 算“可解字节数”写进 +0x10。
                // 值恒 0 说明槽自己的输入游标没动，这里把它打出来确认。
                const uint32_t subp = FAST_READ32(obj + 8u);
                if (subp >= 0x100000u && subp < 0x2000000u && FAST_READ32(subp + 0x10u) == 0u)
                {
                    static std::atomic<uint32_t> s_refill{0u};
                    const uint32_t fn = s_refill.fetch_add(1u);
                    if (fn < 8u || (fn % 256u) == 0u)
                    {
                        RUNTIME_LOG("[slot] n=" << std::dec << fn
                                                << " slot=0x" << std::hex << subp
                                                << " f00=0x" << FAST_READ32(subp + 0x00u)
                                                << " f04=0x" << FAST_READ32(subp + 0x04u)
                                                << " f08=0x" << FAST_READ32(subp + 0x08u)
                                                << " f18=0x" << FAST_READ32(subp + 0x18u)
                                                << " f1c=0x" << FAST_READ32(subp + 0x1Cu)
                                                << " f20=0x" << FAST_READ32(subp + 0x20u)
                                                << " f28=0x" << FAST_READ32(subp + 0x28u)
                                                << " f30=0x" << FAST_READ32(subp + 0x30u)
                                                << " f34=0x" << FAST_READ32(subp + 0x34u)
                                                << " f38=0x" << FAST_READ32(subp + 0x38u)
                                                << std::dec << std::endl);
                    }
                }
                // 秒级心跳：状态机与排水的关键量放在同一行，用来定位卡顿起点。
                {
                    static const auto s_hb0 = std::chrono::steady_clock::now();
                    static auto s_hbLast = s_hb0;
                    const auto hbNow = std::chrono::steady_clock::now();
                    if (hbNow - s_hbLast >= std::chrono::seconds(1))
                    {
                        s_hbLast = hbNow;
                        const auto hbMs = std::chrono::duration_cast<std::chrono::milliseconds>(hbNow - s_hb0).count();
                        RUNTIME_LOG("[hb] t=" << std::dec << hbMs << "ms"
                                              << " f4=" << FAST_READ32(obj + 4u)
                                              << " drains=" << g_drainEvents.load()
                                              << " lastFrames=" << g_drainLastFrames.load()
                                              << " zeroBatch=" << g_drainZeroBatches.load()
                                              << std::hex
                                              << " f88=0x" << FAST_READ32(obj + 0x88u)
                                              << " f8c=0x" << FAST_READ32(obj + 0x8Cu)
                                              << std::dec << std::endl);
                    }
                }
                // 再上电：状态停在 0 时没人叫它继续。
                // 只在“确实有输入窗口”且状态空闲时补一次，并且限速：每 tick 无脑重上电
                // 会把输入账本打乱（实测 p6C 从 0x5C0 被清成 0）。
                static auto s_lastRearm = std::chrono::steady_clock::time_point{};
                const auto rearmNow = std::chrono::steady_clock::now();
                if (FAST_READ32(obj + 4u) == 0u &&
                    FAST_READ32(obj + 0x6Cu) != 0u &&
                    rearmNow - s_lastRearm >= std::chrono::milliseconds(100))
                {
                    s_lastRearm = rearmNow;
                    R5900Context tmp = *ctx;
                    tmp.pc = 0x538F48u;
                    tmp.r[4] = _mm_set_epi64x(0, static_cast<int64_t>(obj));
                    sub_00538F48_0x538f48(rdram, &tmp, runtime);
                    static std::atomic<uint32_t> s_rearm{0u};
                    const uint32_t rn = s_rearm.fetch_add(1u);
                    if (rn < 8u || (rn % 256u) == 0u)
                    {
                        RUNTIME_LOG("[drain] rearm=" << std::dec << rn
                                                     << " f4=0x" << std::hex << FAST_READ32(obj + 4u)
                                                     << " f88=0x" << FAST_READ32(obj + 0x88u)
                                                     << std::dec << std::endl);
                    }
                }
            }

            {
                static std::atomic<uint32_t> s_calls{0u};
                const uint32_t n = s_calls.fetch_add(1u);
                const bool valid = (obj >= 0x100000u && obj < 0x2000000u);
                if (n < 8u || (n % 256u) == 0u)
                {
                RUNTIME_LOG("[outstep] n=" << std::dec << n
                                           << " obj=0x" << std::hex << obj
                                           << " f4=0x" << (valid ? FAST_READ32(obj + 4u) : 0u)
                                           << " f0=0x" << (valid ? FAST_READ32(obj + 0u) : 0u)
                                           << " f8=0x" << (valid ? FAST_READ32(obj + 8u) : 0u)
                                           << " f80=0x" << (valid ? FAST_READ32(obj + 0x80u) : 0u)
                                           << " f84=0x" << (valid ? FAST_READ32(obj + 0x84u) : 0u)
                                           << " f88=0x" << (valid ? FAST_READ32(obj + 0x88u) : 0u)
                                           << " f8c=0x" << (valid ? FAST_READ32(obj + 0x8Cu) : 0u)
                                           << " fmt=0x" << (valid ? FAST_READ32(obj + 0xCu) : 0u)
                                           << " rate=" << std::dec << (valid ? FAST_READ32(obj + 0x14u) : 0u)
                                           << " st=0x" << std::hex << (valid ? FAST_READ16(obj + 0x98u) : 0u)
                                           << " cb=0x" << (valid ? FAST_READ32(obj + 0xFCu) : 0u)
                                           << " buf=0x" << (valid ? FAST_READ32(obj + 0x100u) : 0u)
                                           << " fE=" << std::dec << (valid ? FAST_READ16(obj + 0xEu) : 0u)
                                           << " f90=0x" << std::hex << (valid ? FAST_READ32(obj + 0x90u) : 0u)
                                           << " f94=0x" << (valid ? FAST_READ32(obj + 0x94u) : 0u)
                                           << " fF4=0x" << (valid ? FAST_READ32(obj + 0xF4u) : 0u)
                                           << std::dec << std::endl);
                // 缓冲填满后一次性把流对象字段打全，用来找 PCM 缓冲的地址/归属。
                if (valid && n == 256u && FAST_READ32(obj + 0x88u) >= 0x4000u)
                {
                    const uint32_t sub = FAST_READ32(obj + 8u);
                    for (uint32_t off = 0x18u; off <= 0x110u; off += 0x10u)
                    {
                        RUNTIME_LOG("[objdump] +0x" << std::hex << off
                                                    << ": " << FAST_READ32(obj + off + 0u)
                                                    << " " << FAST_READ32(obj + off + 4u)
                                                    << " " << FAST_READ32(obj + off + 8u)
                                                    << " " << FAST_READ32(obj + off + 0xCu)
                                                    << std::endl);
                    }
                    if (sub >= 0x100000u && sub < 0x2000000u)
                    {
                        RUNTIME_LOG("[objdump] sub=0x" << sub << ": "
                                                       << FAST_READ32(sub + 0u) << " "
                                                       << FAST_READ32(sub + 4u) << " "
                                                       << FAST_READ32(sub + 8u) << " "
                                                       << FAST_READ32(sub + 0xCu) << std::endl);
                    }
                }
            }
            }
        }

        // 0x538FF8(obj, cb, buf) 是真正把 [obj+0xFC]=cb、[obj+0x100]=buf 写进去的入口
        // （0x538FF0 本体只是 getter）。它由 0x5434C0 在流状态 [obj+4]==3 时调用。
        void movieStreamBindProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // 真实调用点落在 0x538FF0（0x5434C0 的 jal 目标），不是函数体中间的 0x538FF8。
            const uint32_t entryPc = ctx->pc;
            const bool freshEntry = (entryPc == 0x538FF0u || entryPc == 0x538FF8u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t cb = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t buf = freshEntry ? getRegU32(ctx, 6) : 0u;

            sub_00538FF0_0x538ff0(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                const bool valid = obj >= 0x100000u && obj < 0x2000000u;
                RUNTIME_LOG("[bind] n=" << std::dec << n
                                        << " pc=0x" << std::hex << entryPc
                                        << " obj=0x" << obj
                                        << " cb=0x" << cb
                                        << " buf=0x" << buf
                                        << " f4=0x" << (valid ? FAST_READ32(obj + 4u) : 0u)
                                        << " f98=0x" << (valid ? FAST_READ16(obj + 0x98u) : 0u)
                                        << " fFC=0x" << (valid ? FAST_READ32(obj + 0xFCu) : 0u)
                                        << " f100=0x" << (valid ? FAST_READ32(obj + 0x100u) : 0u)
                                        << std::dec << std::endl);
            }
        }

        // 0x538438(obj, ?, bytes)：流对象的“已消费字节”推进回调（[obj+0x88]/[obj+0x8C] += bytes）。
        // 它挂在 [obj+0x80] 上，只有 0x539978 在 [obj+0x98]==2 时才 jalr 进来。
        void movieCursorAdvanceProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x538438u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t bytes = freshEntry ? getRegU32(ctx, 6) : 0u;

            sub_00538438_0x538438(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[cursor] n=" << std::dec << n
                                          << " obj=0x" << std::hex << obj
                                          << " bytes=0x" << bytes
                                          << " f88=0x" << FAST_READ32(obj + 0x88u)
                                          << " f8c=0x" << FAST_READ32(obj + 0x8Cu)
                                          << std::dec << std::endl);
            }
        }

        // 0x5370A8 是“取一帧 → 推进计数”的循环：jalr [obj+0x78] 取帧，非 0 时 jalr [obj+0x80]
        // 把字节数累加。它的两个分支函数各自跑了多少次、返回值是什么，决定产出为何停。
        void movieFrameStageProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x539460u || pc == 0x539978u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u; // C-116：入口 ra（泵的实际调用点）

            // 调用前后的快照：用来判定“输入被消耗”还是“输出写不进去”。
            const bool snapValid = freshEntry && pc == 0x539460u && obj >= 0x100000u && obj < 0x2000000u;
            uint32_t preR = 0u, preF4 = 0u, preF88 = 0u, preWp = 0u, preAcc = 0u, preP6C = 0u;
            if (snapValid)
            {
                const uint32_t sub = FAST_READ32(obj + 8u);
                preR = (sub >= 0x100000u && sub < 0x2000000u) ? FAST_READ32(sub + 0x10u) : 0u;
                preF4 = FAST_READ32(obj + 4u);
                preF88 = FAST_READ32(obj + 0x88u);
                preP6C = FAST_READ32(obj + 0x6Cu);
                const uint32_t group = FAST_READ32(obj + 0x7Cu);
                if (group >= 0x100000u && group < 0x2000000u)
                {
                    preWp = FAST_READ32(group + 0x1Cu);
                    preAcc = FAST_READ32(group + 0x98u);
                }
            }

            if (pc == 0x539460u)
            {
                sub_00539460_0x539460(rdram, ctx, runtime);
            }
            else if (pc == 0x539978u)
            {
                sub_00539978_0x539978(rdram, ctx, runtime);
            }
            else
            {
                return;
            }

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if ((n % 32u) == 0u)
            {
                const bool valid = (obj >= 0x100000u && obj < 0x2000000u);
                const uint32_t sub = valid ? FAST_READ32(obj + 8u) : 0u;
                const bool subValid = (sub >= 0x100000u && sub < 0x2000000u);
                const uint32_t subBusy = subValid ? FAST_READ32(sub + 0xCu) : 0u;
                // 0x5392D8 用 R=[[obj+8]+0x10] 与 +0x50/+0x54/+0x58/+0x70 算 +0x90/+0x94；R=0 时两者都得 0。
                const uint32_t r = subValid ? FAST_READ32(sub + 0x10u) : 0u;
                // C-116 追加（只读）：obj+0x18 是输出驱动对象（54A7B0 经 vtable+0x24 向它要已传输字节），
                // 连同 [0x789028]（传输完成计数，唯一写点 0x53F608）一起打出来，判定消费侧是否整条停摆。
                const auto inGuestRam = [](uint32_t a) { return a >= 0x100000u && a < 0x2000000u; };
                const uint32_t drv = valid ? FAST_READ32(obj + 0x18u) : 0u;
                const uint32_t drvVt = inGuestRam(drv) ? FAST_READ32(drv) : 0u;
                const uint32_t drvM24 = inGuestRam(drvVt) ? FAST_READ32(drvVt + 0x24u) : 0u;
                const uint32_t g789028 = FAST_READ32(0x789028u);
                RUNTIME_LOG("[stage] n=" << std::dec << n
                                         << " pc=0x" << std::hex << pc
                                         << " obj=0x" << obj
                                         << " ra=0x" << ra
                                         << " ret=0x" << getRegU32(ctx, 2)
                                         << " f4=0x" << (valid ? FAST_READ32(obj + 4u) : 0u)
                                         << " f98=0x" << (valid ? FAST_READ16(obj + 0x98u) : 0u)
                                         << " sub=0x" << sub
                                         << " sbusy=0x" << subBusy
                                         << " s14=0x" << (subValid ? FAST_READ32(sub + 0x14u) : 0u)
                                         << " s18=0x" << (subValid ? FAST_READ32(sub + 0x18u) : 0u)
                                         << " s1C=0x" << (subValid ? FAST_READ32(sub + 0x1Cu) : 0u)
                                         << " s20=0x" << (subValid ? FAST_READ32(sub + 0x20u) : 0u)
                                         << " s24=0x" << (subValid ? FAST_READ32(sub + 0x24u) : 0u)
                                         << " r=0x" << r
                                         << " f90=0x" << (valid ? FAST_READ32(obj + 0x90u) : 0u)
                                         << " f94=0x" << (valid ? FAST_READ32(obj + 0x94u) : 0u)
                                         << " p50=0x" << (valid ? FAST_READ32(obj + 0x50u) : 0u)
                                         << " p54=0x" << (valid ? FAST_READ32(obj + 0x54u) : 0u)
                                         << " p58=0x" << (valid ? FAST_READ32(obj + 0x58u) : 0u)
                                         << " p4C=0x" << (valid ? FAST_READ32(obj + 0x4Cu) : 0u)
                                         << " p60=0x" << (valid ? FAST_READ32(obj + 0x60u) : 0u)
                                         << " p64=0x" << (valid ? FAST_READ32(obj + 0x64u) : 0u)
                                         << " p68=0x" << (valid ? FAST_READ32(obj + 0x68u) : 0u)
                                         << " p6C=0x" << (valid ? FAST_READ32(obj + 0x6Cu) : 0u)
                                         << " p40=0x" << (valid ? FAST_READ32(obj + 0x40u) : 0u)
                                         << " f8C=0x" << (valid ? FAST_READ32(obj + 0x8Cu) : 0u)
                                         << " p70=0x" << (valid ? FAST_READ32(obj + 0x70u) : 0u)
                                         << " preR=0x" << preR
                                         << " preF4=0x" << preF4
                                         << " preF88=0x" << preF88
                                         << " preP6C=0x" << preP6C
                                         << " preWp=0x" << preWp
                                         << " preAcc=0x" << preAcc
                                         << " wp=0x" << (valid && FAST_READ32(obj + 0x7Cu) >= 0x100000u && FAST_READ32(obj + 0x7Cu) < 0x2000000u ? FAST_READ32(FAST_READ32(obj + 0x7Cu) + 0x1Cu) : 0u)
                                         << " acc=0x" << (valid && FAST_READ32(obj + 0x7Cu) >= 0x100000u && FAST_READ32(obj + 0x7Cu) < 0x2000000u ? FAST_READ32(FAST_READ32(obj + 0x7Cu) + 0x98u) : 0u)
                                         << " drv=0x" << drv
                                         << " drvVt=0x" << drvVt
                                         << " drvM24=0x" << drvM24
                                         << " g789028=0x" << g789028
                                         << std::dec << std::endl);
            }
        }

        // 0x538F48 / 0x538F60 是把流对象 [obj+4] 置 1 / 置 0 的两个写入函数。
        // 观测它们的调用者与写入后的状态，定位“第 8 块之后状态被清 0、无人复位”的源头。
        void movieStreamStateWriteProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x538F48u || pc == 0x538F60u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;

            if (pc == 0x538F48u)
            {
                sub_00538F48_0x538f48(rdram, ctx, runtime);
            }
            else if (pc == 0x538F60u)
            {
                sub_00538F60_0x538f60(rdram, ctx, runtime);
            }
            else
            {
                return;
            }

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if ((n % 32u) == 0u)
            {
                const bool valid = (obj >= 0x100000u && obj < 0x2000000u);
                RUNTIME_LOG("[stw] n=" << std::dec << n
                                       << " pc=0x" << std::hex << pc
                                       << " ra=0x" << ra
                                       << " obj=0x" << obj
                                       << " f4=0x" << (valid ? FAST_READ32(obj + 4u) : 0u)
                                       << " f98=0x" << (valid ? FAST_READ16(obj + 0x98u) : 0u)
                                       << std::dec << std::endl);
            }
        }

        // 0x539760 / 0x539B18 是把流对象 [obj+0x98] 写成 2 的两个候选（无直接调用点，只能间接进入）。
        // 若它们一次都没跑，就是状态机“2→3”这一环缺失的原因。
        void movieState2ProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x539760u || pc == 0x539B18u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;

            if (pc == 0x539760u)
            {
                sub_00539760_0x539760(rdram, ctx, runtime);
            }
            else if (pc == 0x539B18u)
            {
                sub_00539B18_0x539b18(rdram, ctx, runtime);
            }
            else
            {
                return;
            }

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[st2] n=" << std::dec << n
                                       << " pc=0x" << std::hex << pc
                                       << " ra=0x" << ra
                                       << " a0=0x" << a0
                                       << " f4=0x" << (a0 >= 0x100000u && a0 < 0x2000000u ? FAST_READ32(a0 + 4u) : 0u)
                                       << " f98=0x" << (a0 >= 0x100000u && a0 < 0x2000000u ? FAST_READ16(a0 + 0x98u) : 0u)
                                       << std::dec << std::endl);
            }
        }

        // 0x538408(obj) 是流对象的“缓冲余量查询”：返回 +0x8C、(0x40-0x8C)、(0x18-0x88)。
        // 解码能不能继续写就取决于这个余量，用它确认卡住的原因。
        void movieBufferQueryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x538408u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;

            sub_00538408_0x538408(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[bufq] n=" << std::dec << n
                                        << " obj=0x" << std::hex << obj
                                        << " ret=0x" << getRegU32(ctx, 2)
                                        << " f88=0x" << FAST_READ32(obj + 0x88u)
                                        << " f8c=0x" << FAST_READ32(obj + 0x8Cu)
                                        << " f40=0x" << FAST_READ32(obj + 0x40u)
                                        << std::dec << std::endl);
            }
        }

        // 0x543038(obj) 是唯一写 +0x68/+0x6C/+0x70（播放位置）的回调，挂在 [obj+0x78] 上。
        void moviePosUpdateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x543038u);
            const uint32_t obj = freshEntry ? getRegU32(ctx, 4) : 0u;

            sub_00543038_0x543038(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[posupd] n=" << std::dec << n
                                          << " obj=0x" << std::hex << obj
                                          << " f68=0x" << FAST_READ32(obj + 0x68u)
                                          << " f6c=0x" << FAST_READ32(obj + 0x6Cu)
                                          << " f70=0x" << FAST_READ32(obj + 0x70u)
                                          << " f1c=0x" << FAST_READ32(obj + 0x1Cu)
                                          << " f20=0x" << FAST_READ32(obj + 0x20u)
                                          << " f24=0x" << FAST_READ32(obj + 0x24u)
                                          << std::dec << std::endl);
            }
        }

        // 组遍历的上一层入口 0x54AAA0：打印调用者返回地址，定位“每帧驱动”到底由谁发起。
        void movieGroupEntryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x54AAA0u);
            const uint32_t ra = getRegU32(ctx, 31);

            sub_0054AAA0_0x54aaa0(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[gentry] n=" << std::dec << n
                                          << " ra=0x" << std::hex << ra
                                          << std::dec << std::endl);
            }
        }

        // 每帧遍历 16 个流组的迭代器（0x543B00）。用它确认：链还在不在跑、
        // 音频组（0x791B00）的 active(+0) / pump(+1) 在这 4 次之后变成了什么。
        void movieGroupIterProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x543B00u);
            const uint8_t a0 = FAST_READ8(0x791A58u);
            const uint8_t p0 = FAST_READ8(0x791A59u);
            const uint8_t a1 = FAST_READ8(0x791B00u);
            const uint8_t p1 = FAST_READ8(0x791B01u);

            sub_00543B00_0x543b00(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            const uint8_t p1After = FAST_READ8(0x791B01u);
            if (n < 8u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[group] n=" << std::dec << n
                                         << " g0=" << static_cast<int>(a0) << "/" << static_cast<int>(p0)
                                         << " g1=" << static_cast<int>(a1) << "/" << static_cast<int>(p1)
                                         << "->" << static_cast<int>(p1After)
                                         << std::endl);
            }
        }

        // 解码驱动器门槛探针（0x543718）：链为 0x543B00 → 0x5437C8 → 0x543718 → 0x5434C0。
        // 只读，打印三层门槛：job+1 是否 ==2、job+0xA0 是否 >0、[job+4] 指向的 codec 的 +4 是否 ==3。
        void movieDriverGateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x543718u);
            const uint32_t job = freshEntry ? getRegU32(ctx, 4) : 0u;
            // 返回地址就是真实调用点，用它定性到底有几条驱动路径。
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            uint32_t f1 = 0xFFFFu;
            uint32_t fA0 = 0u;
            uint32_t codec = 0u;
            uint32_t codecState = 0xFFFFu;
            const bool readable = (job >= 0x100000u && job < 0x2000000u);
            if (readable)
            {
                f1 = FAST_READ8(job + 1u);
                fA0 = FAST_READ32(job + 0xA0u);
                codec = FAST_READ32(job + 4u);
                if (codec >= 0x100000u && codec < 0x2000000u)
                {
                    codecState = FAST_READ32(codec + 4u);
                }
            }

            sub_00543718_0x543718(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 200u)
            {
                RUNTIME_LOG("[gate] n=" << std::dec << n
                                        << " ra=0x" << std::hex << ra
                                        << " job=0x" << job
                                        << " f1=" << std::dec << f1
                                        << " fA0=0x" << std::hex << fA0
                                        << " codec=0x" << codec
                                        << " cState=" << std::dec << codecState
                                        << std::endl);
            }
        }

        // 0x588B50（影片启动/喂数入口，0x5889E8 直接调用）的守卫探针。
        // 它内部 0x588D00 才调 0x54B480（唯一一次 job+0xA0 补数）；若入口处
        // [[a0+0x2004]+0x2C]==1 会提前返回，永远到不了 0x588D00。
        // 只读记录入口参数与两个守卫字段，用于判断“谁把补数链挡掉了”。
        // 影片播放器方法链 0x588710 → 0x588810 → 0x5889E8 → 0x588B50（→ 0x54B480）。
        // 0x588810 内 0x588920 先调 0x598038（返回全局 [0x7B622C]），只有返回值 ==1
        // 才走 0x588948 → 0x5889E8；同时把该返回值打出来（[mstate]），判断闸门值。
        void moviePlayerChainProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            int idx = -1;
            switch (pc)
            {
            case 0x588710u: idx = 0; break;
            case 0x588810u: idx = 1; break;
            case 0x5889E8u: idx = 2; break;
            case 0x588B50u: idx = 3; break;
            case 0x598038u: idx = 4; break;
            default: return;
            }
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t ra = getRegU32(ctx, 31);
            static std::atomic<uint32_t> s_n[5];
            const uint32_t n = s_n[idx].fetch_add(1u, std::memory_order_relaxed);
            if (n < 8u || (n % 300u) == 0u)
            {
                RUNTIME_LOG("[chain] pc=0x" << std::hex << pc
                                            << " n=" << std::dec << n
                                            << " a0=0x" << std::hex << a0
                                            << " a1=0x" << a1
                                            << " a2=0x" << a2
                                            << " ra=0x" << ra
                                            << std::dec << std::endl);
            }
            switch (pc)
            {
            case 0x588710u: sub_00588710_0x588710(rdram, ctx, runtime); break;
            case 0x588810u: sub_00588810_0x588810(rdram, ctx, runtime); break;
            case 0x5889E8u: sub_005889E8_0x5889e8(rdram, ctx, runtime); break;
            case 0x588B50u: sub_00588B50_0x588b50(rdram, ctx, runtime); break;
            default:
                sub_00598038_0x598038(rdram, ctx, runtime);
                if (ra == 0x588928u)
                {
                    RUNTIME_LOG("[mstate] n=" << std::dec << n
                                              << " ra=0x" << std::hex << ra
                                              << " v0=0x" << getRegU32(ctx, 2)
                                              << std::dec << std::endl);
                }
                break;
            }
        }

        // TODO(remove)：start 链排查完毕（C-115 判死）后删除。
        // start 阶段入口 0x580958（→0x58C968 循环 8 项 0x7B6234 表 → 0x597DE8）。
        // 0x5806B8 内 0x580754 判 [0x7B4A08]-1，非 0 就跳过 0x5807E8；该全局只有清零/自减，
        // 没有置 1，所以 start 阶段从未被调用。这里只读记录入口与 0x7B4A08 当前值。
        void movieStartStageProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x580958u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            sub_00580958_0x580958(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[startstage] n=" << std::dec << n
                            << " a0=0x" << std::hex << a0
                            << " ra=0x" << ra
                            << " f7B4A08=0x" << FAST_READ32(0x7B4A08u)
                            << std::dec << std::endl);
            }
        }

        // TODO(remove)：start 链排查完毕（C-115 判死）后删除。
        // 通道 start 步骤与门控：分发索引 = a1*4，a1=4（索引 0x10）由 0x597EA4 发出。
        // 0x597DE8 内部 0x597DFC 先调 0x58CC60，返回 0 才继续到 start，否则按
        // 0xFF000131 错误跳过。这里只读记录两步的入口参数与返回值。
        void movieStartStepProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x597DE8u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            sub_00597DE8_0x597de8(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[startstep] n=" << std::dec << n
                            << " a0=0x" << std::hex << a0
                            << " ra=0x" << ra
                            << " v0=0x" << getRegU32(ctx, 2)
                            << std::dec << std::endl);
            }
        }

        void movieStartGateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x58CC60u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            sub_0058CC60_0x58cc60(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[startgate] n=" << std::dec << n
                            << " a0=0x" << std::hex << a0
                            << " ra=0x" << ra
                            << " v0=0x" << getRegU32(ctx, 2)
                            << std::dec << std::endl);
            }
        }

        // 视频槽“开流/喂数”入口 0x54B310：播放器 0x5889E8:0x588AB4 以 (a0=槽, a1=长度)
        // 调进来，随后 0x54B358 写 [job+0x9C]/[job+0xA0]。job+0xA0 是“待处理条目/信用”
        // 计数（不是字节数）；整轮只有初始化 0x542A20 把它清 0，说明这条开流路径从未被调用。
        // 这里只读记录入口参数与 job 前后值。
        void movieSlotFeedProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x54B310u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            const bool isJobSlot = (a0 >= 0x791A58u && a0 < 0x791F30u);
            uint32_t beforeA0 = 0xFFFFFFFFu;
            uint32_t before9C = 0xFFFFFFFFu;
            if (freshEntry && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                beforeA0 = FAST_READ32(a0 + 0xA0u);
                before9C = FAST_READ32(a0 + 0x9Cu);
            }

            sub_0054B310_0x54b310(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            uint32_t afterA0 = 0xFFFFFFFFu;
            if (a0 >= 0x100000u && a0 < 0x2000000u)
            {
                afterA0 = FAST_READ32(a0 + 0xA0u);
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 16u || (isJobSlot && n < 64u) || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[slotfeed] n=" << std::dec << n
                                            << " a0=0x" << std::hex << a0
                                            << " a1=0x" << a1
                                            << " ra=0x" << ra
                                            << " jobSlot=" << (isJobSlot ? 1 : 0)
                                            << " fA0=0x" << beforeA0 << "->0x" << afterA0
                                            << " f9C=0x" << before9C
                                            << std::dec << std::endl);
            }
        }

        // 0x54B480 → 0x54B4C0 → 0x54B510 是 job+0xA0 的唯一已知补数链（把本次可用输入
        // 加到解码驱动的门槛值上）。OP 卡住时整条链 0 次调用（[a0f]/[a0add] 均为 0），
        // 这里只读记录链头是否被调用、调用者与 job+0xA0 前后值，用于区分
        // “触发器没来”与“来了但加法没生效”。
        void movieJobFeedEntryProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x54B480u);
            const uint32_t stream = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t ra = freshEntry ? getRegU32(ctx, 31) : 0u;
            uint32_t job = 0u;
            uint32_t before = 0xFFFFFFFFu;
            uint32_t codecState = 0xFFFFu;
            if (freshEntry && stream >= 0x100000u && stream < 0x2000000u)
            {
                job = FAST_READ32(stream + 4u);
                if (job >= 0x100000u && job < 0x2000000u)
                {
                    before = FAST_READ32(job + 0xA0u);
                    const uint32_t codec = FAST_READ32(job + 4u);
                    if (codec >= 0x100000u && codec < 0x2000000u)
                    {
                        codecState = FAST_READ32(codec + 4u);
                    }
                }
            }

            sub_0054B480_0x54b480(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            uint32_t after = 0xFFFFFFFFu;
            if (job >= 0x100000u && job < 0x2000000u)
            {
                after = FAST_READ32(job + 0xA0u);
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u, std::memory_order_relaxed);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[feed] n=" << std::dec << n
                                        << " stream=0x" << std::hex << stream
                                        << " a1=0x" << a1
                                        << " ra=0x" << ra
                                        << " job=0x" << job
                                        << " fA0=0x" << before << "->0x" << after
                                        << " cState=" << std::dec << codecState
                                        << std::endl);
            }
        }

        // [job+0xA0] 补数路径探针（docs §20.37）：0x54B510（静态无调用者，运行期 jalr 进入）
        // → 0x543C38(job, a1) 执行 += a1。只读，记录 a1 与计数前后值。
        void movieJobA0RefillProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x54B510u);
            const uint32_t stream = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            uint32_t job = 0u;
            uint32_t before = 0xFFFFFFFFu;
            if (freshEntry && stream >= 0x100000u && stream < 0x2000000u)
            {
                job = FAST_READ32(stream + 4u);
                if (job >= 0x100000u && job < 0x2000000u)
                {
                    before = FAST_READ32(job + 0xA0u);
                }
            }

            sub_0054B510_0x54b510(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            uint32_t after = 0xFFFFFFFFu;
            if (job >= 0x100000u && job < 0x2000000u)
            {
                after = FAST_READ32(job + 0xA0u);
            }
            static std::atomic<uint32_t> s_n{0u};
            static std::atomic<uint32_t> s_nz{0u};
            const uint32_t n = s_n.fetch_add(1u);
            const bool nz = (a1 != 0u) && (s_nz.fetch_add(1u) < 32u);
            if (n < 16u || nz || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[a0f] n=" << std::dec << n
                                       << " stream=0x" << std::hex << stream
                                       << " job=0x" << job
                                       << " a1=0x" << a1
                                       << " fA0=0x" << before
                                       << "->0x" << after
                                       << std::dec << std::endl);
            }
        }

        // 0x543C38 是 sub_00543BA0 块内的加法入口。
        void movieJobA0AddProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x543C38u);
            const uint32_t job = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            uint32_t before = 0xFFFFFFFFu;
            if (freshEntry && job >= 0x100000u && job < 0x2000000u)
            {
                before = FAST_READ32(job + 0xA0u);
            }

            sub_00543BA0_0x543ba0(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            uint32_t after = 0xFFFFFFFFu;
            if (job >= 0x100000u && job < 0x2000000u)
            {
                after = FAST_READ32(job + 0xA0u);
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[a0add] n=" << std::dec << n
                                         << " job=0x" << std::hex << job
                                         << " a1=0x" << a1
                                         << " fA0=0x" << before
                                         << "->0x" << after
                                         << std::dec << std::endl);
            }
        }

        // 音频流组状态探针（0x542D30 每帧步进）。
        // 对照 PCSX2 OP 存档：组 0x791B00 的真实值为 accepted=0x120、rate=44100、fmt=03 04 02 12。
        void movieStreamStateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x542D30u);
            const uint32_t groupAddr = 0x791B00u;
            const uint8_t active = FAST_READ8(groupAddr + 0u);
            const uint8_t pumpResult = FAST_READ8(groupAddr + 1u);
            const uint8_t hdrCopied = FAST_READ8(groupAddr + 3u);
            const uint32_t accepted = FAST_READ32(groupAddr + 0x98u);
            const uint32_t stream = FAST_READ32(groupAddr + 4u);
            const uint32_t rate = (stream >= 0x100000u && stream < 0x2000000u) ? FAST_READ32(stream + 0x14u) : 0u;
            const uint32_t fmt = (stream >= 0x100000u && stream < 0x2000000u) ? FAST_READ32(stream + 0xCu) : 0u;
            const uint32_t arg0 = getRegU32(ctx, 4);
            const uint32_t arg1 = getRegU32(ctx, 5);
            const uint32_t arg2 = getRegU32(ctx, 6);
            const uint32_t s0 = FAST_READ32(arg0 + 0u);
            const uint32_t s4 = FAST_READ32(arg0 + 4u);

            sub_00542D30_0x542d30(rdram, ctx, runtime);

            const uint8_t pumpAfter = FAST_READ8(groupAddr + 1u);
            const uint32_t acceptedAfter = FAST_READ32(groupAddr + 0x98u);
            const uint32_t streamAfter = FAST_READ32(groupAddr + 4u);
            const uint32_t rateAfter = (streamAfter >= 0x100000u && streamAfter < 0x2000000u)
                                           ? FAST_READ32(streamAfter + 0x14u)
                                           : 0u;

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 8u || (n % 512u) == 0u)
            {
                RUNTIME_LOG("[stream] n=" << std::dec << n
                                          << " active=" << static_cast<int>(active)
                                          << " pumpBefore=" << static_cast<int>(pumpResult)
                                          << " pumpAfter=" << static_cast<int>(pumpAfter)
                                          << " hdr=" << static_cast<int>(hdrCopied)
                                          << " accBefore=0x" << std::hex << accepted
                                          << " accAfter=0x" << acceptedAfter
                                          << " stream=0x" << streamAfter
                                          << " rateBefore=" << std::dec << rate
                                          << " rateAfter=" << rateAfter
                                          << " fmt=0x" << std::hex << fmt
                                          << " a0=0x" << arg0
                                          << " a1=0x" << arg1
                                          << " a2=0x" << arg2
                                          << " obj0=0x" << s0
                                          << " obj4=0x" << s4
                                          << std::dec << std::endl);
            }
        }

        // 声音输出侧的两个候选入口：
        // 0x513BF0 = SDR RPC 服务函数（sid 0x80000704，负责驱动 0x7842xx 那组回调）；
        // 0x560F78 = 唯一带“音频类”命令（0x08/0x0D）的函数，但没有静态直接调用者。
        // 探针只统计调用次数与前 12 次的参数，用来判断它们到底有没有被执行。
        void movieSdrProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const uint32_t a0 = getRegU32(ctx, 4);
            const uint32_t a1 = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);

            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 12u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[sdr] n=" << std::dec << n
                                       << " pc=0x" << std::hex << pc
                                       << " a0=0x" << a0
                                       << " a1=0x" << a1
                                       << " a2=0x" << a2
                                       << std::dec << std::endl);
            }

            if (pc == 0x560F78u)
            {
                sub_00560F78_0x560f78(rdram, ctx, runtime);
            }
            else
            {
                sub_00513BF0_0x513bf0(rdram, ctx, runtime);
            }
        }

        // S1（docs §20.37）：codec 步探针，只读。
        // 0x539110 是 codec 成功后把状态置 2 的入口；0x54D980 / 0x54DA60 / 0x54DA90 是它驱动的三个
        // codec 步。记录入参、返回码与返回后的状态字段，用来区分“第 8 块后没数据可解”与“解了被判失败”。
        void movieCodecProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x539110u || pc == 0x54D980u ||
                                     pc == 0x54DA60u || pc == 0x54DA90u ||
                                     pc == 0x5434C0u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t a2 = freshEntry ? getRegU32(ctx, 6) : 0u;

            if (pc == 0x539110u)
            {
                sub_00539110_0x539110(rdram, ctx, runtime);
            }
            else if (pc == 0x54D980u)
            {
                sub_0054D980_0x54d980(rdram, ctx, runtime);
            }
            else if (pc == 0x54DA60u)
            {
                sub_0054DA60_0x54da60(rdram, ctx, runtime);
            }
            else if (pc == 0x54DA90u)
            {
                sub_0054DA90_0x54da90(rdram, ctx, runtime);
            }
            else if (pc == 0x5434C0u)
            {
                sub_005434C0_0x5434c0(rdram, ctx, runtime);
            }
            else if (pc < 0x5434C0u)
            {
                sub_00539110_0x539110(rdram, ctx, runtime);
            }
            else if (pc < 0x54D980u)
            {
                sub_005434C0_0x5434c0(rdram, ctx, runtime);
            }
            else if (pc < 0x54DA60u)
            {
                sub_0054D980_0x54d980(rdram, ctx, runtime);
            }
            else if (pc < 0x54DA90u)
            {
                sub_0054DA60_0x54da60(rdram, ctx, runtime);
            }
            else
            {
                // 非规范入口（函数内部地址）：交给原函数按 ctx->pc 自行分派，
                // 不能直接 return，否则等于吞掉这次调用。
                sub_0054DA90_0x54da90(rdram, ctx, runtime);
            }
            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_calls{0u};
            const uint32_t n = s_calls.fetch_add(1u);
            if (n < 64u || (n % 8u) == 0u)
            {
                const bool valid = (a0 >= 0x100000u && a0 < 0x2000000u);
                RUNTIME_LOG("[codec] n=" << std::dec << n
                                         << " pc=0x" << std::hex << pc
                                         << " a0=0x" << a0
                                         << " a1=0x" << a1
                                         << " a2=0x" << a2
                                         << " ret=0x" << getRegU32(ctx, 2)
                                         << " f4=0x" << (valid ? FAST_READ32(a0 + 4u) : 0u)
                                         << " f8=0x" << (valid ? FAST_READ32(a0 + 8u) : 0u)
                                         << " fC=0x" << (valid ? FAST_READ32(a0 + 0xCu) : 0u)
                                         << " f7c=0x" << (valid ? FAST_READ32(a0 + 0x7Cu) : 0u)
                                         << " f90=0x" << (valid ? FAST_READ32(a0 + 0x90u) : 0u)
                                         << " f94=0x" << (valid ? FAST_READ32(a0 + 0x94u) : 0u)
                                         << std::dec << std::endl);
            }

            // 输入窗口：0x5434C0 的 a1/a2 是本次可解的输入量与输出量（docs §20.37）。
            if (pc == 0x5434C0u)
            {
                static std::atomic<uint32_t> s_c4{0u};
                const uint32_t c4n = s_c4.fetch_add(1u);
                if (c4n < 16u || (c4n % 8u) == 0u)
                {
                    RUNTIME_LOG("[c4] n=" << std::dec << c4n
                                          << " a1=0x" << std::hex << a1
                                          << " a2=0x" << a2
                                          << " f50=0x" << (a0 >= 0x100000u && a0 < 0x2000000u ? FAST_READ32(a0 + 0x50u) : 0u)
                                          << " f34=0x" << (a0 >= 0x100000u && a0 < 0x2000000u ? FAST_READ32(a0 + 0x34u) : 0u)
                                          << " ret=0x" << getRegU32(ctx, 2)
                                          << std::dec << std::endl);
                }
            }
            // 输出落点：0x54DA60 返回后 [+0x88] 与 [+0x5C] 指向缓冲的前 4 字节，
            // 用来区分“写了但全是 0”与“根本没写”。
            if (pc == 0x54DA60u && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                static std::atomic<uint32_t> s_w8{0u};
                const uint32_t w8n = s_w8.fetch_add(1u);
                if (w8n < 16u || (w8n % 8u) == 0u)
                {
                    const uint32_t f88 = FAST_READ32(a0 + 0x88u);
                    const uint32_t f8c = FAST_READ32(a0 + 0x8Cu);
                    const uint32_t pcmPtr = FAST_READ32(a0 + 0x5Cu);
                    const uint8_t *pcm = getMemPtr(rdram, pcmPtr);
                    uint32_t b0 = 0u;
                    uint32_t b1 = 0u;
                    uint32_t b2 = 0u;
                    uint32_t b3 = 0u;
                    if (pcm != nullptr)
                    {
                        b0 = pcm[0];
                        b1 = pcm[1];
                        b2 = pcm[2];
                        b3 = pcm[3];
                    }
                    RUNTIME_LOG("[w8] n=" << std::dec << w8n
                                          << " f88=0x" << std::hex << f88
                                          << " f8c=0x" << f8c
                                          << " ptr=0x" << pcmPtr
                                          << " b=" << b0 << "," << b1 << "," << b2 << "," << b3
                                          << std::dec << std::endl);
                }
            }
        }

        // 音频喂料函数 0x589CD8 的调用探针（docs §20.37）：
        // 确认它是否还在被调用、返回值（本次喂入长度）是多少。
        void movieAudioFeederProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x589CD8u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t a2 = freshEntry ? getRegU32(ctx, 6) : 0u;
            const uint32_t a3 = freshEntry ? getRegU32(ctx, 7) : 0u;
            const uint32_t ring = 0x7AE860u;
            const uint32_t before10 = freshEntry ? FAST_READ32(ring + 0x10u) : 0u;

            sub_00589CD8_0x589cd8(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 64u) == 0u)
            {
                RUNTIME_LOG("[feeder] n=" << std::dec << n
                                          << " ret=0x" << std::hex << getRegU32(ctx, 2)
                                          << " a0=0x" << a0
                                          << " a1=0x" << a1
                                          << " a2=0x" << a2
                                          << " a3=0x" << a3
                                          << " f10=0x" << before10
                                          << "->0x" << FAST_READ32(ring + 0x10u)
                                          << std::dec << std::endl);
            }
        }

        // 0x538B40(codec) 的返回值是 0x5434C0 里“逐轨解码”循环的上限；
        // 返回 0 时整段解码被跳过（docs §20.37）。这里只观察它的返回值。
        void movieTrackCountProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x538B40u);
            const uint32_t codec = freshEntry ? getRegU32(ctx, 4) : 0u;

            sub_00538B40_0x538b40(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 64u) == 0u)
            {
                RUNTIME_LOG("[tracks] n=" << std::dec << n
                                          << " codec=0x" << std::hex << codec
                                          << " ret=" << std::dec << getRegU32(ctx, 2)
                                          << " f0=0x" << std::hex << (codec >= 0x100000u && codec < 0x2000000u ? FAST_READ32(codec) : 0u)
                                          << " f4=0x" << (codec >= 0x100000u && codec < 0x2000000u ? FAST_READ32(codec + 4u) : 0u)
                                          << std::dec << std::endl);
            }
        }

        // 0x538FE8 / 0x538FF0(codec) 决定 0x5434C0 每轮可处理量 n=min(FF0, FE8-job[0x34])。
        void movieWindowProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x538FE8u || pc == 0x538FF0u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;

            if (pc == 0x538FE8u)
            {
                sub_00538FE8_0x538fe8(rdram, ctx, runtime);
            }
            else if (pc == 0x538FF0u)
            {
                sub_00538FF0_0x538ff0(rdram, ctx, runtime);
            }
            else
            {
                return;
            }

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 64u) == 0u)
            {
                RUNTIME_LOG("[win] n=" << std::dec << n
                                       << " pc=0x" << std::hex << pc
                                       << " codec=0x" << a0
                                       << " ret=" << std::dec << getRegU32(ctx, 2)
                                       << std::endl);
            }
        }

        // 状态机恢复链探针（docs §20.37）：
        // 0x538B30(codec) 是“0→1”提升前的门（要求 ==0xF）；0x538F48 是真正把 +4 由 0 改成 1 的函数。
        void movieStateReviveProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x538B30u || pc == 0x538F48u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            uint32_t f3 = 0u;
            uint32_t f4Before = 0u;
            if (freshEntry && a0 >= 0x100000u && a0 < 0x2000000u)
            {
                f3 = FAST_READ8(a0 + 3u);
                f4Before = FAST_READ32(a0 + 4u);
            }

            if (pc == 0x538B30u)
            {
                sub_00538B30_0x538b30(rdram, ctx, runtime);
            }
            else if (pc == 0x538F48u)
            {
                sub_00538F48_0x538f48(rdram, ctx, runtime);
            }
            else if (pc < 0x538F48u)
            {
                sub_00538B30_0x538b30(rdram, ctx, runtime);
            }
            else
            {
                // 内部入口：交给原函数按 ctx->pc 分派，避免吞掉调用。
                sub_00538F48_0x538f48(rdram, ctx, runtime);
            }

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 24u || (n % 64u) == 0u)
            {
                const uint32_t f4After = (a0 >= 0x100000u && a0 < 0x2000000u) ? FAST_READ32(a0 + 4u) : 0u;
                RUNTIME_LOG("[revive] n=" << std::dec << n
                                          << " pc=0x" << std::hex << pc
                                          << " codec=0x" << a0
                                          << " f3=" << std::dec << f3
                                          << " f4=" << f4Before << "->" << f4After
                                          << " f98=0x" << std::hex << (a0 >= 0x100000u && a0 < 0x2000000u ? (FAST_READ16(a0 + 0x98u) & 0xFFFFu) : 0u)
                                          << " fC=0x" << (a0 >= 0x100000u && a0 < 0x2000000u ? FAST_READ32(a0 + 0xCu) : 0u)
                                          << " fB4=0x" << (a0 >= 0x100000u && a0 < 0x2000000u ? FAST_READ32(a0 + 0xB4u) : 0u)
                                          << " g5398=0x" << FAST_READ32(0x785398u)
                                          << " ret=0x" << getRegU32(ctx, 2)
                                          << std::endl);
            }
        }

        // 句柄来源探针（docs §20.37 最后一环）：
        // codec+0xB4 是句柄指针，实测恒 0，初始化因此把 +0x98 写成 0。
        // 0x54DEB0 是唯一以全局 0x7E63C0 为对象去设 +0xB4 的已知入口。
        void movieHandleProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x54DEB0u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t a1 = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t g = freshEntry ? FAST_READ32(0x7E63C0u) : 0u;
            sub_0054DEB0_0x54deb0(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 256u) == 0u)
            {
                const uint32_t fB4 = (a0 >= 0x100000u && a0 < 0x2000000u) ? FAST_READ32(a0 + 0xB4u) : 0u;
                RUNTIME_LOG("[hdl] n=" << std::dec << n
                                       << " a0=0x" << std::hex << a0
                                       << " a1=0x" << a1
                                       << " g=0x" << g
                                       << " fB4=0x" << fB4
                                       << std::dec << std::endl);
            }
        }

        // 播放器侧探针（docs §20.37）：0x533E30 是 0x5501C0 那条建句柄链的上游。
        // 只记录是否被调用、入参与全局回调槽。
        void moviePlayerProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x533E30u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            sub_00533E30_0x533e30(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[pl] n=" << std::dec << n
                                      << " a0=0x" << std::hex << a0
                                      << " g5398=0x" << FAST_READ32(0x785398u)
                                      << " g63c0=0x" << FAST_READ32(0x7E63C0u)
                                      << " s0=0x" << FAST_READ32(0x791A58u + 4u)
                                      << " s1=0x" << FAST_READ32(0x791A58u + 0xA8u + 4u)
                                      << " s2=0x" << FAST_READ32(0x791A58u + 0x150u + 4u)
                                      << " s3=0x" << FAST_READ32(0x791A58u + 0x1F8u + 4u)
                                      << " s15=0x" << FAST_READ32(0x791A58u + 15u * 0xA8u + 4u)
                                      << std::dec << std::endl);
            }
        }

        // 音频句柄建立探针（docs §20.37 最后一环）：
        // 0x5501C0 是唯一同时写 codec+0xB4（句柄）与 +0x5398（回调 0x785398）的路径。
        // codec+0xB4 为 0 时 0x53869C 直接报错返回，初始化因此不写 +0x98。
        void movieHandleCreateProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x5501C0u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t holder = (freshEntry && a0 >= 0x100000u && a0 < 0x2000000u)
                                       ? FAST_READ32(a0 + 4u) : 0u;
            sub_005501C0_0x5501c0(rdram, ctx, runtime);
            if (!freshEntry)
            {
                return;
            }
            uint32_t fB4 = 0u;
            uint32_t f5398 = 0u;
            if (holder >= 0x100000u && holder < 0x2000000u)
            {
                const uint32_t inner = FAST_READ32(holder + 4u);
                if (inner >= 0x100000u && inner < 0x2000000u)
                {
                    fB4 = FAST_READ32(inner + 0xB4u);
                    f5398 = FAST_READ32(inner + 0x5398u);
                }
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 16u || (n % 256u) == 0u)
            {
                RUNTIME_LOG("[mk] n=" << std::dec << n
                                      << " a0=0x" << std::hex << a0
                                      << " holder=0x" << holder
                                      << " fB4=0x" << fB4
                                      << " f5398=0x" << f5398
                                      << " ret=0x" << getRegU32(ctx, 2)
                                      << std::dec << std::endl);
            }
        }

        // “设为 0xF”链探针（docs §20.37）：
        // 0x538990 是探测链入口，0x536A88 是全产物唯一写 +0x98=0xF 的路径落点。
        // 只记录是否被调用、入参与返回值。
        void movieModeSetProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x538990u || pc == 0x536A88u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;

            if (pc == 0x538990u)
            {
                sub_00538990_0x538990(rdram, ctx, runtime);
            }
            else if (pc == 0x536A88u)
            {
                sub_00536A58_0x536a58(rdram, ctx, runtime);
            }
            else if (pc >= 0x538990u)
            {
                sub_00538990_0x538990(rdram, ctx, runtime);
            }
            else
            {
                // 内部入口：交给原函数按 ctx->pc 分派，避免吞掉调用。
                sub_00536A58_0x536a58(rdram, ctx, runtime);
            }

            if (!freshEntry)
            {
                return;
            }
            static std::atomic<uint32_t> s_n{0u};
            const uint32_t n = s_n.fetch_add(1u);
            if (n < 24u || (n % 64u) == 0u)
            {
                const uint32_t codec = (a0 >= 0x100000u && a0 < 0x2000000u) ? a0 : 0u;
                RUNTIME_LOG("[mode] n=" << std::dec << n
                                        << " pc=0x" << std::hex << pc
                                        << " a0=0x" << a0
                                        << " ret=0x" << getRegU32(ctx, 2)
                                        << " f4=0x" << (codec != 0u ? FAST_READ32(codec + 4u) : 0u)
                                        << " f98=0x" << (codec != 0u ? (FAST_READ16(codec + 0x98u) & 0xFFFFu) : 0u)
                                        << " f9a=0x" << (codec != 0u ? (FAST_READ16(codec + 0x9Au) & 0xFFFFu) : 0u)
                                        << " fC=0x" << (codec != 0u ? FAST_READ32(codec + 0xCu) : 0u)
                                        << " fB4=0x" << (codec != 0u ? FAST_READ32(codec + 0xB4u) : 0u)
                                        << std::dec << std::endl);
            }
        }

        // 0x538990 的五个探测项（docs §20.37）：任一返回非 0 就整体失败（返回 0x8000）。
        // 只记录每个探测项的入参与返回值，用来判断是“格式不支持”还是“前置缺失”。
        void movieProbeChainHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pc = ctx->pc;
            const bool freshEntry = (pc == 0x539AF0u || pc == 0x53A2F8u ||
                                     pc == 0x537040u || pc == 0x537928u ||
                                     pc == 0x536B38u);
            const uint32_t a0 = freshEntry ? getRegU32(ctx, 4) : 0u;

            if (pc == 0x539AF0u)
            {
                sub_00539AF0_0x539af0(rdram, ctx, runtime);
            }
            else if (pc == 0x53A2F8u)
            {
                sub_0053A2F8_0x53a2f8(rdram, ctx, runtime);
            }
            else if (pc == 0x537040u)
            {
                sub_00537040_0x537040(rdram, ctx, runtime);
            }
            else if (pc == 0x537928u)
            {
                sub_00537928_0x537928(rdram, ctx, runtime);
            }
            else if (pc == 0x536B38u)
            {
                sub_00536B38_0x536b38(rdram, ctx, runtime);
            }
            else if (pc < 0x537040u)
            {
                sub_00536B38_0x536b38(rdram, ctx, runtime);
            }
            else if (pc < 0x537928u)
            {
                sub_00537040_0x537040(rdram, ctx, runtime);
            }
            else if (pc < 0x539AF0u)
            {
                sub_00537928_0x537928(rdram, ctx, runtime);
            }
            else if (pc < 0x53A2F8u)
            {
                sub_00539AF0_0x539af0(rdram, ctx, runtime);
            }
            else
            {
                // 内部入口：交给原函数按 ctx->pc 分派，避免吞掉调用。
                sub_0053A2F8_0x53a2f8(rdram, ctx, runtime);
            }

            if (!freshEntry)
            {
                return;
            }
            RUNTIME_LOG("[pchain] pc=0x" << std::hex << pc
                                         << " a0=0x" << a0
                                         << " ret=0x" << getRegU32(ctx, 2)
                                         << std::dec << std::endl);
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
            const bool slotProbeOk = runtime->replaceFunction(0x589CF0u, &movieStreamSlotProbeHook);
            const bool feederOk = (std::getenv("PS2X_MOVIE_FEEDER_PROBE") != nullptr) &&
                                  runtime->replaceFunction(0x567308u, &movieFeederProbeHook);
            const bool sinkProbeOk = (std::getenv("PS2X_MOVIE_SINK_PROBE") != nullptr) &&
                                     runtime->replaceFunction(0x5570E0u, &movieSinkCallProbeHook);
            const bool outcbProbeOk = (std::getenv("PS2X_MOVIE_OUTCB_PROBE") != nullptr) &&
                                      runtime->replaceFunction(0x542110u, &movieOutCallbackProbeHook);
            const bool codecProbeOk = (std::getenv("PS2X_CODEC_PROBE") != nullptr) &&
                                      (runtime->replaceFunction(0x539110u, &movieCodecProbeHook) &
                                       runtime->replaceFunction(0x54D980u, &movieCodecProbeHook) &
                                       runtime->replaceFunction(0x54DA60u, &movieCodecProbeHook) &
                                       runtime->replaceFunction(0x54DA90u, &movieCodecProbeHook) &
                                       runtime->replaceFunction(0x5434C0u, &movieCodecProbeHook));
            const bool sdrProbeOk = (std::getenv("PS2X_SDR_PROBE") != nullptr) &&
                                    runtime->replaceFunction(0x513BF0u, &movieSdrProbeHook) &&
                                    runtime->replaceFunction(0x560F78u, &movieSdrProbeHook);
            const bool feederEntryOk = (std::getenv("PS2X_CODEC_PROBE") != nullptr) &&
                                       runtime->replaceFunction(0x589CD8u, &movieAudioFeederProbeHook) &&
                                       runtime->replaceFunction(0x538B40u, &movieTrackCountProbeHook) &&
                                       runtime->replaceFunction(0x538FE8u, &movieWindowProbeHook) &&
                                       runtime->replaceFunction(0x538FF0u, &movieWindowProbeHook) &&
                                       runtime->replaceFunction(0x538B30u, &movieStateReviveProbeHook) &&
                                       runtime->replaceFunction(0x538F48u, &movieStateReviveProbeHook) &&
                                       runtime->replaceFunction(0x538990u, &movieModeSetProbeHook) &&
                                       runtime->replaceFunction(0x536A88u, &movieModeSetProbeHook) &&
                                       runtime->replaceFunction(0x539AF0u, &movieProbeChainHook) &&
                                       runtime->replaceFunction(0x53A2F8u, &movieProbeChainHook) &&
                                       runtime->replaceFunction(0x537040u, &movieProbeChainHook) &&
                                       runtime->replaceFunction(0x537928u, &movieProbeChainHook) &&
                                       runtime->replaceFunction(0x536B38u, &movieProbeChainHook) &&
                                       runtime->replaceFunction(0x54DEB0u, &movieHandleProbeHook) &&
                                       runtime->replaceFunction(0x5501C0u, &movieHandleCreateProbeHook) &&
                                       runtime->replaceFunction(0x533E30u, &moviePlayerProbeHook);
            (void)feederEntryOk;
            (void)runtime->replaceFunction(0x580368u, &movieRequestObjProbeHook);
            const char *streamProbeEnv = std::getenv("PS2X_STREAM_PROBE");
            const bool streamProbeOk = (streamProbeEnv != nullptr && streamProbeEnv[0] != '\0' && streamProbeEnv[0] != '0') &&
                                       runtime->replaceFunction(0x542D30u, &movieStreamStateProbeHook) &&
                                       runtime->replaceFunction(0x543B00u, &movieGroupIterProbeHook) &&
                                       runtime->replaceFunction(0x543718u, &movieDriverGateProbeHook) &&
                                       runtime->replaceFunction(0x54B310u, &movieSlotFeedProbeHook) &&
                                       runtime->replaceFunction(0x597DE8u, &movieStartStepProbeHook) &&
                                       runtime->replaceFunction(0x58CC60u, &movieStartGateProbeHook) &&
                                       runtime->replaceFunction(0x580958u, &movieStartStageProbeHook) &&
                                       runtime->replaceFunction(0x588710u, &moviePlayerChainProbeHook) &&
                                       runtime->replaceFunction(0x588810u, &moviePlayerChainProbeHook) &&
                                       runtime->replaceFunction(0x5889E8u, &moviePlayerChainProbeHook) &&
                                       runtime->replaceFunction(0x588B50u, &moviePlayerChainProbeHook) &&
                                       runtime->replaceFunction(0x598038u, &moviePlayerChainProbeHook) &&
                                       runtime->replaceFunction(0x54B480u, &movieJobFeedEntryProbeHook) &&
                                       runtime->replaceFunction(0x54B510u, &movieJobA0RefillProbeHook) &&
                                       runtime->replaceFunction(0x543C38u, &movieJobA0AddProbeHook) &&
                                       runtime->replaceFunction(0x54AAA0u, &movieGroupEntryProbeHook) &&
                                       runtime->replaceFunction(0x5395B0u, &movieStreamOutProbeHook) &&
                                       (runtime->replaceFunction(0x538FF0u, &movieStreamBindProbeHook) |
                                        runtime->replaceFunction(0x538FF8u, &movieStreamBindProbeHook)) &&
                                       runtime->replaceFunction(0x538438u, &movieCursorAdvanceProbeHook) &&
                                       runtime->replaceFunction(0x538408u, &movieBufferQueryProbeHook) &&
                                       runtime->replaceFunction(0x539460u, &movieFrameStageProbeHook) &&
                                       runtime->replaceFunction(0x539978u, &movieFrameStageProbeHook) &&
                                       runtime->replaceFunction(0x5921A8u, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x596318u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x58A1F0u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x590B10u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x590728u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x58AB70u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x585430u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x5863B8u, &movieGuardProbeHook) &&
                                       runtime->replaceFunction(0x58D090u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x58D248u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x58D2B0u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x58DF78u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x58E178u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x589CF0u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x58CA40u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x558D38u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x55B918u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x558BE8u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x559588u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x558658u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x55ADD0u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x55C9A8u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x5960E8u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x596300u, &movieReadPumpProbeHook) &&
                                       runtime->replaceFunction(0x538F48u, &movieStreamStateWriteProbeHook) &&
                                       runtime->replaceFunction(0x538F60u, &movieStreamStateWriteProbeHook) &&
                                       runtime->replaceFunction(0x539760u, &movieState2ProbeHook) &&
                                       runtime->replaceFunction(0x539B18u, &movieState2ProbeHook) &&
                                       runtime->replaceFunction(0x543038u, &moviePosUpdateProbeHook) &&
                                       runtime->replaceFunction(0x592880u, &movieStepProbeHook) &&
                                       runtime->replaceFunction(0x595778u, &movieDecodeFlagProbeHook) &&
                                       runtime->replaceFunction(0x595F90u, &movieFrameStepEntryProbeHook) &&
                                       runtime->replaceFunction(0x594618u, &movieReadyCheckProbeHook) &&
                                       runtime->replaceFunction(0x592B38u, &movieStepCheckProbeHook) &&
                                       runtime->replaceFunction(0x58F638u, &movieReleaseCountProbeHook) &&
                                       runtime->replaceFunction(0x58FBD8u, &movieReleaseCountProbeHook) &&
                                       runtime->replaceFunction(0x593CC8u, &movieReleaseCountProbeHook) &&
                                       runtime->replaceFunction(0x5946E0u, &movieReleaseCountProbeHook) &&
                                       runtime->replaceFunction(0x593558u, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x57C040u, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x57C098u, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x579998u, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x58FC58u, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x590408u, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x59063Cu, &movieDisplayGateProbeHook) &&
                                       runtime->replaceFunction(0x593D40u, &moviePresentProbeHook) &&
                                       runtime->replaceFunction(0x594738u, &moviePresentProbeHook) &&
                                       runtime->replaceFunction(0x593E00u, &moviePresentProbeHook) &&
                                       runtime->replaceFunction(0x594008u, &moviePresentProbeHook) &&
                                       runtime->replaceFunction(0x598048u, &moviePresentProbeHook) &&
                                       runtime->replaceFunction(0x594068u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x5940A0u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x5940D8u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x5940E8u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x594128u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x59416Cu, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x593AF8u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x57C1C8u, &movieReleaseEntryProbeHook) &&
                                       runtime->replaceFunction(0x58A7E0u, &movieReleaseHelperProbeHook) &&
                                       runtime->replaceFunction(0x58A840u, &movieReleaseHelperProbeHook) &&
                                       runtime->replaceFunction(0x59C820u, &movieVtableDispatchProbeHook) &&
                                       runtime->replaceFunction(0x57F1B4u, &movieDisplayTickProbeHook) &&
                                       runtime->replaceFunction(0x57F1E8u, &movieDisplayTickProbeHook) &&
                                       runtime->replaceFunction(0x57F1F8u, &movieDisplayTickProbeHook) &&
                                       runtime->replaceFunction(0x598920u, &movieReleaseTickProbeHook) &&
                                       runtime->replaceFunction(0x59896Cu, &movieReleaseTickProbeHook) &&
                                       runtime->replaceFunction(0x58FC00u, &movieUpdateLoopProbeHook) &&
                                       runtime->replaceFunction(0x58FC20u, &movieUpdateLoopProbeHook) &&
                                       runtime->replaceFunction(0x57FA50u, &movieReleaseDriverProbeHook) &&
                                       runtime->replaceFunction(0x57FAD8u, &movieReleaseDriverProbeHook) &&
                                       runtime->replaceFunction(0x5921DCu, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x5921F0u, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x592218u, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x59222Cu, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x592240u, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x592250u, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x592264u, &movieStepGateProbeHook) &&
                                       runtime->replaceFunction(0x595AC8u, &movieDecodeStepProbeHook) &&
                                       runtime->replaceFunction(0x595E60u, &movieDecodeStepProbeHook) &&
                                       runtime->replaceFunction(0x592880u, &movieStepEntryProbeHook) &&
                                       runtime->replaceFunction(0x590648u, &movieStepEntryProbeHook) &&
                                       runtime->replaceFunction(0x5928E0u, &movieStepEarlyExitProbeHook) &&
                                       runtime->replaceFunction(0x592B88u, &movieStepEarlyExitProbeHook) &&
                                       runtime->replaceFunction(0x593E2Cu, &moviePacketProbeHook) &&
                                       runtime->replaceFunction(0x59BAC0u, &moviePacketQueueProbeHook) &&
                                       runtime->replaceFunction(0x59A928u, &movieQueueStateProbeHook) &&
                                       runtime->replaceFunction(0x59B3E0u, &movieQueueWriterEntryProbeHook) &&
                                       runtime->replaceFunction(0x59A808u, &movieQueueWriterCallerProbeHook) &&
                                       runtime->replaceFunction(0x5A2630u, &movieClockTickProbeHook) &&
                                       runtime->replaceFunction(0x59CAF0u, &movieClockCalcProbeHook) &&
                                       runtime->replaceFunction(0x549738u, &movieAudioClockProbeHook) &&
                                       runtime->replaceFunction(0x5392D8u, &movieStreamCursorProbeHook) &&
                                       runtime->replaceFunction(0x59AD68u, &movieGateReadProbeHook) &&
                                       runtime->replaceFunction(0x59BC48u, &movieGateResultProbeHook) &&
                                       runtime->replaceFunction(0x59BD98u, &movieGatePushProbeHook) &&
                                       runtime->replaceFunction(0x59BE10u, &movieGateFinalProbeHook) &&
                                       runtime->replaceFunction(0x59B8F0u, &movieStreamTickProbeHook) &&
                                       runtime->replaceFunction(0x596468u, &movieStreamTickCallerProbeHook) &&
                                       runtime->replaceFunction(0x596F48u, &movieStreamAncestorProbeHook) &&
                                       runtime->replaceFunction(0x580D30u, &movieStreamAncestor2ProbeHook) &&
                                       runtime->replaceFunction(0x596FB0u, &movieStreamMidProbeHook) &&
                                       runtime->replaceFunction(0x59AF60u, &movieStreamAltProbeHook) &&
                                       runtime->replaceFunction(0x2FD1E0u, &movieTimeModeFlagProbeHook) &&
                                       runtime->replaceFunction(0x2E41B0u, &movieFlagChainProbeHook) &&
                                       runtime->replaceFunction(0x2E4250u, &movieFlagChain2ProbeHook) &&
                                       runtime->replaceFunction(0x563FD0u, &moviePosReadPosProbeHook) &&
                                       runtime->replaceFunction(0x563230u, &moviePosAuxPosProbeHook) &&
                                       runtime->replaceFunction(0x564018u, &movieConsumedSumProbeHook);
            (void)movieTraceEnabled();
            RUNTIME_LOG("[ring-hook] audioSlots=slot4(0x7AE860)|slot5(0x7AE8A0)"
                        << " claim=" << submitOk
                        << " publish=" << publishOk
                        << " rollback=" << releaseOk
                        << " slotProbe=" << slotProbeOk
                        << " feeder=" << feederOk
                        << " sinkProbe=" << sinkProbeOk
                        << " outcbProbe=" << outcbProbeOk
                        << " codecProbe=" << codecProbeOk
                        << " sdrProbe=" << sdrProbeOk
                        << " streamProbe=" << streamProbeOk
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
