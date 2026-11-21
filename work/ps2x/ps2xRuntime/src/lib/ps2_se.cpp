#include "runtime/ps2_se.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace
{
    // SQ 时间轴：400 tick/s（2.5ms/tick）。由 PCSX2 录音实测反推：确认音相邻 note
    // 的等待字节是 20 tick，录音里正好相隔 ~50ms；序列头里的 1000 不是 tick/s。
    constexpr double kTicksPerSecond = 400.0;

    // 音色库解析上限，防止坏文件把宿主撑爆。
    constexpr uint32_t kMaxSamples = 4096u;
    constexpr uint32_t kMaxSequences = 256u;
    constexpr uint32_t kMaxTracks = 256u;
    constexpr uint32_t kMaxNotesPerTrack = 4096u;

    // 单个 voice 的播放音量上限：vel/127 * kGlobalGain。
    constexpr float kGlobalGain = 0.5f;

    inline int16_t clamp16(int32_t v)
    {
        if (v < -32768)
            return -32768;
        if (v > 32767)
            return 32767;
        return static_cast<int16_t>(v);
    }

    uint32_t readU32(const uint8_t *p)
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    uint16_t readU16(const uint8_t *p)
    {
        return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                     (static_cast<uint16_t>(p[1]) << 8));
    }

    // 在块里找 8 字节标签（文件内顺序，例如 "IECSigaV" / "IECSqseS"）。
    const uint8_t *findTag(const std::vector<uint8_t> &data, const char *tag)
    {
        if (data.size() < 8u)
            return nullptr;
        const uint8_t *begin = data.data();
        const uint8_t *end = begin + data.size();
        const uint8_t *found = std::search(begin, end,
                                          reinterpret_cast<const uint8_t *>(tag),
                                          reinterpret_cast<const uint8_t *>(tag) + 8);
        return found == end ? nullptr : found;
    }

    bool readWholeFile(const char *path, std::vector<uint8_t> &out)
    {
        out.clear();
        if (path == nullptr)
            return false;
        FILE *f = std::fopen(path, "rb");
        if (f == nullptr)
            return false;
        if (std::fseek(f, 0, SEEK_END) != 0)
        {
            std::fclose(f);
            return false;
        }
        const long size = std::ftell(f);
        if (size <= 0 || static_cast<unsigned long>(size) > 256u * 1024u * 1024u)
        {
            std::fclose(f);
            return false;
        }
        std::rewind(f);
        out.resize(static_cast<size_t>(size));
        const size_t got = std::fread(out.data(), 1u, out.size(), f);
        std::fclose(f);
        if (got != out.size())
        {
            out.clear();
            return false;
        }
        return true;
    }

    // 解码一段裸 SPU2 VAG ADPCM（16 字节/帧，28 样本/帧）。
    // 现有 ps2_vag::decode 要求 0x30 字节的 VAGp 文件头，块内的 BD 没有头，
    // 所以这里按同样的预测器系数单独实现一份。
    void decodeSpuAdpcm(const uint8_t *data, size_t size, std::vector<int16_t> &pcm)
    {
        pcm.clear();
        size_t frames = size / 16u;
        // 每个采样的最后一个块都是 16 字节的结束标记（00 07 77 …）。按 ADPCM 解出来
        // 是满幅直流（约 +28672），放在结尾就是一声爆音，真机由驱动/包络吃掉。
        if (frames > 0u)
        {
            const uint8_t *last = data + (frames - 1u) * 16u;
            bool terminator = last[0] == 0x00u && last[1] == 0x07u;
            for (size_t i = 2u; terminator && i < 16u; ++i)
                terminator = last[i] == 0x77u;
            if (terminator)
                --frames;
        }
        pcm.reserve(frames * 28u);

        int32_t s1 = 0;
        int32_t s2 = 0;
        for (size_t f = 0; f < frames; ++f)
        {
            const uint8_t *block = data + f * 16u;
            int shift = block[0] & 0x0F;
            int filter = (block[0] >> 4) & 0x07;
            if (shift > 12)
                shift = 9;
            if (filter > 4)
                filter = 0;

            for (int i = 0; i < 28; ++i)
            {
                const uint8_t byte = block[2 + i / 2];
                const uint8_t nibble = (i & 1) ? static_cast<uint8_t>(byte >> 4)
                                               : static_cast<uint8_t>(byte & 0x0F);
                const int8_t raw = static_cast<int8_t>((nibble & 8)
                                                           ? static_cast<int8_t>(nibble | 0xF0)
                                                           : static_cast<int8_t>(nibble));
                const int32_t shifted =
                    static_cast<int32_t>(raw) * static_cast<int32_t>(1 << (12 - shift));

                int32_t predicted = 0;
                switch (filter)
                {
                case 1:
                    predicted = (60 * s1 + 32) / 64;
                    break;
                case 2:
                    predicted = (115 * s1 - 52 * s2 + 32) / 64;
                    break;
                case 3:
                    predicted = (98 * s1 - 55 * s2 + 32) / 64;
                    break;
                case 4:
                    predicted = (122 * s1 - 60 * s2 + 32) / 64;
                    break;
                default:
                    predicted = 0;
                    break;
                }

                const int16_t value = clamp16(shifted + predicted);
                s2 = s1;
                s1 = value;
                pcm.push_back(value);
            }
        }
    }
}

