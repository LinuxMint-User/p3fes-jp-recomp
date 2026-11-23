#include "runtime/ps2_audio.h"
#include "runtime/ps2_audio_adx.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_se.h"
#include "ps2_host_backend.h"
#include "ps2_runtime.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    // [audio-probe] 各音频链路的实测量，用来区分：
    //  - SFD/OP 的音频包（guest 自己喂 VAG）
    //  - libsd 的 voice 命令（SE）
    //  - 宿主解码并播放的次数
    // 每 2 秒在有变化时打一行，正常跑不会刷屏。
    struct AudioProbeStats
    {
        std::atomic<uint64_t> vagTransfers{0u};
        std::atomic<uint64_t> vagBytes{0u};
        std::atomic<uint64_t> bufferDecodes{0u};
        std::atomic<uint64_t> sdCommands{0u};
        std::atomic<uint64_t> plays{0u};
        std::atomic<int64_t> lastReportNs{0};
        uint64_t lastVag = 0u;
        uint64_t lastBytes = 0u;
        uint64_t lastBuffer = 0u;
        uint64_t lastCmds = 0u;
        uint64_t lastPlays = 0u;
    };
    AudioProbeStats g_audioProbe;

    // 游戏侧 CRI ADXT 槽位表（0x7E63B0，6 槽 × 0x134）：+0x00 有效位、+0x08 曲号。
    // 全表无有效槽位 = 游戏已停止 BGM。返回是否有活动槽位；activeId 为第一个活动槽的曲号。
    constexpr uint32_t kAdxtSlotBase = 0x7E63B0u;
    constexpr uint32_t kAdxtSlotStride = 0x134u;
    constexpr uint32_t kAdxtSlotCount = 6u;

    bool readAdxtSlots(const uint8_t *rdram, int32_t *activeId, uint32_t *activeSlot)
    {
        if (activeId != nullptr)
            *activeId = -1;
        if (activeSlot != nullptr)
            *activeSlot = 0u;
        if (rdram == nullptr)
            return false;
        for (uint32_t i = 0u; i < kAdxtSlotCount; ++i)
        {
            const uint32_t addr = (kAdxtSlotBase + i * kAdxtSlotStride) & PS2_RAM_MASK;
            if (addr + 0x10u > PS2_RAM_SIZE)
                break;
            int32_t valid = 0;
            std::memcpy(&valid, rdram + addr, sizeof(valid));
            if (valid == 0)
                continue;
            if (activeId != nullptr)
            {
                int16_t id = 0;
                std::memcpy(&id, rdram + addr + 8u, sizeof(id));
                *activeId = id;
            }
            if (activeSlot != nullptr)
                *activeSlot = i;
            return true;
        }
        return false;
    }

    // 停止 API（0x109C70 → 0x54DE20 → 0x534158）把淡出 tick 数写进 ACSSND 句柄 +0xA8
    // （`sw $a1, 0xA8($a0)`）；句柄指针在槽位基址 +0x10。读不到或数值不合理时返回 0。
    uint32_t readAdxtFadeTicks(const uint8_t *rdram, uint32_t slot)
    {
        if (rdram == nullptr || slot >= kAdxtSlotCount)
            return 0u;
        const uint32_t entry = (kAdxtSlotBase + 0x10u + slot * kAdxtSlotStride) & PS2_RAM_MASK;
        if (entry + 4u > PS2_RAM_SIZE)
            return 0u;
        uint32_t handle = 0u;
        std::memcpy(&handle, rdram + entry, sizeof(handle));
        handle &= PS2_RAM_MASK;
        if (handle == 0u || handle + 0xACu > PS2_RAM_SIZE)
            return 0u;
        uint32_t ticks = 0u;
        std::memcpy(&ticks, rdram + handle + 0xA8u, sizeof(ticks));
        return (ticks >= 1u && ticks <= 1000u) ? ticks : 0u;
    }

    void reportAudioProbe()
    {
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        int64_t last = g_audioProbe.lastReportNs.load(std::memory_order_relaxed);
        if (last == 0)
        {
            g_audioProbe.lastReportNs.store(nowNs, std::memory_order_relaxed);
            return;
        }
        if (nowNs - last < 2000000000LL)
            return;
        if (!g_audioProbe.lastReportNs.compare_exchange_strong(last, nowNs))
            return;

        const uint64_t vag = g_audioProbe.vagTransfers.load();
        const uint64_t bytes = g_audioProbe.vagBytes.load();
        const uint64_t buffer = g_audioProbe.bufferDecodes.load();
        const uint64_t cmds = g_audioProbe.sdCommands.load();
        const uint64_t plays = g_audioProbe.plays.load();
        if (vag == g_audioProbe.lastVag && bytes == g_audioProbe.lastBytes &&
            buffer == g_audioProbe.lastBuffer && cmds == g_audioProbe.lastCmds &&
            plays == g_audioProbe.lastPlays)
            return;

        std::fprintf(stderr,
                     "[audio] vag=%llu(+%llu) vagKB=%llu(+%llu) bufDecode=%llu(+%llu) "
                     "sdCmd=%llu(+%llu) plays=%llu(+%llu)\n",
                     (unsigned long long)vag, (unsigned long long)(vag - g_audioProbe.lastVag),
                     (unsigned long long)(bytes >> 10), (unsigned long long)((bytes - g_audioProbe.lastBytes) >> 10),
                     (unsigned long long)buffer, (unsigned long long)(buffer - g_audioProbe.lastBuffer),
                     (unsigned long long)cmds, (unsigned long long)(cmds - g_audioProbe.lastCmds),
                     (unsigned long long)plays, (unsigned long long)(plays - g_audioProbe.lastPlays));
        std::fflush(stderr);
        g_audioProbe.lastVag = vag;
        g_audioProbe.lastBytes = bytes;
        g_audioProbe.lastBuffer = buffer;
        g_audioProbe.lastCmds = cmds;
        g_audioProbe.lastPlays = plays;
    }
}

namespace
{
    std::vector<uint8_t> buildWavFromPcm(const int16_t *pcm, size_t sampleCount, uint32_t sampleRate)
    {
        const uint32_t dataSize = static_cast<uint32_t>(sampleCount * 2);
        const uint32_t fileSize = 36 + dataSize;
        std::vector<uint8_t> wav(8 + fileSize);

        uint8_t *p = wav.data();
        p[0] = 'R';
        p[1] = 'I';
        p[2] = 'F';
        p[3] = 'F';
        p[4] = static_cast<uint8_t>(fileSize);
        p[5] = static_cast<uint8_t>(fileSize >> 8);
        p[6] = static_cast<uint8_t>(fileSize >> 16);
        p[7] = static_cast<uint8_t>(fileSize >> 24);
        p[8] = 'W';
        p[9] = 'A';
        p[10] = 'V';
        p[11] = 'E';
        p[12] = 'f';
        p[13] = 'm';
        p[14] = 't';
        p[15] = ' ';
        p[16] = 16;
        p[17] = 0;
        p[18] = 0;
        p[19] = 0;
        p[20] = 1;
        p[21] = 0;
        p[22] = 1;
        p[23] = 0;
        p[24] = static_cast<uint8_t>(sampleRate);
        p[25] = static_cast<uint8_t>(sampleRate >> 8);
        p[26] = static_cast<uint8_t>(sampleRate >> 16);
        p[27] = static_cast<uint8_t>(sampleRate >> 24);
        const uint32_t byteRate = sampleRate * 2;
        p[28] = static_cast<uint8_t>(byteRate);
        p[29] = static_cast<uint8_t>(byteRate >> 8);
        p[30] = static_cast<uint8_t>(byteRate >> 16);
        p[31] = static_cast<uint8_t>(byteRate >> 24);
        p[32] = 2;
        p[33] = 0;
        p[34] = 16;
        p[35] = 0;
        p[36] = 'd';
        p[37] = 'a';
        p[38] = 't';
        p[39] = 'a';
        p[40] = static_cast<uint8_t>(dataSize);
        p[41] = static_cast<uint8_t>(dataSize >> 8);
        p[42] = static_cast<uint8_t>(dataSize >> 16);
        p[43] = static_cast<uint8_t>(dataSize >> 24);
        std::memcpy(p + 44, pcm, dataSize);
        return wav;
    }
}

