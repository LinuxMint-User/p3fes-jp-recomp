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
#include <tuple>

#include "Syscalls/Helpers/State.h"
#include "runtime/ps2_audio.h"

namespace ps2_stubs
{
// 由 CD.cpp 提供：直接从光盘映像把扇区读进 guest 内存（供 HLE 侧 PSS 预读使用）
bool cdReadSectorsToGuest(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t byteCount);

#define PS2X_STUB_ONCE(tag) do { static bool s_once = false; if (!s_once) { s_once = true; RUNTIME_LOG("[stub-once] " tag); } } while (0)

    namespace
    {
        // 影片流环形缓冲的音频槽。guest 的 CRI 库固定分配，地址在 0x7AE860
        // （音频环长 0x5DCC；视频槽 0x7AE820 环长 0x4C400），见 docs §20.19/§20.20。
        constexpr uint32_t kMovieAudioRingAddr = 0x7AE860u;
        constexpr uint32_t kMovieVideoRingAddr = 0x7AE820u;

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

        bool isMovieRing(uint32_t ring)
        {
            return ring == kMovieAudioRingAddr || ring == kMovieVideoRingAddr;
        }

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
                RUNTIME_LOG("[ring-e] job=0x" << std::hex << ring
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
            RUNTIME_LOG("[ring] ev=" << std::dec << events << std::endl);
            for (const auto &[key, value] : snapshot)
            {
                RUNTIME_LOG("[ring-c] job=0x" << std::hex << std::get<0>(key) << std::dec
                                              << " op=" << movieRingOpName(std::get<1>(key))
                                              << " tid=" << std::get<2>(key)
                                              << " side=" << std::get<3>(key)
                                              << " n=" << value.first
                                              << " bytes=" << value.second << std::endl);
            }
            for (uint32_t job : {kMovieVideoRingAddr, kMovieAudioRingAddr})
            {
                RUNTIME_LOG("[ring-f] job=0x" << std::hex << job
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
        void movieAudioRingSubmitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // ctx->pc 不在入口地址时表示从挂起点恢复执行，此时 a0 已不是 job 参数。
            const bool freshEntry = (ctx->pc == 0x5632E0u);
            const uint32_t ring = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t side = freshEntry ? getRegU32(ctx, 5) : 0u;
            const bool isAudio = freshEntry && (ring == kMovieAudioRingAddr);
            const uint32_t oldWp = isAudio ? FAST_READ32(ring + 0x18u) : 0u;

            sub_005632E0_0x5632e0(rdram, ctx, runtime);

            if (freshEntry)
            {
                movieRingProbeRecord(rdram, runtime, ring, kRingOpClaim, static_cast<int>(side), getRegU32(ctx, 2));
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
            if (!isAudio || !movieRingPatchEnabled())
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
        void movieAudioRingReleaseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x5636A0u);
            const uint32_t ring = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t mode = freshEntry ? getRegU32(ctx, 5) : 0u;
            const bool isAudio = freshEntry && (ring == kMovieAudioRingAddr);
            const uint32_t savedWp = isAudio ? FAST_READ32(ring + 0x18u) : 0u;

            sub_005636A0_0x5636a0(rdram, ctx, runtime);

            if (freshEntry)
            {
                movieRingProbeRecord(rdram, runtime, ring, kRingOpRollback, static_cast<int>(mode), 0u);
            }
            if (isAudio && movieRingPatchEnabled())
            {
                FAST_WRITE32(ring + 0x18u, savedWp);
            }
        }

        // 影片音频数据源：默认改为从 guest 环的真实投递（mode1 拷贝）取 ADX 流，
        // 宿主解码出声；PS2X_MOVIE_AUDIO_FROM_RING=0 回到旧的 PSS 解复用喂食。
        // 注意不能用 A 侧领取窗口：A 侧额度被补账 hook 注入过，窗口里可能是陈数据。
        bool movieAudioFromRing()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_AUDIO_FROM_RING");
                return !(value != nullptr && value[0] == '0' && value[1] == '\0');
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

        // ---- 实验：宿主给 guest 的 ADX 解码槽喂数据、取走 PCM（PS2X_MOVIE_SLOT_FEED=1）----
        // 槽 0x79567C（槽表 0x795640 + 1×0x3C）由 0x54DA90(slot) 每帧驱动：
        // a0=[+0x18] 压缩输入指针、a1=[+0x1C] 块数、a2=[+0x20] PCM 输出指针。
        // 三个游标只读不回写（见 docs §20.33），EE 里没有供给者，所以由宿主每帧填。
        constexpr uint32_t kMovieAdxSlotAddr = 0x79567Cu;
        constexpr size_t kMovieAdxBlockBytes = 36u;          // 立体声：18 字节 × 2 声道
        constexpr size_t kMovieAdxPcmBytesPerBlock = 128u;   // 32 帧 × 2 声道 × 2 字节

        struct MovieSlotFeed
        {
            std::mutex mutex;
            std::vector<uint8_t> pending; // 待喂的 ADX 数据（头已去掉）
            size_t offset = 0u;
            uint32_t adxBuf = 0u;
            uint32_t pcmBuf = 0u;
            // 每次影片音频投递清零；槽 hook 每次自增，用来在影片结束后自然失效。
            std::atomic<uint32_t> freshness{0xFFFFFFFFu};
            std::atomic<uint64_t> fedBlocks{0u};
            std::atomic<uint64_t> takenBlocks{0u};
        };

        MovieSlotFeed g_movieSlotFeed;

        bool movieSlotFeedEnabled()
        {
            static const bool s_enabled = []
            {
                const char *value = std::getenv("PS2X_MOVIE_SLOT_FEED");
                return value != nullptr && value[0] == '1' && value[1] == '\0';
            }();
            return s_enabled;
        }

        size_t movieSlotPcmBytesPerBlock()
        {
            static const size_t s_bytes = []
            {
                const char *value = std::getenv("PS2X_MOVIE_SLOT_PCM_BPR");
                const long parsed = (value != nullptr) ? std::strtol(value, nullptr, 0) : 0;
                return parsed > 0 ? static_cast<size_t>(parsed) : kMovieAdxPcmBytesPerBlock;
            }();
            return s_bytes;
        }

        // 与宿主解码器共用同一份 ADX 字节：这里只追加到待喂队列。
        void movieSlotQueueAppend(const uint8_t *data, size_t size)
        {
            if (!movieSlotFeedEnabled() || data == nullptr || size == 0u)
            {
                return;
            }
            // 流开头的 ADX 头对槽没用（槽的采样率/系数在分配时就初始化了），只喂块数据。
            // PS2X_MOVIE_SLOT_HEADER=1 时连文件头一起喂，用于验证“是否因为缺头而不解码”。
            static const bool s_skipHeader = []
            {
                const char *value = std::getenv("PS2X_MOVIE_SLOT_HEADER");
                return !(value != nullptr && value[0] == '1' && value[1] == '\0');
            }();
            if (s_skipHeader && g_movieSlotFeed.pending.empty() && plausibleAdxHeader(data, size))
            {
                const size_t dataOffset = ((static_cast<size_t>(data[2]) << 8) | data[3]) + 4u;
                if (dataOffset >= size)
                {
                    return;
                }
                data += dataOffset;
                size -= dataOffset;
            }
            std::lock_guard<std::mutex> lock(g_movieSlotFeed.mutex);
            MovieSlotFeed &st = g_movieSlotFeed;
            st.freshness.store(0u, std::memory_order_relaxed);
            st.pending.insert(st.pending.end(), data, data + size);
            // 已消费的前缀定期压掉，避免队列无限增长。
            if (st.offset > 0x8000u)
            {
                st.pending.erase(st.pending.begin(), st.pending.begin() + st.offset);
                st.offset = 0u;
            }
            if (st.pending.size() > 0x40000u)
            {
                st.pending.erase(st.pending.begin(), st.pending.end() - 0x20000u);
                st.offset = 0u;
            }
        }

        void movieSlotFeedBefore(uint8_t *rdram, PS2Runtime *runtime, uint32_t slot)
        {
            if (FAST_READ32(slot + 0x10u) != 0u)
            {
                return; // 还有可解量，不喂
            }
            std::lock_guard<std::mutex> lock(g_movieSlotFeed.mutex);
            MovieSlotFeed &st = g_movieSlotFeed;
            if (st.offset > st.pending.size())
            {
                st.offset = 0u;
            }
            const size_t avail = st.pending.size() - st.offset;
            if (avail < kMovieAdxBlockBytes)
            {
                return;
            }
            if (st.adxBuf == 0u || st.pcmBuf == 0u)
            {
                const uint32_t adx = runtime->guestMalloc(0x2000u, 64u);
                const uint32_t pcm = runtime->guestMalloc(0x8000u, 64u);
                if (adx == 0u || pcm == 0u)
                {
                    return;
                }
                st.adxBuf = adx;
                st.pcmBuf = pcm;
            }
            size_t blocks = std::min(avail / kMovieAdxBlockBytes, 0x2000u / kMovieAdxBlockBytes);
            if (blocks > 8u)
            {
                blocks = 8u; // 先按每帧一小段试探，观察 guest 自己的节奏
            }
            uint8_t *dst = getMemPtr(rdram, st.adxBuf);
            if (dst == nullptr)
            {
                return;
            }
            std::memcpy(dst, st.pending.data() + st.offset, blocks * kMovieAdxBlockBytes);
            st.offset += blocks * kMovieAdxBlockBytes;
            // 清空 PCM 缓冲：解码后靠“最后一个非零采样”测出实际写入长度。
            uint8_t *pcmdst = getMemPtr(rdram, st.pcmBuf);
            if (pcmdst != nullptr)
            {
                std::memset(pcmdst, 0, 0xC00u);
            }
            st.fedBlocks.fetch_add(blocks);
            FAST_WRITE32(slot + 0x18u, st.adxBuf);
            FAST_WRITE32(slot + 0x1Cu, static_cast<uint32_t>(blocks));
            FAST_WRITE32(slot + 0x20u, st.pcmBuf);
            static std::atomic<uint32_t> s_logs{0u};
            const uint32_t logIndex = s_logs.fetch_add(1u);
            if (logIndex < 8u || (logIndex % 32u) == 0u)
            {
                RUNTIME_LOG("[slot-feed] slot=0x" << std::hex << slot
                                                  << " n=" << std::dec << logIndex
                                                  << " off=" << st.offset
                                                  << " q0=" << static_cast<uint32_t>(st.pending[0u])
                                                  << " blocks=" << std::dec << blocks
                                                  << " queued=" << avail
                                                  << " f0c=0x" << std::hex << FAST_READ32(slot + 0x0Cu)
                                                  << " f14=0x" << FAST_READ32(slot + 0x14u)
                                                  << " adx=0x" << st.adxBuf
                                                  << " head="
                                                  << static_cast<uint32_t>(dst[0]) << ","
                                                  << static_cast<uint32_t>(dst[1]) << ","
                                                  << static_cast<uint32_t>(dst[2]) << ","
                                                  << static_cast<uint32_t>(dst[3])
                                                  << " h12="
                                                  << static_cast<uint32_t>(dst[0x12])
                                                  << "," << static_cast<uint32_t>(dst[0x13])
                                                  << " src="
                                                  << static_cast<uint32_t>(st.pending[st.offset - blocks * kMovieAdxBlockBytes + 0u]) << ","
                                                  << static_cast<uint32_t>(st.pending[st.offset - blocks * kMovieAdxBlockBytes + 1u]) << ","
                                                  << static_cast<uint32_t>(st.pending[st.offset - blocks * kMovieAdxBlockBytes + 2u]) << ","
                                                  << static_cast<uint32_t>(st.pending[st.offset - blocks * kMovieAdxBlockBytes + 3u])
                                                  << " rd=" << FAST_READ32(st.adxBuf)
                                                  << " pcm=0x" << st.pcmBuf
                                                  << std::dec << std::endl);
            }
        }

        void movieSlotDrainAfter(uint8_t *rdram, uint32_t slot, uint32_t blocks)
        {
            const uint32_t pcmAddr = FAST_READ32(slot + 0x20u);
            const uint32_t expect = g_movieSlotFeed.pcmBuf;
            const uint8_t *src = getMemPtr(rdram, pcmAddr);
            // v0 恒为 0，不能用它当块数；改为测量 guest 实际写到缓冲末尾的长度。
            // 缓冲在喂食前已清零，所以最后一个非零 16bit 采样的位置就是写入量。
            size_t written = 0u;
            if (src != nullptr && expect != 0u && pcmAddr == expect)
            {
                const size_t cap = 0xC00u;
                for (size_t i = cap; i >= 2u; i -= 2u)
                {
                    if (src[i - 2u] != 0u || src[i - 1u] != 0u)
                    {
                        written = i;
                        break;
                    }
                }
                if (written != 0u)
                {
                    ps2x::movie_audio::feedPcm(reinterpret_cast<const int16_t *>(src),
                                               written / 4u, 44100u, 2u);
                }
            }
            if (written != 0u)
            {
                g_movieSlotFeed.takenBlocks.fetch_add(static_cast<uint32_t>(written / 64u));
            }
            // 消费掉块数，下一帧重新喂；否则会把同一段重复解一遍。
            FAST_WRITE32(slot + 0x1Cu, 0u);
            static std::atomic<uint32_t> s_logs{0u};
            const uint32_t takeIndex = s_logs.fetch_add(1u);
            if (takeIndex < 8u || (takeIndex % 64u) == 0u)
            {
                RUNTIME_LOG("[slot-take] slot=0x" << std::hex << slot
                                                  << " n=" << std::dec << takeIndex
                                                  << " v0blocks=" << blocks
                                                  << " written=" << written
                                                  << " pcm=0x" << std::hex << pcmAddr
                                                  << std::dec << std::endl);
            }
        }

        // 0x54DA90(slot)：每帧把 [slot+0x10] 重算成“可解块数”。
        // 宿主在调用前补数据、调用后取 PCM；只对影片音频槽生效。
        void movieSlotStepHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x54DA90u);
            const uint32_t slot = freshEntry ? getRegU32(ctx, 4) : 0u;
            const bool ours = freshEntry && slot == kMovieAdxSlotAddr &&
                              g_movieSlotFeed.freshness.load(std::memory_order_relaxed) < 3000u;
            if (ours)
            {
                g_movieSlotFeed.freshness.fetch_add(1u, std::memory_order_relaxed);
                movieSlotFeedBefore(rdram, runtime, slot);
            }
            sub_0054DA90_0x54da90(rdram, ctx, runtime);
            if (ours)
            {
                static std::atomic<uint32_t> s_retLogs{0u};
                static std::atomic<uint32_t> s_pcmNonZero{0u};
                const uint32_t retIndex = s_retLogs.fetch_add(1u);
                if (FAST_READ32(g_movieSlotFeed.pcmBuf) != 0u)
                {
                    s_pcmNonZero.fetch_add(1u);
                }
                if ((retIndex % 64u) == 63u)
                {
                    RUNTIME_LOG("[slot-sum] calls=" << std::dec << (retIndex + 1u)
                                                    << " pcmNonZero=" << s_pcmNonZero.load()
                                                    << " fed=" << g_movieSlotFeed.fedBlocks.load()
                                                    << " taken=" << g_movieSlotFeed.takenBlocks.load()
                                                    << std::endl);
                }
                if (retIndex < 8u)
                {
                    RUNTIME_LOG("[slot-ret] slot=0x" << std::hex << slot
                                                     << " n=" << std::dec << retIndex
                                                     << " v0=0x" << getRegU32(ctx, 2)
                                                     << " f0c=0x" << FAST_READ32(slot + 0x0Cu)
                                                     << " f10=0x" << FAST_READ32(slot + 0x10u)
                                                     << " f14=0x" << FAST_READ32(slot + 0x14u)
                                                     << " f18=0x" << FAST_READ32(slot + 0x18u)
                                                     << " f1c=0x" << FAST_READ32(slot + 0x1Cu)
                                                     << " f24=0x" << FAST_READ32(slot + 0x24u)
                                                     << " p0=0x" << FAST_READ32(g_movieSlotFeed.pcmBuf)
                                                     << " p4=0x" << FAST_READ32(g_movieSlotFeed.pcmBuf + 0x100u)
                                                     << std::dec << std::endl);
                }
                movieSlotDrainAfter(rdram, slot, getRegU32(ctx, 2));
            }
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
                movieSlotQueueAppend(s_window.data() + headerAt, s_window.size() - headerAt);
                return;
            }
            if (s_headerSeen)
            {
                if (movieAudioFromRing())
                {
                    ps2x::movie_audio::feed(0x7Au, s_window.data(), s_window.size());
                }
                movieSlotQueueAppend(s_window.data(), s_window.size());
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
                    movieSlotQueueAppend(s_prefix.data() + i, s_prefix.size() - i);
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
            const bool freshEntry = (ctx->pc == 0x5634D0u);
            const uint32_t ring = freshEntry ? getRegU32(ctx, 4) : 0u;
            const uint32_t mode = freshEntry ? getRegU32(ctx, 5) : 0u;
            const uint32_t desc = freshEntry ? getRegU32(ctx, 6) : 0u;
            const uint32_t len = (desc != 0u) ? FAST_READ32(desc + 4u) : 0u;
            const uint32_t src = (desc != 0u) ? FAST_READ32(desc + 0u) : 0u;
            const bool isAudio = freshEntry && (ring == kMovieAudioRingAddr);

            sub_005634D0_0x5634d0(rdram, ctx, runtime);

            if (freshEntry)
            {
                movieRingProbeRecord(rdram, runtime, ring, kRingOpPublish, static_cast<int>(mode), len);
                if (isAudio && mode == 1u && len != 0u &&
                    (movieAudioFromRing() || movieSlotFeedEnabled()))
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

        // 0x5395B0 是音频流每帧的“解码/输出”步进（入参 a0 = 组+4 的流对象）。
        // 它在本函数末尾按 [流对象+0xFC] 回调把 PCM 缓冲（[流对象+0x100]）交出去。
        // 这里只观察：流对象是否被初始化、回调是否已注册、状态/字节数是否推进。
        void movieStreamOutProbeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool freshEntry = (ctx->pc == 0x5395B0u);
            const uint32_t obj = getRegU32(ctx, 4);

            sub_005395B0_0x5395b0(rdram, ctx, runtime);

            if (!freshEntry)
            {
                return;
            }

            // 实验：宿主扮演 IOP 消费端——每帧若流对象停在状态 0（没人叫它继续），
            // 就调一次 0x538F48 把阶段置回 1，观察 guest 能否持续解块。
            // 只做“取走 + 重新上电”的验证，不出声。PS2X_MOVIE_PCM_DRAIN=1 开启。
            static const bool s_pcmDrain = []
            {
                const char *v = std::getenv("PS2X_MOVIE_PCM_DRAIN");
                return v != nullptr && v[0] == '1' && v[1] == '\0';
            }();
            if (s_pcmDrain && obj >= 0x100000u && obj < 0x2000000u)
            {
                // 宿主“取走”产出：[obj+0x88] 是写位置、[obj+0x8C] 是读位置，容量 0x4000。
                // 写位置到顶后回调 0x538438 无法推进会返回 0，0x539590 把 0 写进 [obj+4] 导致自锁。
                // 取走一整圈时把两个位置同时减去 0x4000（滑动窗口），保持相对差不变。
                const uint32_t produced = FAST_READ32(obj + 0x88u);
                if (produced >= 0x4000u)
                {
                    const uint32_t consumed = FAST_READ32(obj + 0x8Cu);
                    FAST_WRITE32(obj + 0x88u, produced - 0x4000u);
                    FAST_WRITE32(obj + 0x8Cu, consumed >= 0x4000u ? consumed - 0x4000u : 0u);
                    static std::atomic<uint32_t> s_take{0u};
                    const uint32_t tn = s_take.fetch_add(1u);
                    if (tn < 8u || (tn % 128u) == 0u)
                    {
                        RUNTIME_LOG("[drain-take] n=" << std::dec << tn
                                                      << " w=0x" << std::hex << produced
                                                      << " r=0x" << consumed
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
                // 再上电：状态停在 0 时没人叫它继续。
                if (FAST_READ32(obj + 4u) == 0u)
                {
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

            // 调用前后的快照：用来判定“输入被消耗”还是“输出写不进去”。
            const bool snapValid = freshEntry && pc == 0x539460u && obj >= 0x100000u && obj < 0x2000000u;
            uint32_t preR = 0u, preF4 = 0u, preF88 = 0u, preWp = 0u, preAcc = 0u;
            if (snapValid)
            {
                const uint32_t sub = FAST_READ32(obj + 8u);
                preR = (sub >= 0x100000u && sub < 0x2000000u) ? FAST_READ32(sub + 0x10u) : 0u;
                preF4 = FAST_READ32(obj + 4u);
                preF88 = FAST_READ32(obj + 0x88u);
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
            if (n < 24u || (n % 256u) == 0u)
            {
                const bool valid = (obj >= 0x100000u && obj < 0x2000000u);
                const uint32_t sub = valid ? FAST_READ32(obj + 8u) : 0u;
                const uint32_t subBusy = (sub >= 0x100000u && sub < 0x2000000u) ? FAST_READ32(sub + 0xCu) : 0u;
                // 0x5392D8 用 R=[[obj+8]+0x10] 与 +0x50/+0x54/+0x58/+0x70 算 +0x90/+0x94；R=0 时两者都得 0。
                const uint32_t r = (sub >= 0x100000u && sub < 0x2000000u) ? FAST_READ32(sub + 0x10u) : 0u;
                RUNTIME_LOG("[stage] n=" << std::dec << n
                                         << " pc=0x" << std::hex << pc
                                         << " obj=0x" << obj
                                         << " ret=0x" << getRegU32(ctx, 2)
                                         << " f4=0x" << (valid ? FAST_READ32(obj + 4u) : 0u)
                                         << " f98=0x" << (valid ? FAST_READ16(obj + 0x98u) : 0u)
                                         << " sub=0x" << sub
                                         << " sbusy=0x" << subBusy
                                         << " r=0x" << r
                                         << " f90=0x" << (valid ? FAST_READ32(obj + 0x90u) : 0u)
                                         << " f94=0x" << (valid ? FAST_READ32(obj + 0x94u) : 0u)
                                         << " p50=0x" << (valid ? FAST_READ32(obj + 0x50u) : 0u)
                                         << " p54=0x" << (valid ? FAST_READ32(obj + 0x54u) : 0u)
                                         << " p58=0x" << (valid ? FAST_READ32(obj + 0x58u) : 0u)
                                         << " p70=0x" << (valid ? FAST_READ32(obj + 0x70u) : 0u)
                                         << " preR=0x" << preR
                                         << " preF4=0x" << preF4
                                         << " preF88=0x" << preF88
                                         << " preWp=0x" << preWp
                                         << " preAcc=0x" << preAcc
                                         << " wp=0x" << (valid && FAST_READ32(obj + 0x7Cu) >= 0x100000u && FAST_READ32(obj + 0x7Cu) < 0x2000000u ? FAST_READ32(FAST_READ32(obj + 0x7Cu) + 0x1Cu) : 0u)
                                         << " acc=0x" << (valid && FAST_READ32(obj + 0x7Cu) >= 0x100000u && FAST_READ32(obj + 0x7Cu) < 0x2000000u ? FAST_READ32(FAST_READ32(obj + 0x7Cu) + 0x98u) : 0u)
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
            if (n < 24u || (n % 256u) == 0u)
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

        void installMovieAudioRingHooks(PS2Runtime *runtime)
        {
            static std::atomic<bool> s_installed{false};
            bool expected = false;
            if (!s_installed.compare_exchange_strong(expected, true))
            {
                return;
            }
            const bool submitOk = runtime->replaceFunction(0x5632E0u, &movieAudioRingSubmitHook);
            const bool releaseOk = runtime->replaceFunction(0x5636A0u, &movieAudioRingReleaseHook);
            const bool publishOk = runtime->replaceFunction(0x5634D0u, &movieRingPublishHook);
            const bool slotFeedOk = movieSlotFeedEnabled() &&
                                    runtime->replaceFunction(0x54DA90u, &movieSlotStepHook);
            const bool feederOk = (std::getenv("PS2X_MOVIE_FEEDER_PROBE") != nullptr) &&
                                  runtime->replaceFunction(0x567308u, &movieFeederProbeHook);
            const bool sinkProbeOk = (std::getenv("PS2X_MOVIE_SINK_PROBE") != nullptr) &&
                                     runtime->replaceFunction(0x5570E0u, &movieSinkCallProbeHook);
            const bool outcbProbeOk = (std::getenv("PS2X_MOVIE_OUTCB_PROBE") != nullptr) &&
                                      runtime->replaceFunction(0x542110u, &movieOutCallbackProbeHook);
            const bool sdrProbeOk = (std::getenv("PS2X_SDR_PROBE") != nullptr) &&
                                    runtime->replaceFunction(0x513BF0u, &movieSdrProbeHook) &&
                                    runtime->replaceFunction(0x560F78u, &movieSdrProbeHook);
            const bool streamProbeOk = (std::getenv("PS2X_STREAM_PROBE") != nullptr) &&
                                       runtime->replaceFunction(0x542D30u, &movieStreamStateProbeHook) &&
                                       runtime->replaceFunction(0x543B00u, &movieGroupIterProbeHook) &&
                                       runtime->replaceFunction(0x54AAA0u, &movieGroupEntryProbeHook) &&
                                       runtime->replaceFunction(0x5395B0u, &movieStreamOutProbeHook) &&
                                       (runtime->replaceFunction(0x538FF0u, &movieStreamBindProbeHook) |
                                        runtime->replaceFunction(0x538FF8u, &movieStreamBindProbeHook)) &&
                                       runtime->replaceFunction(0x538438u, &movieCursorAdvanceProbeHook) &&
                                       runtime->replaceFunction(0x538408u, &movieBufferQueryProbeHook) &&
                                       runtime->replaceFunction(0x539460u, &movieFrameStageProbeHook) &&
                                       runtime->replaceFunction(0x539978u, &movieFrameStageProbeHook) &&
                                       runtime->replaceFunction(0x538F48u, &movieStreamStateWriteProbeHook) &&
                                       runtime->replaceFunction(0x538F60u, &movieStreamStateWriteProbeHook) &&
                                       runtime->replaceFunction(0x539760u, &movieState2ProbeHook) &&
                                       runtime->replaceFunction(0x539B18u, &movieState2ProbeHook) &&
                                       runtime->replaceFunction(0x543038u, &moviePosUpdateProbeHook);
            RUNTIME_LOG("[ring-hook] audio=0x" << std::hex << kMovieAudioRingAddr
                        << " claim=" << submitOk
                        << " publish=" << publishOk
                        << " rollback=" << releaseOk
                        << " feeder=" << feederOk
                        << " sinkProbe=" << sinkProbeOk
                        << " outcbProbe=" << outcbProbeOk
                        << " sdrProbe=" << sdrProbeOk
                        << " streamProbe=" << streamProbeOk
                        << " slotFeed=" << slotFeedOk
                        << " patch=" << (movieRingPatchEnabled() ? 1 : 0)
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
    static void mpegGuestWrite64(uint8_t *rdram, uint32_t addr, uint64_t value)
    {
        if (uint8_t *p = getMemPtr(rdram, addr))
        {
            *reinterpret_cast<uint32_t *>(p) = static_cast<uint32_t>(value);
            *reinterpret_cast<uint32_t *>(p + 4) = static_cast<uint32_t>(value >> 32);
        }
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
                            << std::endl);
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

                if (currentTickQ32 < presentationTargetQ32)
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
                                        << " q=" << playback.decodedFrames.size()
                                        << " served=" << playback.picturesServed
                                        << " pts=" << nextFrame.pts90k
                                        << std::endl);
                        }
                    }
                    const uint64_t eligibleTick = (presentationTargetQ32 + kPictureClockOne - 1u) >> 32u;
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