struct PS2SeEngine::Impl
{
    static constexpr uint32_t kMaxBanks = 16u;
    static constexpr uint32_t kMaxPlayers = 16u;
    static constexpr uint32_t kMaxVoices = 48u;

    struct Sample
    {
        std::vector<int16_t> pcm;
        uint32_t rate = 44100u;
    };

    // 一条已解析的 note-on：绝对 tick、采样指针、力度、转调。
    struct Note
    {
        uint32_t tick = 0u;
        const Sample *sample = nullptr;
        uint8_t key = 0u;     // SQ 的第二个参数字节（Setb 组内键号）
        uint8_t vel = 0u;     // 已按 Setb 条目 velMax 限幅后的力度
        int8_t tune = 0;      // Setb 条目的转调（半音）
    };

    struct Track
    {
        std::vector<Note> notes;
    };

    struct Sequence
    {
        std::vector<Track> tracks;
    };

    // Setb 条目：音符的 (组, 键) 用来查这张表，才知道采样、转调、力度上限。
    // 组 = 音符第一个字节（COMSE 只有 0/1 两组），键 = 第二个字节。
    struct Program
    {
        uint8_t sample = 0u;
        int8_t tune = 0;
        uint8_t velMax = 127u;
        uint8_t vol = 64u;
        uint8_t pan = 0u;
    };

    struct Bank
    {
        std::vector<Sample> samples;
        std::vector<std::vector<Program>> programSets;
        std::vector<Sequence> seqs;
    };

    struct Player
    {
        const Track *track = nullptr;
        size_t next = 0u;
        double framesToNext = 0.0;
        bool active = false;
    };

    struct Voice
    {
        const Sample *sample = nullptr;
        double pos = 0.0;
        double step = 1.0;
        float gain = 0.0f;
        uint64_t age = 0u;
        bool active = false;
    };

    // 音色库只增不减：audio 线程拿到的 Sample* 永远有效。
    std::vector<std::unique_ptr<Bank>> banks;
    const Bank *byEntry[kMaxBanks] = {};
    Player players[kMaxPlayers];
    Voice voices[kMaxVoices];
    // 运行时合成的采样（琶音等）：只增不减，保证 voice 持有的 Sample* 永远有效。
    std::vector<std::unique_ptr<Sample>> synthSamples;
    uint64_t voiceClock = 0u;

    std::atomic<bool> spinning{false};

    void lockSpin()
    {
        while (spinning.exchange(true, std::memory_order_acquire))
            std::this_thread::yield();
    }

    void unlockSpin() { spinning.store(false, std::memory_order_release); }

    bool tryLock() { return !spinning.exchange(true, std::memory_order_acquire); }