namespace ps2_vag
{
    bool decode(const uint8_t *data, uint32_t sizeBytes,
                std::vector<int16_t> &outPcm, uint32_t &outSampleRate);
}

namespace
{
    // PSS/SFD 内嵌 ADX 的实时播放器状态：
    //  - feed()（guest 线程）把 ADX 字节流解成 PCM，写进环形缓冲
    //  - raylib 音频线程回调按真实时间取走，取不够就补零并记 underrun
    // 环形缓冲按 int16 计（立体声时左右交错），1<<20 个样本 ≈ 12 秒。
    struct AdxStream
    {
        static constexpr size_t kRingSamples = 1u << 20;

        AudioStream stream{};
        bool streamReady = false;
        int streamChannels = 0;
        uint32_t sampleRate = 0;

        bool decoderReady = false;
        bool haveStreamId = false;
        uint8_t streamId = 0xFFu;
        bool rejected[256]{};
        ps2_adx::Decoder decoder;
        std::vector<uint8_t> pending;
        std::vector<int16_t> blockL;
        std::vector<int16_t> blockR;

        std::vector<int16_t> ring;
        std::atomic<size_t> readPos{0u};
        std::atomic<size_t> writePos{0u};
        // 置位后回调立即静音并丢弃未播出的 PCM（视频被跳过/流被重置时用）。
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> underruns{0u};
        uint64_t decodedFrames = 0u;
        uint64_t droppedSamples = 0u;
        uint64_t fedBytes = 0u;
        uint64_t reportedBytes = 0u;
        int64_t lastReportNs = 0;

    };

    // BGM：整首 ADX 压缩数据常驻内存，由 raylib 音频回调按需解码（不依赖游戏续读）。
    struct BgmPlayer
    {
        AudioStream stream{};
        bool streamReady = false;
        int streamChannels = 0;
        uint32_t sampleRate = 0;
        uint32_t frames = 0;

        std::mutex mutex; // 保护 data/offset/decoder（加载与回调并发）
        std::vector<uint8_t> data;
        size_t offset = 0u;
        bool ready = false;
        ps2_adx::Decoder decoder;
        int16_t blockL[32]{};
        int16_t blockR[32]{};

        // 回调请求的帧数不一定是一整块（32 帧）的整数倍，半块留到下次，不能丢。
        int16_t carry[64]{};
        size_t carrySize = 0u;
        size_t carryPos = 0u;

        std::atomic<uint64_t> underruns{0u};
        std::atomic<uint64_t> loops{0u};
        std::string key;
        uint64_t fileOffset = 0u;

        // 停止时的淡出：游戏侧每个 tick 线性推进音量参数，10 tick 走完。
        std::atomic<uint32_t> fadeTotalFrames{0u};
        std::atomic<uint32_t> fadeLeftFrames{0u};
    };

    AdxStream *g_movieStream = nullptr;
    BgmPlayer *g_bgmPlayer = nullptr;
    PS2AudioBackend *g_audioBackendInstance = nullptr;

    // SE（按键音效）：音序器与 voice 都在 PS2SeEngine 里，这里只负责一条
    // 48kHz 立体声 raylib 输出流和惰性载入 COMSE。
    PS2SeEngine *g_seEngine = nullptr;
    AudioStream g_seStream{};
    bool g_seStreamReady = false;