    // 解析一条轨道的命令流。时间轴由「单字节等待 + 事件」组成：
    //   - 等待是 0..127 的单字节；
    //   - 如果等待位置直接出现状态字节（bit7 置位），说明省略了等待，沿用上一次的增量
    //     （running delta）；方向键轨道就是 0 + 0，两个音同时触发，听感是一声；
    //   - 0x80-0x8f 是控制/释放类事件（如 0x81 xx），带 1 字节参数，不发声；
    //   - 0x90/0xa0 = note（3 字节参数：组、键、力度），0xff = 结束。
    // 之前把等待当成 VLQ（0x81 xx = 128+xx），方向键第二个音会被推迟 150 tick，
    // 听起来就是同一个音"响了两次"；确认音的间隔也因此错乱。
    // 其它命令（0xb0/0xc0 等）暂不支持：停止解析本轨，第一个未知操作码经 firstUnknownOp 返回。
    static void parseTrackData(const uint8_t *data, size_t len, const Bank &bank,
                               std::vector<Note> &notes, int *firstUnknownOp)
    {
        size_t i = 0u;
        uint32_t tick = 0u;
        uint32_t delta = 0u;
        while (i < len && notes.size() < kMaxNotesPerTrack)
        {
            bool hasDelta = false;
            if ((data[i] & 0x80u) == 0u)
            {
                delta = data[i++];
                hasDelta = true;
                if (i >= len)
                    break;
            }

            const uint8_t op = data[i++];
            if (op == 0xFFu)
                break;
            if ((op & 0xF0u) == 0x80u)
            {
                // 控制/释放事件：吃掉 1 字节参数；只有显式等待才推进时间。
                if (hasDelta)
                    tick += delta;
                if (i < len)
                    ++i;
                continue;
            }
            tick += delta;
            if (op == 0x90u || op == 0xA0u)
            {
                if (i + 3u > len)
                    break;
                const uint8_t set = data[i];
                const uint8_t key = data[i + 1u];
                const uint8_t vel = data[i + 2u];
                i += 3u;
                // vel 为 0 的 note-on 不发声（实测 0xa0 全是 vel=0，等价于松键）。
                if (vel == 0u)
                    continue;
                // 音符 = (组, 键)：组选择 Setb 的哪一张表（COMSE 有 0/1 两组），
                // 键是组内条目号，条目给出采样、转调、力度上限。
                uint8_t sampleIdx = key;
                int8_t tune = 0;
                uint8_t noteVel = vel;
                if (set < bank.programSets.size() && key < bank.programSets[set].size())
                {
                    const Program &pr = bank.programSets[set][key];
                    sampleIdx = pr.sample;
                    tune = pr.tune;
                    if (noteVel > pr.velMax)
                        noteVel = pr.velMax;
                }
                if (sampleIdx >= bank.samples.size())
                    continue;
                const Sample &sample = bank.samples[sampleIdx];
                if (sample.pcm.size() < 2u)
                    continue;
                Note note;
                note.tick = tick;
                note.sample = &sample;
                note.key = key;
                note.vel = noteVel;
                note.tune = tune;
                notes.push_back(note);
                continue;
            }
            if (firstUnknownOp != nullptr && *firstUnknownOp < 0)
                *firstUnknownOp = static_cast<int>(op);
            break;
        }
    }
};

PS2SeEngine::PS2SeEngine() : m_impl(new Impl()) {}

PS2SeEngine::~PS2SeEngine()
{
    delete m_impl;
    m_impl = nullptr;
}

bool PS2SeEngine::hasBank(uint32_t entry) const
{
    return entry < Impl::kMaxBanks && m_impl->byEntry[entry] != nullptr;
}

bool PS2SeEngine::loadBank(uint32_t entry, const char *hdPath, const char *bdPath, const char *sqPath)
{
    if (entry >= Impl::kMaxBanks)
        return false;
    if (m_impl->byEntry[entry] != nullptr)
        return true;

    std::vector<uint8_t> hd;
    std::vector<uint8_t> bd;
    std::vector<uint8_t> sq;
    if (!readWholeFile(hdPath, hd))
    {
        std::fprintf(stderr, "[se:bank] 打不开 HD: %s\n", hdPath ? hdPath : "(null)");
        std::fflush(stderr);
        return false;
    }
    if (!readWholeFile(bdPath, bd))
    {
        std::fprintf(stderr, "[se:bank] 打不开 BD: %s\n", bdPath ? bdPath : "(null)");
        std::fflush(stderr);
        return false;
    }
    const bool haveSq = readWholeFile(sqPath, sq);
    if (!haveSq)
    {
        std::fprintf(stderr, "[se:bank] 打不开 SQ（只载入采样）: %s\n", sqPath ? sqPath : "(null)");
        std::fflush(stderr);
    }

    auto bank = std::make_unique<Impl::Bank>();

    // ---- HD：Vagi 块（采样表）----
    const uint8_t *vagi = findTag(hd, "IECSigaV");
    if (vagi == nullptr)
    {
        std::fprintf(stderr, "[se:bank] HD 里没有 Vagi 块\n");
        std::fflush(stderr);
        return false;
    }
    const size_t vagiOff = static_cast<size_t>(vagi - hd.data());
    const uint32_t sampleCount = readU32(vagi + 8u);
    if (sampleCount == 0u || sampleCount > kMaxSamples)
    {
        std::fprintf(stderr, "[se:bank] Vagi 采样数异常: %u\n", sampleCount);
        std::fflush(stderr);
        return false;
    }
    // 布局：+0x10 起 sampleCount+1 个 u32 偏移（相对 Vagi 起点），末位是结束哨兵；
    // 每个条目 8 字节 { u32 BD 偏移, u16 采样率, u8 loop, u8 0xFF }。
    if (vagiOff + 0x10u + static_cast<size_t>(sampleCount + 1u) * 4u > hd.size())
    {
        std::fprintf(stderr, "[se:bank] Vagi 偏移表越界\n");
        std::fflush(stderr);
        return false;
    }

    std::vector<uint32_t> bdOffsets(sampleCount, 0u);
    bank->samples.resize(sampleCount);
    for (uint32_t i = 0; i < sampleCount; ++i)
    {
        const uint32_t entryOff = readU32(vagi + 0x10u + i * 4u);
        if (vagiOff + entryOff + 8u > hd.size())
        {
            std::fprintf(stderr, "[se:bank] 采样条目 %u 越界\n", i);
            std::fflush(stderr);
            bank->samples[i].rate = 44100u;
            continue;
        }
        const uint8_t *entryPtr = vagi + entryOff;
        bdOffsets[i] = readU32(entryPtr);
        const uint32_t rate = readU16(entryPtr + 4u);
        bank->samples[i].rate = rate != 0u ? rate : 44100u;
    }

    size_t pcmBytes = 0u;
    for (uint32_t i = 0; i < sampleCount; ++i)
    {
        const uint32_t start = bdOffsets[i];
        const uint32_t end = (i + 1u < sampleCount) ? bdOffsets[i + 1u]
                                                    : static_cast<uint32_t>(bd.size());
        if (start >= end || end > bd.size())
            continue;
        // 采样的 BD 区间是整帧对齐的；偏移 0 处有 16 字节零帧，解码成 28 个静音样本。
        decodeSpuAdpcm(bd.data() + start, static_cast<size_t>(end - start),
                       bank->samples[i].pcm);
        pcmBytes += bank->samples[i].pcm.size() * sizeof(int16_t);
    }

    // ---- HD：Setb 块（程序/音色表）----
    // 布局：+0x14 末组号（0 起始，故组数 = 值+1）、+0x18 组偏移表、+0x08 块大小。
    // 每组头 8 字节 {u32 头长, u16 条目大小, u16 0x7FFF}，条目紧接其后。
    // 条目 50 字节：+0x00 采样号、+0x03 力度上限、+0x04 音量、+0x05 转调（有符号，半音）。
    // SQ 音符的两个参数字节分别选「组」和「组内键」：A=0、B=0 → 组 0 第 0 条
    // （采样 0、转调 +8，实测 2^(8/12)≈1.587 倍，与 PCSX2 录音一致）；
    // 确认键 B=30 → 组 0 第 30 条（采样 34、转调 0），这就是它听起来是另一种音效的原因。
    if (const uint8_t *setb = findTag(hd, "IECSbteS"))
    {
        const size_t setbOff = static_cast<size_t>(setb - hd.data());
        const uint32_t lastSet = readU32(setb + 0x14u);
        const size_t tableEnd = setbOff + readU32(setb + 8u);
        if (lastSet <= 15u && tableEnd <= hd.size() && setbOff + 0x1Cu <= hd.size())
        {
            const size_t setCount = static_cast<size_t>(lastSet) + 1u;
            bank->programSets.resize(setCount);
            for (size_t s = 0; s < setCount; ++s)
            {
                const size_t pos = setbOff + readU32(setb + 0x18u + s * 4u);
                const size_t end = (s + 1u < setCount)
                                       ? setbOff + readU32(setb + 0x18u + (s + 1u) * 4u)
                                       : tableEnd;
                const uint16_t entrySize = (pos + 8u <= hd.size())
                                               ? readU16(hd.data() + pos + 4u)
                                               : 0u;
                if (entrySize < 6u || end <= pos + 8u || end > hd.size())
                    continue;
                const size_t entries = (end - pos - 8u) / entrySize;
                bank->programSets[s].resize(entries);
                for (size_t i = 0; i < entries; ++i)
                {
                    const uint8_t *entry = hd.data() + pos + 8u + i * entrySize;
                    bank->programSets[s][i].sample = entry[0];
                    bank->programSets[s][i].tune = static_cast<int8_t>(entry[5]);
                    bank->programSets[s][i].velMax = entry[3];
                    bank->programSets[s][i].vol = entry[4];
                    if (entrySize > 6u)
                        bank->programSets[s][i].pan = entry[6];
                }
            }
        }
    }

    // ---- SQ：Sesq 块（音序表）----
    uint32_t seqCount = 0u;
    int firstUnknownOp = -1;
    uint32_t unknownTracks = 0u;
    const uint8_t *sesq = haveSq ? findTag(sq, "IECSqseS") : nullptr;
    if (sesq != nullptr)
    {
        const size_t sesqOff = static_cast<size_t>(sesq - sq.data());
        const uint32_t lastSeq = readU32(sesq + 0x0Cu); // 末序列号（0 起始）
        if (lastSeq != 0xFFFFFFFFu && lastSeq + 1u <= kMaxSequences &&
            sesqOff + 0x20u + static_cast<size_t>(lastSeq + 1u) * 4u <= sq.size())
        {
            seqCount = lastSeq + 1u;
            bank->seqs.resize(seqCount);
            for (uint32_t s = 0; s < seqCount; ++s)
            {
                const uint32_t seqOff = readU32(sesq + 0x20u + s * 4u);
                const size_t seqPos = sesqOff + seqOff;
                if (seqPos + 0x10u > sq.size())
                    continue;
                const uint8_t *seqHdr = sq.data() + seqPos;
                const uint32_t lastTrk = readU32(seqHdr);
                if (lastTrk == 0xFFFFFFFFu || lastTrk + 1u > kMaxTracks)
                    continue;
                const uint32_t trackCount = lastTrk + 1u;
                if (seqPos + 0x10u + static_cast<size_t>(trackCount) * 4u > sq.size())
                    continue;

                bank->seqs[s].tracks.resize(trackCount);
                for (uint32_t t = 0; t < trackCount; ++t)
                {
                    const uint32_t trackOff = readU32(seqHdr + 0x10u + t * 4u);
                    if (trackOff == 0xFFFFFFFFu)
                        continue; // 空轨道
                    const size_t trackPos = sesqOff + trackOff;
                    if (trackPos + 0x10u > sq.size())
                        continue;
                    const uint8_t *trackHdr = sq.data() + trackPos;
                    const uint32_t dataLen = readU32(trackHdr + 8u);
                    const size_t dataPos = trackPos + 0x10u;
                    size_t dataEnd = dataPos + dataLen;
                    if (dataEnd > sq.size())
                        dataEnd = sq.size();
                    if (dataEnd <= dataPos)
                        continue;

                    const int before = firstUnknownOp;
                    Impl::parseTrackData(sq.data() + dataPos, dataEnd - dataPos, *bank,
                                         bank->seqs[s].tracks[t].notes, &firstUnknownOp);
                    if (before != firstUnknownOp)
                        ++unknownTracks;
                }
            }
        }
    }

    Impl::Bank *raw = bank.get();
    m_impl->banks.push_back(std::move(bank)); // 先在 EE 线程分配，再发布指针
    m_impl->lockSpin();
    m_impl->byEntry[entry] = raw;
    m_impl->unlockSpin();

    std::fprintf(stderr, "[se:bank] entry=%u samples=%u pcmKB=%zu seqs=%u\n",
                 entry, sampleCount, pcmBytes >> 10, seqCount);
    if (firstUnknownOp >= 0)
    {
        std::fprintf(stderr,
                     "[se:bank] 警告：%u 条轨道含暂不支持的命令 0x%02x，该轨道此后的事件被截断\n",
                     unknownTracks, static_cast<unsigned>(firstUnknownOp));
    }
    std::fflush(stderr);
    return true;
}