    void seAudioCallback(void *bufferData, unsigned int frames)
    {
        if (g_seEngine != nullptr)
        {
            g_seEngine->render(static_cast<int16_t *>(bufferData), frames);
            return;
        }
        if (bufferData != nullptr)
            std::memset(bufferData, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
    }

    // 首次触发时建立单条 SE 输出流；失败时不重试（避免每个按键都刷日志）。
    bool ensureSeOutputStream()
    {
        if (g_seStreamReady)
            return true;
        if (!IsAudioDeviceReady())
            return false;
        g_seStream = LoadAudioStream(PS2SeEngine::kSampleRate, 16u, 2u);
        if (!IsAudioStreamValid(g_seStream))
        {
            std::fprintf(stderr, "[se:warn] LoadAudioStream 失败，SE 禁用\n");
            std::fflush(stderr);
            return false;
        }
        SetAudioStreamCallback(g_seStream, seAudioCallback);
        SetAudioStreamVolume(g_seStream, 0.9f);
        PlayAudioStream(g_seStream);
        g_seStreamReady = true;
        return true;
    }

    // 在 cdRoot/hostRoot 下按现有资源约定找 COMSE 三件套。
    // 找不到时只警告一次并返回 false（调用方据此禁用 SE）。
    bool loadSeComse(PS2SeEngine &engine)
    {
        const PS2Runtime::IoPaths &io = PS2Runtime::getIoPaths();
        std::error_code ec;
        std::filesystem::path roots[3];
        roots[0] = io.cdRoot;
        roots[1] = io.hostRoot;
        // 本地开发布局：work/game 的兄弟目录 assets/data/SOUND/SPU。
        if (!io.cdRoot.empty())
            roots[2] = io.cdRoot.parent_path() / "assets";

        const char *subs[2] = {"data/SOUND/SPU", "SOUND/SPU"};
        for (const auto &root : roots)
        {
            if (root.empty())
                continue;
            for (const char *sub : subs)
            {
                const std::filesystem::path base = root / sub;
                if (!std::filesystem::exists(base / "COMSE.HD", ec))
                    continue;
                const std::string hd = (base / "COMSE.HD").string();
                const std::string bd = (base / "COMSE.BD").string();
                const std::string sq = (base / "COMSE.SQ").string();
                if (engine.loadBank(0u, hd.c_str(), bd.c_str(), sq.c_str()))
                {
                    std::fprintf(stderr, "[se:bank] COMSE 载入自 %s\n", base.string().c_str());
                    std::fflush(stderr);
                    return true;
                }
            }
        }

        std::fprintf(stderr, "[se:warn] 找不到 COMSE.HD（cdRoot=%s），SE 禁用\n",
                     io.cdRoot.string().c_str());
        std::fflush(stderr);
        return false;
    }

    void adxAudioCallbackImpl(AdxStream *s, void *bufferData, unsigned int frames)
    {
        int16_t *out = static_cast<int16_t *>(bufferData);
        if (!s || !out)
            return;

        const size_t channels = static_cast<size_t>(s->streamChannels > 0 ? s->streamChannels : 2);
        const size_t need = static_cast<size_t>(frames) * channels;
        if (s->stop.load(std::memory_order_acquire))
        {
            std::memset(out, 0, need * sizeof(int16_t));
            // 丢弃已解码但还没播出的 PCM。readPos 只有音频回调线程会写，这里不会与生产者竞争。
            s->readPos.store(s->writePos.load(std::memory_order_acquire), std::memory_order_release);
            return;
        }
        const size_t read = s->readPos.load(std::memory_order_relaxed);
        const size_t write = s->writePos.load(std::memory_order_acquire);
        size_t avail = write - read;
        if (avail > need)
            avail = need;

        if (avail != 0u)
        {
            const size_t ringSize = s->ring.size();
            size_t pos = read % ringSize;
            size_t first = std::min(avail, ringSize - pos);
            std::memcpy(out, s->ring.data() + pos, first * sizeof(int16_t));
            if (first < avail)
                std::memcpy(out + first, s->ring.data(), (avail - first) * sizeof(int16_t));
            s->readPos.store(read + avail, std::memory_order_release);
        }
        if (avail < need)
        {
            std::memset(out + avail, 0, (need - avail) * sizeof(int16_t));
            s->underruns.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    void movieAdxAudioCallback(void *bufferData, unsigned int frames)
    {
        adxAudioCallbackImpl(g_movieStream, bufferData, frames);
    }

    // 停掉 BGM 输出。调用方不能持有 b.mutex（m_mutex 可以持有）。
    bool stopBgmPlayer(BgmPlayer &b)
    {
        bool wasPlaying = false;
        {
            std::lock_guard<std::mutex> bl(b.mutex);
            wasPlaying = b.ready;
            b.ready = false;
            b.carrySize = 0u;
            b.carryPos = 0u;
            b.fadeLeftFrames.store(0u, std::memory_order_relaxed);
            b.fadeTotalFrames.store(0u, std::memory_order_relaxed);
        }
        if (wasPlaying && b.streamReady && IsAudioDeviceReady())
            StopAudioStream(b.stream);
        return wasPlaying;
    }

    // 停止时的淡出：游戏侧在停止 API（0x109C70 → 0x54DE20 → 0x534158）里把 tick 数
    // 写进 ACSSND 句柄 +0xA8（`sw $a1, 0xA8($a0)`），ACSSND 每个 tick 线性推进音量参数、
    // 走完归零（0x533B60/0x535088/0x532700/0x532800）。
    // 实测该停止点的过渡态（+0x1c = 0x201）持续 333ms ≈ 10 tick，与录音里标题→logo
    // 的可听衰减 ~0.35s 吻合，故一个 tick 按 33ms 折算；tick 数在停止时从 +0xA8 动态读取，
    // 读不到才回退 10。
    constexpr uint32_t kFadeTickMs = 33u;
    constexpr uint32_t kFadeTicksDefault = 10u;

    void startBgmFade(BgmPlayer &b, uint32_t ticks)
    {
        const uint32_t rate = b.sampleRate != 0u ? b.sampleRate : 24000u;
        const uint32_t frames = rate * ticks * kFadeTickMs / 1000u;
        if (frames == 0u)
            return;
        b.fadeTotalFrames.store(frames, std::memory_order_relaxed);
        b.fadeLeftFrames.store(frames, std::memory_order_relaxed);
    }

    // 直接在音频线程里按需解码；拿不到锁或没准备好就补零，不阻塞混音。
    void bgmAdxAudioCallback(void *bufferData, unsigned int frames)
    {
        BgmPlayer *p = g_bgmPlayer;
        int16_t *out = static_cast<int16_t *>(bufferData);
        if (!p || !out)
            return;

        const size_t channels = p->streamChannels == 1 ? 1u : 2u;
        const size_t need = static_cast<size_t>(frames) * channels;
        std::unique_lock<std::mutex> lock(p->mutex, std::try_to_lock);
        if (!lock.owns_lock() || !p->ready || p->data.empty())
        {
            std::memset(out, 0, need * sizeof(int16_t));
            ++p->underruns;
            return;
        }

        const size_t frameBytes = 18u * channels;
        const size_t blockSamples = 32u * channels;
        size_t written = 0u;

        // 1) 先把上次剩的半块吐出去
        while (written < need && p->carryPos < p->carrySize)
            out[written++] = p->carry[p->carryPos++];
        if (p->carryPos >= p->carrySize)
            p->carryPos = p->carrySize = 0u;

        // 2) 整块解到输出缓冲
        while (written + blockSamples <= need)
        {
            if (p->offset + frameBytes > p->data.size())
            {
                if (p->data.size() < frameBytes)
                    break;
                p->offset = 0u;
                p->decoder.reset();
                ++p->loops;
            }
            const uint8_t *src = p->data.data() + p->offset;
            p->decoder.decodeBlock(src, 0u, p->blockL);
            if (channels == 2u)
                p->decoder.decodeBlock(src + 18u, 1u, p->blockR);
            p->offset += frameBytes;
            for (size_t i = 0u; i < 32u; ++i)
            {
                out[written++] = p->blockL[i];
                if (channels == 2u)
                    out[written++] = p->blockR[i];
            }
        }

        // 3) 不足一块：整块解进 carry，吐出这次需要的部分，剩下的留给下次
        if (written < need)
        {
            if (p->offset + frameBytes > p->data.size() && p->data.size() >= frameBytes)
            {
                p->offset = 0u;
                p->decoder.reset();
                ++p->loops;
            }
            if (p->offset + frameBytes <= p->data.size())
            {
                const uint8_t *src = p->data.data() + p->offset;
                p->decoder.decodeBlock(src, 0u, p->blockL);
                if (channels == 2u)
                    p->decoder.decodeBlock(src + 18u, 1u, p->blockR);
                p->offset += frameBytes;

                size_t n = 0u;
                for (size_t i = 0u; i < 32u; ++i)
                {
                    p->carry[n++] = p->blockL[i];
                    if (channels == 2u)
                        p->carry[n++] = p->blockR[i];
                }
                p->carrySize = n;
                p->carryPos = 0u;
                while (written < need && p->carryPos < p->carrySize)
                    out[written++] = p->carry[p->carryPos++];
                if (p->carryPos >= p->carrySize)
                    p->carryPos = p->carrySize = 0u;
            }
        }

        if (written < need)
        {
            std::memset(out + written, 0, (need - written) * sizeof(int16_t));
            ++p->underruns;
        }

        // 淡出：按剩余帧数逐帧线性衰减，归零后静音并释放（ready=false）。
        const uint32_t fadeLeft = p->fadeLeftFrames.load(std::memory_order_relaxed);
        if (fadeLeft != 0u)
        {
            const uint32_t fadeTotal = p->fadeTotalFrames.load(std::memory_order_relaxed);
            const size_t frameCount = need / channels;
            uint32_t remain = fadeLeft;
            for (size_t f = 0u; f < frameCount && remain != 0u; ++f, --remain)
            {
                const float gain = fadeTotal != 0u
                                       ? static_cast<float>(remain) / static_cast<float>(fadeTotal)
                                       : 0.0f;
                for (size_t c = 0u; c < channels; ++c)
                {
                    const size_t idx = f * channels + c;
                    out[idx] = static_cast<int16_t>(static_cast<float>(out[idx]) * gain);
                }
            }
            p->fadeLeftFrames.store(remain, std::memory_order_relaxed);
            if (remain == 0u)
            {
                std::memset(out, 0, need * sizeof(int16_t));
                p->ready = false;
                p->carrySize = 0u;
                p->carryPos = 0u;
            }
        }
    }

    // 按 ADX 头的采样率/声道建立（或重建）raylib 输出流。调用方需持有音频锁。
    bool ensureAdxOutputStream(AdxStream &m, const ps2_adx::Info &info, const char *tag,
                               void (*callback)(void *, unsigned int))
    {
        if (m.streamReady && m.streamChannels == static_cast<int>(info.channels) &&
            m.sampleRate == info.sampleRate)
        {
            return true;
        }
        if (m.streamReady)
        {
            StopAudioStream(m.stream);
            UnloadAudioStream(m.stream);
            m.streamReady = false;
        }
        m.stream = LoadAudioStream(info.sampleRate, 16u, info.channels);
        if (!IsAudioStreamValid(m.stream))
        {
            std::fprintf(stderr, "[%s] InitAudioStream failed rate=%u ch=%u\n",
                         tag, info.sampleRate, info.channels);
            std::fflush(stderr);
            return false;
        }
        m.streamChannels = static_cast<int>(info.channels);
        m.sampleRate = info.sampleRate;
        m.readPos.store(0u, std::memory_order_relaxed);
        m.writePos.store(0u, std::memory_order_relaxed);
        SetAudioStreamCallback(m.stream, callback);
        SetAudioStreamVolume(m.stream, 0.9f);
        PlayAudioStream(m.stream);
        m.streamReady = true;
        return true;
    }

    // 把 pending 里完整的 18/36 字节块解成 PCM 写入环形缓冲。调用方需持有音频锁。
    void decodePendingAdx(AdxStream &m)
    {
        const uint32_t channels = m.decoder.info().channels;
        const size_t frameBytes = 18u * static_cast<size_t>(channels);
        size_t consumed = 0u;
        while (m.pending.size() - consumed >= frameBytes)
        {
            const uint8_t *p = m.pending.data() + consumed;
            m.decoder.decodeBlock(p, 0u, m.blockL.data());
            if (channels == 2u)
                m.decoder.decodeBlock(p + 18u, 1u, m.blockR.data());
            consumed += frameBytes;

            const size_t samplesPerBlock = 32u * channels;
            size_t w = m.writePos.load(std::memory_order_relaxed);
            const size_t r = m.readPos.load(std::memory_order_acquire);
            const size_t room = m.ring.size() - (w - r);
            const size_t n = std::min(samplesPerBlock, room);
            for (size_t i = 0u; i < 32u && i * channels < n; ++i)
            {
                m.ring[(w + i * channels) % m.ring.size()] = m.blockL[i];
                if (channels == 2u && i * channels + 1u < n)
                    m.ring[(w + i * channels + 1u) % m.ring.size()] = m.blockR[i];
            }
            w += n;
            m.writePos.store(w, std::memory_order_release);
            if (n < samplesPerBlock)
                m.droppedSamples += samplesPerBlock - n;
            m.decodedFrames += 32u;
        }
        if (consumed != 0u)
            m.pending.erase(m.pending.begin(), m.pending.begin() + consumed);
    }

    void reportAdxStream(AdxStream &m, const char *tag)
    {
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        if (m.lastReportNs == 0)
        {
            m.lastReportNs = nowNs;
            return;
        }
        if (nowNs - m.lastReportNs < 2000000000LL)
            return;
        const size_t w = m.writePos.load(std::memory_order_relaxed);
        const size_t r = m.readPos.load(std::memory_order_acquire);
        const int channels = m.streamChannels > 0 ? m.streamChannels : 2;
        m.lastReportNs = nowNs;
        m.reportedBytes = m.fedBytes;
        std::fprintf(stderr,
                     "[%s] bytes=%llu frames=%llu queuedMs=%.1f underruns=%llu dropped=%llu\n",
                     tag, (unsigned long long)m.fedBytes, (unsigned long long)m.decodedFrames,
                     static_cast<double>(w - r) / (static_cast<double>(m.sampleRate) *
                                                   static_cast<double>(channels)) * 1000.0,
                     (unsigned long long)m.underruns.load(), (unsigned long long)m.droppedSamples);
        std::fflush(stderr);
    }

}

struct PS2AudioBackend::Impl
{
    struct TrackedSound
    {
        Sound snd;
        uint32_t sampleKey;
    };
    std::vector<TrackedSound> activeSounds;
    AdxStream movie;
    BgmPlayer bgm;
    // SE：宿主侧音效引擎（SIF 0x90F0 触发），首次触发时才载入 COMSE。
    PS2SeEngine se;
    bool seLoadTried = false;
    bool seReady = false;
    bool seEntryWarned = false;
    // 从任意带 rdram 的调用里记下来，供 [bgm:slot] 探针读取 EE 内存中的 CRI ADXT 槽位。
    const uint8_t *rdram = nullptr;
    // 宿主侧 BGM 与游戏侧 ADXT 槽位的绑定（只在 EE 线程读写）。
    int32_t bgmSlotId = -1;
    bool bgmSlotSeen = false;
    // 最近一次看到有效 BGM 的槽位号：停止时用它找 ACSSND 句柄读淡出 tick 数。
    uint32_t bgmSlotIndex = 0u;
};

PS2AudioBackend::PS2AudioBackend() : m_impl(std::make_unique<Impl>())
{
    AdxStream &movie = m_impl->movie;
    movie.ring.assign(AdxStream::kRingSamples, 0);
    movie.blockL.resize(32);
    movie.blockR.resize(32);
    movie.pending.reserve(8192);
    g_movieStream = &movie;
    g_bgmPlayer = &m_impl->bgm;
    g_audioBackendInstance = this;
    g_seEngine = &m_impl->se;
}

PS2AudioBackend::~PS2AudioBackend()
{
    if (m_impl)
        stopAll();
#if !defined(PLATFORM_VITA)
    if (m_impl)
    {
        if (m_impl->movie.streamReady && IsAudioDeviceReady())
        {
            StopAudioStream(m_impl->movie.stream);
            UnloadAudioStream(m_impl->movie.stream);
        }
        m_impl->movie.streamReady = false;

        if (m_impl->bgm.streamReady && IsAudioDeviceReady())
        {
            StopAudioStream(m_impl->bgm.stream);
            UnloadAudioStream(m_impl->bgm.stream);
        }
        m_impl->bgm.streamReady = false;

        // SE 回调读 g_seEngine，必须先停流再置空。
        if (g_seStreamReady)
        {
            if (IsAudioDeviceReady())
            {
                StopAudioStream(g_seStream);
                UnloadAudioStream(g_seStream);
            }
            g_seStreamReady = false;
        }
    }
    g_movieStream = nullptr;
    g_bgmPlayer = nullptr;
    g_audioBackendInstance = nullptr;
    g_seEngine = nullptr;
#endif
}

void PS2AudioBackend::attachMemory(const uint8_t *rdram)
{
    if (rdram != nullptr)
        m_impl->rdram = rdram;
}

void PS2AudioBackend::onVagTransfer(const uint8_t *rdram, uint32_t srcAddr, uint32_t sizeBytes)
{
    if (!rdram || sizeBytes < 48)
        return;

    m_impl->rdram = rdram;
    const uint32_t physAddr = srcAddr & PS2_RAM_MASK;
    if (physAddr + sizeBytes > PS2_RAM_SIZE)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(rdram + physAddr, sizeBytes, pcm, sampleRate))
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = std::move(sample);
    m_mostRecentSampleKey = physAddr;
    ++g_audioProbe.vagTransfers;
    g_audioProbe.vagBytes += sizeBytes;
    reportAudioProbe();
}

void PS2AudioBackend::onVagTransferFromBuffer(const uint8_t *data, uint32_t sizeBytes, uint32_t keyAddr)
{
    if (!data || sizeBytes < 48)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(data, sizeBytes, pcm, sampleRate))
        return;

    const uint32_t physAddr = keyAddr & PS2_RAM_MASK;
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = sample;
    m_mostRecentSampleKey = physAddr;
    m_loadOrderSamples.push_back(std::move(sample));
    m_loadOrderSampleKeys.push_back(physAddr);
    constexpr size_t kMaxLoadOrderSamples = 32;
    if (m_loadOrderSamples.size() > kMaxLoadOrderSamples)
    {
        m_loadOrderSamples.erase(m_loadOrderSamples.begin());
        m_loadOrderSampleKeys.erase(m_loadOrderSampleKeys.begin());
    }
    ++g_audioProbe.bufferDecodes;
    reportAudioProbe();
}

namespace
{
    constexpr uint32_t LIBSD_CMD_SET_VOICE = 0x8010u;
}

void PS2AudioBackend::onSoundCommand(uint32_t sid, uint32_t rpcNum,
                                     const uint8_t *sendBuf, uint32_t sendSize,
                                     uint8_t *recvBuf, uint32_t recvSize)
{
    if (sid != 0x80000701u)
        return;

    ++g_audioProbe.sdCommands;

    // [audio-probe] libsd 到底在调哪些函数号（每个号打印前 4 次，带前 4 个参数）。
    // 用来找真正的 voice transfer / keyon / 音量控制，现有实现只认 0x8010。
    {
        static std::mutex s_fnMutex;
        static std::unordered_map<uint32_t, uint32_t> s_fnCalls;
        static std::unordered_map<uint32_t, uint32_t> s_fnWindow;
        static int64_t s_lastReportNs = 0;
        std::lock_guard<std::mutex> lock(s_fnMutex);

        // 每 2 秒汇总一次函数号调用次数，避免只看得到"前 4 次"。
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        if (s_lastReportNs == 0)
        {
            s_lastReportNs = nowNs;
        }
        else if (nowNs - s_lastReportNs >= 2000000000LL)
        {
            s_lastReportNs = nowNs;
            std::fprintf(stderr, "[libsd:sum]");
            for (const auto &entry : s_fnWindow)
            {
                if (entry.second != 0u)
                    std::fprintf(stderr, " %04x:%u", entry.first, entry.second);
            }
            std::fprintf(stderr, "\n");
            std::fflush(stderr);
            s_fnWindow.clear();
        }
        ++s_fnWindow[rpcNum];

        uint32_t &calls = s_fnCalls[rpcNum];
        if (calls < 4u)
        {
            uint32_t args[4] = {0u, 0u, 0u, 0u};
            if (sendBuf != nullptr && sendSize != 0u)
            {
                const size_t bytes = sendSize < sizeof(args) ? sendSize : sizeof(args);
                std::memcpy(args, sendBuf, bytes);
            }
            std::fprintf(stderr,
                         "[libsd] fn=0x%04x n=%u send=%u recv=%u a=[%08x %08x %08x %08x]\n",
                         rpcNum, calls, sendSize, recvSize,
                         args[0], args[1], args[2], args[3]);
            std::fflush(stderr);
        }
        ++calls;
    }

    // [se:op]/[se:pkt] 阶段 0 探针：定位 SE 触发命令。
    //  - 每秒打印一次 word1 直方图，看调用节律；
    //  - 首字(word0)非 0 的包全量打印；BGM 流那类首字恒为 0，正好过滤掉。
    // 在 episode 界面按按钮：按键产生的命令会以 [se:pkt] 逐条出现。
    if (rpcNum == 0x90F0u && sendBuf != nullptr && sendSize >= 24u)
    {
        static std::mutex s_seMutex;
        static std::unordered_map<uint32_t, uint32_t> s_seOpWindow;
        static uint32_t s_sePktLines = 0u;
        static int64_t s_seReportNs = 0;
        static int64_t s_seT0Ns = 0;
        std::lock_guard<std::mutex> lock(s_seMutex);

        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        if (s_seReportNs == 0)
        {
            s_seReportNs = nowNs;
        }
        else if (nowNs - s_seReportNs >= 1000000000LL)
        {
            s_seReportNs = nowNs;
            std::fprintf(stderr, "[se:op]");
            for (const auto &entry : s_seOpWindow)
            {
                if (entry.second != 0u)
                    std::fprintf(stderr, " %x:%u", entry.first, entry.second);
            }
            std::fprintf(stderr, "\n");
            std::fflush(stderr);
            s_seOpWindow.clear();
        }

        if (s_seT0Ns == 0)
            s_seT0Ns = nowNs;

        uint32_t op = 0u;
        std::memcpy(&op, sendBuf + 4u, sizeof(op));
        ++s_seOpWindow[op];

        // 首字非 0 的包全量打印（BGM 流那类首字恒为 0）。按键产生的 SE 命令属于这一类，
        // 每条都带时间戳，方便按"按了几次 → 出现几条"来对应。
        uint32_t w0 = 0u;
        std::memcpy(&w0, sendBuf, sizeof(w0));
        if (w0 != 0u && s_sePktLines < 300u)
        {
            ++s_sePktLines;
            const double t = static_cast<double>(nowNs - s_seT0Ns) / 1e9;
            std::fprintf(stderr, "[se:pkt] t=%.2f w0=0x%x send=%u w=", t, w0, sendSize);
            for (uint32_t w = 0u; w + 4u <= sendSize && w < 64u; w += 4u)
            {
                uint32_t v = 0u;
                std::memcpy(&v, sendBuf + w, sizeof(v));
                std::fprintf(stderr, " %08x", v);
            }
            std::fprintf(stderr, "\n");
            std::fflush(stderr);
        }
    }

    // [se:play] SE 触发命令：64 字节命令包按 u32 排列，
    // w0>>24 == 4 && w1 == 2 && w3 == 0 表示播放一条 SE（sksesq 0xcfc）：
    // w2 = entry 句柄、w4 = 类型（0x0A）、w5 = seq、w6 = track，w7 不参与。
    // w1==2 && w3==2 是停止/释放，w1==3 && w3==1 是查询，本阶段都忽略。
    if (rpcNum == 0x90F0u && sendBuf != nullptr && sendSize >= 32u)
    {
        // 包是 64 字节（16 字），实际只有前 8 字有效。
        uint32_t w[8] = {};
        const size_t words = std::min<size_t>(sendSize / 4u, 8u);
        std::memcpy(w, sendBuf, words * sizeof(uint32_t));
        if ((w[0] >> 24) == 4u && w[1] == 2u && w[3] == 0u)
        {
            const uint32_t entry = w[2];
            const uint32_t seq = w[5] & 0xFFu;
            const uint32_t track = w[6] & 0xFFu;
#if !defined(PLATFORM_VITA)
            if (entry != 0u)
            {
                // 本阶段只做了 COMSE；其它槽位先忽略并只警告一次。
                if (!m_impl->seEntryWarned)
                {
                    m_impl->seEntryWarned = true;
                    std::fprintf(stderr, "[se:warn] entry=%u 暂不支持（只载入 COMSE）\n", entry);
                    std::fflush(stderr);
                }
            }
            else
            {
                if (!m_impl->seLoadTried)
                {
                    m_impl->seLoadTried = true;
                    m_impl->seReady = loadSeComse(m_impl->se);
                }
                if (m_impl->seReady && ensureSeOutputStream())
                {
                    m_impl->se.play(entry, seq, track);
                }
            }
#endif
            std::fprintf(stderr, "[se:play] entry=%u seq=%u track=%u\n", entry, seq, track);
            std::fflush(stderr);
        }
    }

    // BGM 的真实状态看游戏侧 CRI ADXT 槽位表（0x7E63B0，6 槽 × 0x134）：
    // 有效位清零 = 游戏已停掉 BGM（离开标题进 logo、进 OP 等）；
    // 有效但曲号变了 = 游戏切了曲，上一首已停。
    // 宿主侧按槽位状态启停，而不是去猜 0x90F0 的“流结束”包。
    if (rpcNum == 0x90F0u && m_impl->rdram != nullptr)
    {
        int32_t activeId = -1;
        uint32_t activeSlot = 0u;
        const bool anyActive = readAdxtSlots(m_impl->rdram, &activeId, &activeSlot);
        if (anyActive)
        {
            m_impl->bgmSlotIndex = activeSlot;
            if (!m_impl->bgmSlotSeen)
            {
                // 首次看到有效槽位：把它当作当前曲绑定（start 早于槽位写入时走这里）。
                m_impl->bgmSlotSeen = true;
                m_impl->bgmSlotId = activeId;
            }
            else if (activeId != m_impl->bgmSlotId)
            {
                std::fprintf(stderr, "[bgm:adx] stop (adxt track %d -> %d)\n",
                             m_impl->bgmSlotId, activeId);
                std::fflush(stderr);
                m_impl->bgmSlotId = activeId;
                stopBgmAdx();
            }
        }
        else if (m_impl->bgmSlotSeen)
        {
            m_impl->bgmSlotSeen = false;
            m_impl->bgmSlotId = -1;
            std::fprintf(stderr, "[bgm:adx] stop (adxt slot cleared)\n");
            std::fflush(stderr);
            stopBgmAdx();
        }

        // [bgm:slot] / [bgm:work] 槽位与 ADXT 工作区整块差分（默认关闭，
        // 设 PS2X_BGM_PROBE=1 打开），用于排查停止请求字段与过渡态。
        if (std::getenv("PS2X_BGM_PROBE") != nullptr)
        {
            static uint8_t s_last[kAdxtSlotCount][kAdxtSlotStride];
            static bool s_have[kAdxtSlotCount] = {};
            static int64_t s_t0Ns = 0;
            static uint32_t s_lines = 0u;
            const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
            if (s_t0Ns == 0)
                s_t0Ns = nowNs;
            const double t = static_cast<double>(nowNs - s_t0Ns) / 1e9;
            for (uint32_t i = 0u; i < kAdxtSlotCount; ++i)
            {
                const uint32_t addr = (kAdxtSlotBase + i * kAdxtSlotStride) & PS2_RAM_MASK;
                if (addr + kAdxtSlotStride > PS2_RAM_SIZE)
                    break;
                const uint8_t *s = m_impl->rdram + addr;
                char line[512];
                int used = 0;
                line[0] = '\0';
                for (uint32_t off = 0u; off < kAdxtSlotStride; off += 4u)
                {
                    uint32_t v = 0u;
                    uint32_t old = 0u;
                    std::memcpy(&v, s + off, sizeof(v));
                    std::memcpy(&old, s_last[i] + off, sizeof(old));
                    if (s_have[i] && v == old)
                        continue;
                    used += std::snprintf(line + used, sizeof(line) - static_cast<size_t>(used),
                                          " +%02x:%08x->%08x", off, old, v);
                    if (static_cast<size_t>(used) + 40u >= sizeof(line))
                        break;
                }
                if (used != 0 && s_lines < 4000u)
                {
                    ++s_lines;
                    std::fprintf(stderr, "[bgm:slot] t=%.3f s%u%s\n", t, i, line);
                    std::fflush(stderr);
                }
                std::memcpy(s_last[i], s, kAdxtSlotStride);
                s_have[i] = true;
            }

            // ADXT 工作区（槽位 +0x10 的句柄）同样做字级差分：状态机若在淡出期间
            // 停在中间态（如 0x201），这里能带时间戳看到它出现和持续多久。
            uint32_t handle = 0u;
            std::memcpy(&handle, m_impl->rdram + (kAdxtSlotBase & PS2_RAM_MASK) + 0x10u, sizeof(handle));
            static uint32_t s_handle = 0u;
            static uint8_t s_wlast[0x100];
            static bool s_whave = false;
            if (handle != 0u)
            {
                const uint32_t waddr = handle & PS2_RAM_MASK;
                if (waddr + 0x100u <= PS2_RAM_SIZE)
                {
                    if (handle != s_handle)
                    {
                        s_handle = handle;
                        s_whave = false;
                    }
                    const uint8_t *w = m_impl->rdram + waddr;
                    char line[512];
                    int used = 0;
                    line[0] = '\0';
                    for (uint32_t off = 0u; off < 0x100u; off += 4u)
                    {
                        uint32_t v = 0u;
                        uint32_t old = 0u;
                        std::memcpy(&v, w + off, sizeof(v));
                        std::memcpy(&old, s_wlast + off, sizeof(old));
                        if (s_whave && v == old)
                            continue;
                        used += std::snprintf(line + used, sizeof(line) - static_cast<size_t>(used),
                                              " +%02x:%08x->%08x", off, old, v);
                        if (static_cast<size_t>(used) + 40u >= sizeof(line))
                            break;
                    }
                    if (used != 0 && s_lines < 4000u)
                    {
                        ++s_lines;
                        std::fprintf(stderr, "[bgm:work] t=%.3f h=%08x%s\n", t, handle, line);
                        std::fflush(stderr);
                    }
                    std::memcpy(s_wlast, w, 0x100u);
                    s_whave = true;
                }
            }
        }
    }

    if ((rpcNum == LIBSD_CMD_SET_VOICE || (rpcNum & 0xFF00u) == 0x8100u) &&
        sendBuf && sendSize >= 20)
    {
        uint32_t sampleAddr = 0;
        uint32_t voiceIndex = 0xFFFFFFFFu;
        for (int vo = 4; vo >= 0 && voiceIndex == 0xFFFFFFFFu; vo -= 4)
        {
            if (vo < static_cast<int>(sendSize))
            {
                uint32_t v = 0;
                std::memcpy(&v, sendBuf + vo, sizeof(v));
                if (v < 24u)
                    voiceIndex = v;
            }
        }

        constexpr uint32_t kMinPlausibleAddr = 0x1000u;
        for (int off = 12; off <= 24 && sampleAddr == 0; off += 4)
        {
            if (sendSize >= static_cast<uint32_t>(off + 4))
            {
                uint32_t cand = 0;
                std::memcpy(&cand, sendBuf + off, sizeof(cand));
                if (cand >= kMinPlausibleAddr && (cand <= PS2_RAM_MASK || (cand & ~PS2_RAM_MASK) == 0))
                    sampleAddr = cand;
            }
        }
        if (sampleAddr == 0)
            sampleAddr = m_mostRecentSampleKey;

        float pitch = 1.0f;
        if (sendSize >= 12)
        {
            uint16_t pitchHalf = 0;
            std::memcpy(&pitchHalf, sendBuf + 8, sizeof(pitchHalf));
            if (pitchHalf != 0)
                pitch = 4096.0f / static_cast<float>(pitchHalf);
        }
        play(sampleAddr, pitch, 1.0f, voiceIndex);
    }
    reportAudioProbe();
}

void PS2AudioBackend::play(uint32_t sampleAddr, float pitch, float volume, uint32_t voiceIndex)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample *sampleToPlay = nullptr;
    uint32_t sampleKey = 0;