bool PS2SeEngine::play(uint32_t entry, uint32_t seq, uint32_t track)
{
    if (entry >= Impl::kMaxBanks)
        return false;

    Impl &d = *m_impl;
    d.lockSpin();
    const Impl::Bank *bank = d.byEntry[entry];
    if (bank == nullptr || seq >= bank->seqs.size() ||
        track >= bank->seqs[seq].tracks.size() ||
        bank->seqs[seq].tracks[track].notes.empty())
    {
        d.unlockSpin();
        return false;
    }

    Impl::Player *player = nullptr;
    {
        // [se:dbg] 打印首个音符实际解析到的采样与参数，用来定位“有触发但没声”的问题。
        const Impl::Note &first = bank->seqs[seq].tracks[track].notes.front();
        std::fprintf(stderr, "[se:dbg] seq=%u trk=%u notes=%zu key=%u pcm=%zu rate=%u tune=%d vel=%u\n",
                     seq, track, bank->seqs[seq].tracks[track].notes.size(), first.key,
                     first.sample ? first.sample->pcm.size() : 0u,
                     first.sample ? first.sample->rate : 0u,
                     static_cast<int>(first.tune), first.vel);
        std::fflush(stderr);
    }
    for (auto &p : d.players)
    {
        if (!p.active)
        {
            player = &p;
            break;
        }
    }
    if (player == nullptr)
    {
        // 全部在播：顶掉距离下一个事件最远的那个，保证触发一定能发声。
        double farthest = -1.0;
        for (auto &p : d.players)
        {
            if (p.framesToNext > farthest)
            {
                farthest = p.framesToNext;
                player = &p;
            }
        }
    }

    const Impl::Track &target = bank->seqs[seq].tracks[track];
    player->track = &target;
    player->next = 0u;
    player->framesToNext = static_cast<double>(target.notes.front().tick) *
                           (static_cast<double>(kSampleRate) / kTicksPerSecond);
    player->active = true;
    d.unlockSpin();
    return true;
}