    auto it = m_sampleBank.find(sampleAddr & PS2_RAM_MASK);
    if (it != m_sampleBank.end())
    {
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    else if (voiceIndex != 0xFFFFFFFFu &&
             voiceIndex < m_loadOrderSamples.size() &&
             voiceIndex < m_loadOrderSampleKeys.size())
    {
        sampleToPlay = &m_loadOrderSamples[voiceIndex];
        sampleKey = m_loadOrderSampleKeys[voiceIndex];
    }
    else
    {
        it = m_sampleBank.find(m_mostRecentSampleKey);
        if (it == m_sampleBank.end())
            return;
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    if (!sampleToPlay || sampleToPlay->pcm.empty())
        return;

    const bool isBgm = (sampleToPlay->pcm.size() > static_cast<size_t>(sampleToPlay->sampleRate * 5));
    playDecodedSample(sampleKey, *sampleToPlay, pitch, volume, isBgm);
}

void PS2AudioBackend::pruneFinishedSounds()
{
#if defined(PLATFORM_VITA)
    return;
#else
    auto &sounds = m_impl->activeSounds;
    auto it = sounds.begin();
    while (it != sounds.end())
    {
        if (!IsSoundPlaying(it->snd))
        {
            UnloadSound(it->snd);
            it = sounds.erase(it);
        }
        else
        {
            ++it;
        }
    }
#endif
}

void PS2AudioBackend::playDecodedSample(uint32_t sampleKey, DecodedSample &sample, float pitch, float volume,
                                        bool isBgm)
{
#if defined(PLATFORM_VITA)
    (void)sampleKey;
    (void)sample;
    (void)pitch;
    (void)volume;
    (void)isBgm;
    return;
#else
    if (!m_audioReady || sample.pcm.empty())
        return;

    pruneFinishedSounds();

    for (const auto &t : m_impl->activeSounds)
    {
        if (t.sampleKey == sampleKey && IsSoundPlaying(t.snd))
            return;
    }

    auto &sounds = m_impl->activeSounds;
    if (isBgm)
    {
        for (auto it = sounds.begin(); it != sounds.end();)
        {
            if (IsSoundPlaying(it->snd))
            {
                StopSound(it->snd);
                UnloadSound(it->snd);
                it = sounds.erase(it);
            }
            else
                ++it;
        }
    }

    constexpr int kMaxConcurrentSounds = 4;
    while (static_cast<int>(sounds.size()) >= kMaxConcurrentSounds)
    {
        StopSound(sounds.front().snd);
        UnloadSound(sounds.front().snd);
        sounds.erase(sounds.begin());
    }

    std::vector<uint8_t> wav = buildWavFromPcm(sample.pcm.data(), sample.pcm.size(), sample.sampleRate);
    Wave wave = LoadWaveFromMemory(".wav", wav.data(), static_cast<int>(wav.size()));
    if (wave.frameCount <= 0)
        return;
    Sound snd = LoadSoundFromWave(wave);
    UnloadWave(wave);
    SetSoundPitch(snd, pitch);
    SetSoundVolume(snd, volume);
    m_impl->activeSounds.push_back({snd, sampleKey});
    PlaySound(snd);
    ++g_audioProbe.plays;
#endif
}

void PS2AudioBackend::stop(uint32_t voiceId)
{
    (void)voiceId;
}

void PS2AudioBackend::stopAll()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_impl)
        m_impl->se.stopAll();
#if defined(PLATFORM_VITA)
    return;
#else
    for (auto &t : m_impl->activeSounds)
    {
        StopSound(t.snd);
        UnloadSound(t.snd);
    }
    m_impl->activeSounds.clear();
#endif
}