bool PS2SeEngine::playArpeggio(uint32_t entry, const int8_t *tunes, const uint16_t *onsetMs, uint32_t count,
                               uint32_t noteMs)
{
    if (entry >= Impl::kMaxBanks || tunes == nullptr || onsetMs == nullptr || count == 0u)
        return false;

    Impl &d = *m_impl;
    d.lockSpin();
    const Impl::Bank *bank = d.byEntry[entry];
    if (bank == nullptr || bank->samples.empty() || bank->samples.front().pcm.size() < 2u)
    {
        d.unlockSpin();
        return false;
    }

    // 把 sample0 按各音的转调重采样、叠加成一条 48kHz 采样，之后当普通 voice 播放。
    // noteMs = 0 时每个音都播完采样本身（真机就是这么响的），相邻音的尾音自然叠在
    // 一起，形成确认音特有的延音；noteMs > 0 时截断到该时长。
    const Impl::Sample &src = bank->samples.front();
    const double outRate = static_cast<double>(kSampleRate);
    const double maxNoteFrames =
        noteMs == 0u ? 0.0 : static_cast<double>(noteMs) / 1000.0 * outRate;

    std::vector<uint32_t> onsets(count);
    std::vector<double> steps(count);
    std::vector<uint32_t> durations(count);
    uint32_t total = 0u;
    for (uint32_t n = 0u; n < count; ++n)
    {
        onsets[n] = static_cast<uint32_t>(static_cast<double>(onsetMs[n]) / 1000.0 * outRate);
        steps[n] = (static_cast<double>(src.rate) / outRate) *
                   std::exp2(static_cast<double>(tunes[n]) / 12.0);
        double dur = static_cast<double>(src.pcm.size() - 1u) / steps[n];
        if (maxNoteFrames > 0.0 && maxNoteFrames < dur)
            dur = maxNoteFrames;
        durations[n] = static_cast<uint32_t>(dur);
        total = std::max(total, onsets[n] + durations[n]);
    }

    std::vector<int16_t> pcm(total, 0);
    for (uint32_t n = 0u; n < count; ++n)
    {
        const uint32_t dur = durations[n];
        const uint32_t fade =
            std::min<uint32_t>(dur / 4u, static_cast<uint32_t>(outRate * 0.006));
        double pos = 0.0;
        for (uint32_t j = 0u; j < dur; ++j)
        {
            const size_t i0 = static_cast<size_t>(pos);
            if (i0 + 1u >= src.pcm.size())
                break;
            const float frac = static_cast<float>(pos - static_cast<double>(i0));
            const float s = static_cast<float>(src.pcm[i0]) +
                            (static_cast<float>(src.pcm[i0 + 1u]) - static_cast<float>(src.pcm[i0])) * frac;
            float g = 1.0f;
            if (fade > 0u && dur - j <= fade)
                g = static_cast<float>(dur - j) / static_cast<float>(fade);
            // 多个音会重叠：叠加后限幅，而不是互相覆盖（覆盖会把前一个音的尾音切掉）。
            pcm[onsets[n] + j] = clamp16(static_cast<int32_t>(pcm[onsets[n] + j]) +
                                         static_cast<int32_t>(s * g * 0.8f));
            pos += steps[n];
        }
    }

    auto synth = std::make_unique<Impl::Sample>();
    synth->rate = kSampleRate;
    synth->pcm = std::move(pcm);
    Impl::Sample *sp = synth.get();
    d.synthSamples.push_back(std::move(synth));

    Impl::Voice *v = nullptr;
    for (auto &c : d.voices)
    {
        if (!c.active)
        {
            v = &c;
            break;
        }
    }
    if (v == nullptr)
    {
        uint64_t oldest = ~0ull;
        for (auto &c : d.voices)
        {
            if (c.age < oldest)
            {
                oldest = c.age;
                v = &c;
            }
        }
    }
    v->sample = sp;
    v->pos = 0.0;
    v->step = 1.0;
    v->gain = 0.75f * kGlobalGain;
    v->age = ++d.voiceClock;
    v->active = true;

    std::fprintf(stderr, "[se:arp] count=%u frames=%u\n", count, total);
    std::fflush(stderr);
    d.unlockSpin();
    return true;
}