void PS2AudioBackend::resetMovieAdx()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    AdxStream &m = m_impl->movie;
    // 视频被跳过/流被重置时，已经解出的 PCM 也必须立刻停掉，不能留在环形缓冲里继续播。
    m.stop.store(true, std::memory_order_release);
    static uint32_t s_movieResetLogs = 0u;
    if (s_movieResetLogs++ < 20u)
    {
        std::fprintf(stderr, "[movie:adx] stop (reset)\n");
        std::fflush(stderr);
    }
    m.decoderReady = false;
    m.haveStreamId = false;
    m.streamId = 0xFFu;
    std::memset(m.rejected, 0, sizeof(m.rejected));
    m.pending.clear();
    m.decoder.reset();
}

void PS2AudioBackend::feedMovieAdx(uint8_t streamId, const uint8_t *data, size_t size)
{
    if (!data || size == 0u)
        return;
#if defined(PLATFORM_VITA)
    (void)streamId;
    return;
#else
    if (!m_audioReady)
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    AdxStream &m = m_impl->movie;

    if (m.decoderReady)
    {
        if (streamId != m.streamId)
            return;
    }
    else
    {
        // 头还没解析成功：只跟一条流走；解析失败就把这条流拉黑，换下一条。
        if (m.rejected[streamId])
            return;
        if (!m.haveStreamId)
        {
            m.haveStreamId = true;
            m.streamId = streamId;
        }
        else if (streamId != m.streamId)
        {
            return;
        }
    }

    // 同一个 stream id 里又出现完整 ADX 头：说明换片了但没 reset，
    // 若不重新开始，头部会被当成 ADPCM 解码成爆音。
    if (m.decoderReady)
    {
        ps2_adx::Decoder probe;
        if (probe.init(data, size))
        {
            std::fprintf(stderr, "[movie:adx] restart id=0x%02x\n", streamId);
            std::fflush(stderr);
            m.decoderReady = false;
            m.pending.clear();
            m.decoder.reset();
        }
    }

    m.fedBytes += size;
    m.pending.insert(m.pending.end(), data, data + size);

    if (!m.decoderReady)
    {
        if (m.pending.size() < 4u)
            return;
        // 非 ADX 的音频流（例如 MPEG 音频）直接放弃，避免无限堆积。
        if (m.pending[0] != 0x80u || m.pending[1] != 0x00u)
        {
            std::fprintf(stderr, "[movie:adx] skip stream=0x%02x head=%02x%02x\n",
                         streamId, m.pending[0], m.pending[1]);
            std::fflush(stderr);
            m.rejected[streamId] = true;
            m.pending.clear();
            m.streamId = 0xFFu;
            m.haveStreamId = false;
            return;
        }
        const uint32_t headerEnd =
            (static_cast<uint32_t>(m.pending[2]) << 8 | static_cast<uint32_t>(m.pending[3])) + 4u;
        if (m.pending.size() < headerEnd)
            return;
        if (!m.decoder.init(m.pending.data(), m.pending.size()))
        {
            std::fprintf(stderr, "[movie:adx] header rejected stream=0x%02x\n", streamId);
            std::fflush(stderr);
            m.rejected[streamId] = true;
            m.pending.clear();
            m.streamId = 0xFFu;
            m.haveStreamId = false;
            return;
        }

        const ps2_adx::Info &info = m.decoder.info();
        if (!ensureAdxOutputStream(m, info, "movie:adx", movieAdxAudioCallback))
        {
            m.pending.clear();
            return;
        }

        m.pending.erase(m.pending.begin(), m.pending.begin() + headerEnd);
        m.decoderReady = true;
        // 只有真正解析到新的 ADX 头才解除静音；跳过旧视频后残留的同一路数据不能把声音放回来。
        m.stop.store(false, std::memory_order_release);

        // 播片开始：菜单/标题 BGM 必须先停，否则两路叠在一起会削波成爆音。
        if (stopBgmPlayer(m_impl->bgm))
        {
            std::fprintf(stderr, "[bgm:adx] stop (movie start)\n");
            std::fflush(stderr);
        }

        std::fprintf(stderr, "[movie:adx] start id=0x%02x rate=%u ch=%u frames=%u dataOff=%u\n",
                     streamId, info.sampleRate, info.channels, info.frames, info.dataOffset);
        std::fflush(stderr);
    }

    decodePendingAdx(m);
    reportAdxStream(m, "movie:adx");
#endif
}

// 实验（PS2X_MOVIE_SLOT_FEED）：guest 的 ADX 解出 PCM 后由宿主入队播放，
// 与 feedMovieAdx 共用同一条 raylib 输出流。格式由调用方给定。
void PS2AudioBackend::feedMoviePcm(const int16_t *pcm, size_t frames,
                                   uint32_t sampleRate, uint32_t channels)
{
    if (pcm == nullptr || frames == 0u || sampleRate == 0u || channels == 0u)
        return;
#if defined(PLATFORM_VITA)
    return;
#else
    if (!m_audioReady)
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    AdxStream &m = m_impl->movie;
    ps2_adx::Info info{};
    info.sampleRate = sampleRate;
    info.channels = channels;
    if (!ensureAdxOutputStream(m, info, "movie:pcm", movieAdxAudioCallback))
        return;
    // 这条路径没有 ADX 头解析环节，reset 留下的静音位在这里解除。
    m.stop.store(false, std::memory_order_release);

    const size_t samples = frames * static_cast<size_t>(channels);
    size_t w = m.writePos.load(std::memory_order_relaxed);
    const size_t r = m.readPos.load(std::memory_order_acquire);
    const size_t room = m.ring.size() - (w - r);
    const size_t n = std::min(samples, room);
    for (size_t i = 0u; i < n; ++i)
        m.ring[(w + i) % m.ring.size()] = pcm[i];
    m.writePos.store(w + n, std::memory_order_release);
    m.decodedFrames += frames;
    m.fedBytes += n * sizeof(int16_t);
    if (n < samples)
        m.droppedSamples += samples - n;
#endif
}