void PS2SeEngine::stopAll()
{
    m_impl->lockSpin();
    for (auto &p : m_impl->players)
    {
        p.track = nullptr;
        p.next = 0u;
        p.framesToNext = 0.0;
        p.active = false;
    }
    for (auto &v : m_impl->voices)
    {
        v.sample = nullptr;
        v.pos = 0.0;
        v.step = 1.0;
        v.gain = 0.0f;
        v.active = false;
    }
    m_impl->unlockSpin();
}

void PS2SeEngine::render(int16_t *out, unsigned frames)
{
    if (out == nullptr || frames == 0u)
        return;
    std::memset(out, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));

    Impl &d = *m_impl;
    // audio 线程绝不等待：EE 线程正在改状态时这一块就输出静音。
    if (!d.tryLock())
        return;

    const double framesPerTick = static_cast<double>(kSampleRate) / kTicksPerSecond;
    unsigned done = 0u;
    while (done < frames)
    {
        // 1) 触发此刻到期的 note-on。
        for (auto &p : d.players)
        {
            if (!p.active || p.framesToNext > 0.0)
                continue;
            const std::vector<Impl::Note> &notes = p.track->notes;
            while (p.next < notes.size() && p.framesToNext <= 0.0)
            {
                const Impl::Note &note = notes[p.next];
                ++p.next;
                if (note.sample != nullptr)
                {
                    // 找一个空闲 voice；全忙则顶掉最老的。
                    Impl::Voice *v = nullptr;
                    for (auto &c : d.voices)
                    {
                        if (!c.active)
                        {
                            v = &c;
                            break;
                        }
                    }
                    if (v == nullptr)
                    {
                        uint64_t oldest = ~0ull;
                        for (auto &c : d.voices)
                        {
                            if (c.age < oldest)
                            {
                                oldest = c.age;
                                v = &c;
                            }
                        }
                    }
                    const double semitones = static_cast<double>(note.tune) / 12.0;
                    v->sample = note.sample;
                    v->pos = 0.0;
                    v->step = (static_cast<double>(note.sample->rate) /
                               static_cast<double>(kSampleRate)) *
                              std::exp2(semitones);
                    v->gain = (static_cast<float>(note.vel) / 127.0f) * kGlobalGain;
                    v->age = ++d.voiceClock;
                    v->active = v->step > 0.0 && std::isfinite(v->step);
                }
                // 下一个事件的时间；最后一个 note 之后音序结束（voice 自然放完）。
                if (p.next < notes.size())
                {
                    const double gap = static_cast<double>(notes[p.next].tick) -
                                       static_cast<double>(note.tick);
                    p.framesToNext += (gap > 0.0 ? gap : 0.0) * framesPerTick;
                }
                else
                {
                    p.framesToNext = 0.0;
                    p.active = false;
                    break;
                }
            }
        }

        // 2) 找最近的下一事件，按段混音（事件对齐到帧）。
        double nearest = static_cast<double>(frames - done);
        for (const auto &p : d.players)
        {
            if (p.active && p.framesToNext < nearest)
                nearest = p.framesToNext;
        }
        unsigned seg = static_cast<unsigned>(std::ceil(nearest));
        const unsigned left = frames - done;
        if (seg == 0u)
            seg = 1u;
        if (seg > left)
            seg = left;

        int16_t *dst = out + static_cast<size_t>(done) * 2u;
        for (auto &v : d.voices)
        {
            if (!v.active || v.sample == nullptr)
                continue;
            const std::vector<int16_t> &pcm = v.sample->pcm;
            const size_t count = pcm.size();
            double pos = v.pos;
            bool finished = false;
            for (unsigned i = 0u; i < seg; ++i)
            {
                const size_t i0 = static_cast<size_t>(pos);
                if (i0 + 1u >= count)
                {
                    finished = true;
                    break;
                }
                const float frac = static_cast<float>(pos - static_cast<double>(i0));
                const float s = static_cast<float>(pcm[i0]) +
                                (static_cast<float>(pcm[i0 + 1u]) - static_cast<float>(pcm[i0])) * frac;
                const int32_t add = static_cast<int32_t>(s * v.gain);
                dst[i * 2u] = clamp16(static_cast<int32_t>(dst[i * 2u]) + add);
                dst[i * 2u + 1u] = clamp16(static_cast<int32_t>(dst[i * 2u + 1u]) + add);
                pos += v.step;
            }
            v.pos = pos;
            if (finished)
            {
                v.active = false;
                v.sample = nullptr;
            }
        }

        // 3) 推进音序器时钟。
        for (auto &p : d.players)
        {
            if (p.active)
                p.framesToNext -= static_cast<double>(seg);
        }
        done += seg;
    }

    d.unlockSpin();
}