// BGM：调用方（光盘读取层）已经把整首 ADX 读进内存，这里只保留压缩数据，
// 由音频回调按需解码。不再依赖游戏续读，因此不会因为游戏停止读盘而断音。
void PS2AudioBackend::startBgmAdx(const char *key, uint64_t fileOffset,
                                  std::vector<uint8_t> &&adxBytes)
{
    if (!key || adxBytes.size() < 0x20u)
        return;
#if defined(PLATFORM_VITA)
    return;
#else
    if (!m_audioReady)
        return;

    ps2_adx::Decoder probe;
    if (!probe.init(adxBytes.data(), adxBytes.size()))
        return;
    const ps2_adx::Info &info = probe.info();
    if (adxBytes.size() <= info.dataOffset)
        return;

    // [bgm:dump] 设 PS2X_DUMP_BGM=1 时，把开头 3 秒 PCM 原样写到 /tmp，供离线比对解码正确性。
    if (std::getenv("PS2X_DUMP_BGM") != nullptr)
    {
        ps2_adx::Decoder d = probe;
        const size_t ch = info.channels;
        const size_t fb = 18u * ch;
        const size_t maxBlocks = (static_cast<size_t>(info.sampleRate) * 3u) / 32u;
        int16_t bl[32]{};
        int16_t br[32]{};
        std::vector<int16_t> pcm;
        pcm.reserve(maxBlocks * 32u * ch);
        size_t pos = info.dataOffset;
        for (size_t b = 0u; b < maxBlocks && pos + fb <= adxBytes.size(); ++b, pos += fb)
        {
            d.decodeBlock(adxBytes.data() + pos, 0u, bl);
            if (ch == 2u)
                d.decodeBlock(adxBytes.data() + pos + 18u, 1u, br);
            for (size_t i = 0u; i < 32u; ++i)
            {
                pcm.push_back(bl[i]);
                if (ch == 2u)
                    pcm.push_back(br[i]);
            }
        }
        char path[64];
        std::snprintf(path, sizeof(path), "/tmp/bgm_%06llx.s16",
                      static_cast<unsigned long long>(fileOffset & 0xffffffu));
        if (FILE *f = std::fopen(path, "wb"))
        {
            std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[bgm:dump] %s rate=%u ch=%u samples=%zu\n",
                         path, info.sampleRate, info.channels, pcm.size());
            std::fflush(stderr);
        }
    }

    BgmPlayer &p = m_impl->bgm;
    std::lock_guard<std::mutex> backendLock(m_mutex);

    // 游戏重读同一首（循环/回放）时不重复载入。
    {
        std::lock_guard<std::mutex> lock(p.mutex);
        if (p.ready && p.key == key && p.fileOffset == fileOffset && p.streamReady)
        {
            if (p.fadeLeftFrames.load(std::memory_order_relaxed) != 0u)
            {
                // 同一首重新请求时正在淡出：取消淡出，接着播。
                p.fadeLeftFrames.store(0u, std::memory_order_relaxed);
                p.fadeTotalFrames.store(0u, std::memory_order_relaxed);
                std::fprintf(stderr, "[bgm:adx] fade cancelled\n");
                std::fflush(stderr);
            }
            return;
        }
    }

    // 与游戏侧 ADXT 槽位绑定：槽位已有效就记下曲号；否则等第一次看到有效槽位再绑定。
    {
        int32_t slotId = -1;
        uint32_t slotIndex = 0u;
        m_impl->bgmSlotSeen = readAdxtSlots(m_impl->rdram, &slotId, &slotIndex);
        m_impl->bgmSlotId = m_impl->bgmSlotSeen ? slotId : -1;
        if (m_impl->bgmSlotSeen)
            m_impl->bgmSlotIndex = slotIndex;
    }

    if (!p.streamReady || p.streamChannels != static_cast<int>(info.channels) ||
        p.sampleRate != info.sampleRate)
    {
        if (p.streamReady)
        {
            StopAudioStream(p.stream);
            UnloadAudioStream(p.stream);
            p.streamReady = false;
        }
        p.stream = LoadAudioStream(info.sampleRate, 16u, info.channels);
        if (!IsAudioStreamValid(p.stream))
        {
            std::fprintf(stderr, "[bgm:adx] InitAudioStream failed rate=%u ch=%u\n",
                         info.sampleRate, info.channels);
            std::fflush(stderr);
            return;
        }
        p.streamChannels = static_cast<int>(info.channels);
        p.sampleRate = info.sampleRate;
        SetAudioStreamCallback(p.stream, bgmAdxAudioCallback);
        SetAudioStreamVolume(p.stream, 0.8f);
        p.streamReady = true;
    }

    {
        std::lock_guard<std::mutex> lock(p.mutex);
        p.ready = false;
        p.data.assign(adxBytes.begin() + info.dataOffset, adxBytes.end());
        p.offset = 0u;
        p.carrySize = 0u;
        p.carryPos = 0u;
        p.decoder = probe;
        p.frames = info.frames;
        p.key = key;
        p.fileOffset = fileOffset;
        p.underruns.store(0u, std::memory_order_relaxed);
        p.loops.store(0u, std::memory_order_relaxed);
        p.fadeLeftFrames.store(0u, std::memory_order_relaxed);
        p.fadeTotalFrames.store(0u, std::memory_order_relaxed);
        p.ready = true;
    }
    PlayAudioStream(p.stream);

    std::fprintf(stderr,
                 "[bgm:adx] start %s off=0x%llx rate=%u ch=%u frames=%u pcmBytes=%zu\n",
                 key, (unsigned long long)fileOffset, info.sampleRate, info.channels,
                 info.frames, p.data.size());
    std::fflush(stderr);
#endif
}

void PS2AudioBackend::stopBgmAdx(uint32_t ticks)
{
#if defined(PLATFORM_VITA)
    return;
#else
    if (!m_audioReady)
        return;
    BgmPlayer &b = m_impl->bgm;
    {
        std::lock_guard<std::mutex> lock(b.mutex);
        if (!b.ready || b.fadeLeftFrames.load(std::memory_order_relaxed) != 0u)
            return;
    }
    // 淡出 tick 数由游戏侧停止 API 写进 ACSSND 句柄 +0xA8（0x109C70 → 0x54DE20 →
    // 0x534158 的 `sw $a1, 0xA8($a0)`）。句柄指针在槽位基址 +0x10，槽位清空后仍然有效。
    // 调用方未指定时动态读取；读不到或数值不合理时回退 10 tick
    // （实测过渡态 0x201 持续 333ms，对应 10 tick）。
    uint32_t fadeTicks = ticks;
    const char *source = "caller";
    if (fadeTicks == 0u)
    {
        fadeTicks = readAdxtFadeTicks(m_impl->rdram, m_impl->bgmSlotIndex);
        source = "handle";
        if (fadeTicks == 0u)
        {
            fadeTicks = kFadeTicksDefault;
            source = "default";
        }
    }

    startBgmFade(b, fadeTicks);
    std::fprintf(stderr, "[bgm:adx] fade-out %u ticks (%ums, %s)\n", fadeTicks,
                 fadeTicks * kFadeTickMs, source);
    std::fflush(stderr);
#endif
}

namespace ps2x
{
    namespace movie_audio
    {
        void feed(uint8_t streamId, const uint8_t *data, size_t size)
        {
            if (g_audioBackendInstance)
                g_audioBackendInstance->feedMovieAdx(streamId, data, size);
        }

        void reset()
        {
            if (g_audioBackendInstance)
                g_audioBackendInstance->resetMovieAdx();
        }

        void feedPcm(const int16_t *pcm, size_t frames, uint32_t sampleRate, uint32_t channels)
        {
            if (g_audioBackendInstance)
                g_audioBackendInstance->feedMoviePcm(pcm, frames, sampleRate, channels);
        }
    }

    namespace bgm_audio
    {
        bool probeAdx(const uint8_t *header, size_t avail, uint64_t *totalBytes)
        {
            ps2_adx::Decoder probe;
            if (!probe.init(header, avail))
                return false;
            const ps2_adx::Info &info = probe.info();
            const uint64_t blocks = (static_cast<uint64_t>(info.frames) + 31u) / 32u;
            if (totalBytes)
                *totalBytes = info.dataOffset + blocks * 18u * info.channels;
            return true;
        }

        void startAdx(const char *key, uint64_t fileOffset, std::vector<uint8_t> &&adxBytes)
        {
            if (g_audioBackendInstance)
                g_audioBackendInstance->startBgmAdx(key, fileOffset, std::move(adxBytes));
        }

        void stop()
        {
            // 进播片时是宿主主动让位，游戏侧未必走过 ACSSND_Stop，不能读句柄，
            // 沿用 10 tick 的固定淡出。
            if (g_audioBackendInstance)
                g_audioBackendInstance->stopBgmAdx(kFadeTicksDefault);
        }
    }
}
