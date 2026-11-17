#include "iop_spu2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

namespace ps2x::iop::detail
{
    // 调试探针：由 iop_memory.cpp 定义，解释器持续更新。
    extern uint32_t g_dbgIopPc;
    extern uint32_t g_dbgIopRa;

    namespace
    {
        constexpr uint32_t kVoiceParamBase = 0x000u;
        constexpr uint32_t kVoiceAddrBase = 0x1C0u;
        constexpr uint32_t kCoreStride = 0x400u;
        constexpr uint32_t kRegKon = 0x1A0u;
        constexpr uint32_t kRegKoff = 0x1A4u;
        constexpr uint32_t kRegTsa = 0x1A8u;
        constexpr uint32_t kRegDmaData = 0x1ACu; // 直写 SPU RAM（TSA 自增），PCSX2 REG__1AC
        constexpr uint32_t kRegAttr = 0x19Au;
        constexpr uint32_t kRegStatX = 0x344u;
        constexpr uint32_t kRegMasterVolL = 0x760u;
        constexpr uint32_t kRegMasterVolR = 0x762u;
        constexpr uint32_t kRegEndx = 0x340u;
        constexpr uint32_t kRegIrqInfo = 0x7C2u;
        // 0x1B0（core1 为 0x5B0）：传输状态位，libsd 用它的 bit0-2 判断“上一笔
        // SPU 传输/SPU DMA 是否还在跑”。宿主侧传输是写 CHCR 时同步搬完的，
        // 因此这里恒定按“空闲”返回；写入不落地，否则状态会永远卡在忙。
        constexpr uint32_t kRegTransStatus = 0x1B0u;

        // PS-ADPCM 的预测系数（与 PS1 SPU / PCSX2 一致）
        constexpr int32_t kFilterCoef[5][2] = {
            {0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

        inline int16_t clamp16(int32_t value)
        {
            return static_cast<int16_t>(std::clamp<int32_t>(value, -32768, 32767));
        }
    }

    void IopSpu2::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_registers.begin(), m_registers.end(), uint16_t{0});
        for (auto &core : m_voices)
            for (auto &voice : core)
                voice = Voice{};
        std::lock_guard<std::mutex> lock(m_ringMutex);
        m_ringHead = 0;
        m_ringCount = 0;
        m_cycleCarry = 0;
        m_irqInfo = 0;
        m_irqLastAddress[0] = m_irqLastAddress[1] = 0;
        m_reportCountdown = SampleRate;
        m_stats = Stats{};
    }

    uint16_t IopSpu2::read16(uint32_t offset) const
    {
        offset &= RegSize - 1u;
        if (offset == kRegTransStatus || offset == kRegTransStatus + kCoreStride)
            return 0u;
        if (offset == kRegIrqInfo)
            return static_cast<uint16_t>(reg(offset) | (m_irqInfo << 2u));
        return reg(offset);
    }

    void IopSpu2::write16(uint32_t offset, uint16_t value)
    {
        offset &= RegSize - 1u;
        if (offset == kRegTransStatus || offset == kRegTransStatus + kCoreStride)
        {
            static uint32_t s_transWrites = 0u;
            if (s_transWrites < 20u)
            {
                ++s_transWrites;
                std::cerr << "[spu2] transStatusWrite reg=0x" << std::hex << offset
                          << " val=0x" << value << " pc=0x" << g_dbgIopPc
                          << " ra=0x" << g_dbgIopRa << std::dec << std::endl;
            }
            return;
        }
        reg(offset) = value;

        if (offset == kRegKon || offset == kRegKon + kCoreStride)
        {
            const int core = offset >= kCoreStride ? 1 : 0;
            static uint32_t s_konLogs = 0;
            if (s_konLogs < 40u)
            {
                ++s_konLogs;
                std::cerr << "[spu2] KON core=" << core << " mask=0x" << std::hex << value << std::dec
                          << " masterL=" << static_cast<int16_t>(reg(kRegMasterVolL + (core ? 0x28u : 0u)))
                          << " attr=0x" << std::hex << reg(kRegAttr + kCoreStride * core) << std::dec << std::endl;
            }
            keyOn(core, value);
        }
        else if (offset == kRegKoff || offset == kRegKoff + kCoreStride)
        {
            const int core = offset >= kCoreStride ? 1 : 0;
            static uint32_t s_koffLogs = 0;
            if (s_koffLogs < 20u)
            {
                ++s_koffLogs;
                std::cerr << "[spu2] KOFF core=" << core << " mask=0x" << std::hex << value << std::dec << std::endl;
            }
            keyOff(core, value);
        }
        else if (offset == kRegAttr || offset == kRegAttr + kCoreStride)
        {
            static uint32_t s_attrLogs = 0;
            if (s_attrLogs < 20u && value != 0u)
            {
                ++s_attrLogs;
                std::cerr << "[spu2] ATTR core=" << (offset >= kCoreStride ? 1 : 0)
                          << " val=0x" << std::hex << value
                          << " dma=" << ((value >> 4u) & 0x3u)
                          << " irqEn=" << ((value >> 6u) & 1u) << std::dec << std::endl;
            }
        }
        else if (offset == kRegDmaData || offset == kRegDmaData + kCoreStride)
        {
            // 直写路径：值写到 TSA 指向的 SPU RAM，然后 TSA 前进 1 个 16bit 字。
            const int core = offset >= kCoreStride ? 1 : 0;
            const uint32_t tsa = ((static_cast<uint32_t>(reg(kRegTsa + kCoreStride * core)) << 16u) |
                                  reg(kRegTsa + 2u + kCoreStride * core)) & 0xFFFFFu;
            m_ram[(tsa * 2u) & (RamSize - 1u)] = static_cast<uint8_t>(value);
            m_ram[(tsa * 2u + 1u) & (RamSize - 1u)] = static_cast<uint8_t>(value >> 8u);
            const uint32_t next = (tsa + 1u) & 0xFFFFFu;
            reg(kRegTsa + kCoreStride * core) = static_cast<uint16_t>(next >> 16u);
            reg(kRegTsa + 2u + kCoreStride * core) = static_cast<uint16_t>(next);
            static uint32_t s_directWrites = 0u;
            const uint32_t n = ++s_directWrites;
            if (n <= 32u || (n % 4096u) == 0u)
            {
                std::cerr << "[spu2] dw n=" << n << " core=" << core << " tsa=0x" << std::hex << tsa
                          << " val=0x" << value << " pc=0x" << g_dbgIopPc
                          << " ra=0x" << g_dbgIopRa << std::dec << std::endl;
            }
        }
        else if (offset == kRegIrqInfo)
        {
            // guest 写 1 清 pending（本实现只维护状态位，不主动拉 IRQ9）
            m_irqInfo &= ~static_cast<uint32_t>((value >> 2u) & 0x3u);
        }
    }

    void IopSpu2::keyOn(int core, uint32_t mask)
    {
        mask &= 0xFFFFFFu;
        for (int voice = 0; voice < 24; ++voice)
        {
            if ((mask & (1u << voice)) == 0u)
                continue;
            reg(kRegEndx + kCoreStride * core) &= static_cast<uint16_t>(~(1u << voice));
            startVoice(core, voice);
            ++m_stats.keyons;
            if (m_stats.keyons <= 24u)
            {
                const uint32_t base = kVoiceAddrBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x0Cu;
                const uint32_t ssa = (static_cast<uint32_t>(reg(base)) << 16u) | reg(base + 2u);
                const uint32_t pitch = reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 4u);
                std::cerr << "[spu2] keyon core=" << core << " v=" << voice
                          << " ssa=0x" << std::hex << ssa
                          << " pitch=0x" << pitch
                          << " attr=0x" << reg(kRegAttr + kCoreStride * core) << std::dec << std::endl;
            }
        }
    }

    void IopSpu2::keyOff(int core, uint32_t mask)
    {
        mask &= 0xFFFFFFu;
        for (int voice = 0; voice < 24; ++voice)
        {
            if (mask & (1u << voice))
            {
                if (m_voices[core][voice].active)
                {
                    m_voices[core][voice].active = false;
                    reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 0x0Au) = 0u;
                    ++m_stats.keyoffs;
                }
            }
        }
    }

    void IopSpu2::startVoice(int core, int voice)
    {
        Voice &v = m_voices[core][voice];
        const uint32_t base = kVoiceAddrBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x0Cu;
        const uint32_t ssa = (static_cast<uint32_t>(reg(base)) << 16u) | reg(base + 2u);
        const uint32_t lsax = (static_cast<uint32_t>(reg(base + 4u)) << 16u) | reg(base + 6u);
        v.active = true;
        v.loopRepeat = false;
        v.address = ssa & 0xFFFFFu;
        v.loopAddress = lsax & 0xFFFFFu;
        v.index = 0;
        v.step = 0.0;
        v.previous1 = 0;
        v.previous2 = 0;
        reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 0x0Au) = 0x7FFFu;
        reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 0x0Cu) = reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u);
        reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 0x0Eu) = reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 2u);
        decodeBlock(core, voice);
    }

    void IopSpu2::decodeBlock(int core, int voice)
    {
        Voice &v = m_voices[core][voice];
        v.address &= 0xFFFFFu;
        const uint32_t byteAddress = (v.address * 2u) & (RamSize - 1u);
        const uint8_t header = m_ram[byteAddress];
        const uint8_t flags = m_ram[byteAddress + 1u];
        const uint32_t shift = header & 0x0Fu;
        const uint32_t filter = std::min<uint32_t>((header >> 4u) & 0x07u, 4u);

        for (int i = 0; i < 28; ++i)
        {
            const uint8_t packed = m_ram[(byteAddress + 2u + static_cast<uint32_t>(i) / 2u) & (RamSize - 1u)];
            const int nibble = (i & 1) ? (packed & 0x0F) : (packed >> 4);
            const int32_t value = (nibble >= 8 ? nibble - 16 : nibble) << 12;
            int32_t sample = value >> shift;
            sample += (v.previous1 * kFilterCoef[filter][0] + v.previous2 * kFilterCoef[filter][1]) >> 6;
            v.previous2 = v.previous1;
            v.previous1 = sample;
            v.samples[i] = clamp16(sample);
        }

        if ((flags & 0x4u) != 0u)
            v.loopAddress = v.address;
        if ((flags & 0x1u) != 0u)
        {
            if ((flags & 0x2u) != 0u)
                v.address = v.loopAddress;
            else
            {
                v.active = false;
                reg(kRegEndx + kCoreStride * core) |= static_cast<uint16_t>(1u << voice);
                reg(kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voice) * 0x10u + 0x0Au) = 0u;
            }
        }
        else
        {
            v.address = (v.address + 8u) & 0xFFFFFu;
        }

        // 把下一个读取地址写回 NAX（libsd 会读它来追踪播放位置）
        const uint32_t nax = kVoiceAddrBase + 8u + kCoreStride * core + static_cast<uint32_t>(voice) * 0x0Cu;
        reg(nax) = static_cast<uint16_t>(v.address >> 16u);
        reg(nax + 2u) = static_cast<uint16_t>(v.address);
    }

    void IopSpu2::dmaWrite(int core, const uint8_t *source, uint32_t bytes)
    {
        if (!source || bytes == 0u)
            return;
        const uint32_t tsa = (static_cast<uint32_t>(reg(kRegTsa + kCoreStride * core)) << 16u) |
                             static_cast<uint32_t>(reg(kRegTsa + 2u + kCoreStride * core));
        uint32_t destination = (tsa * 2u) & (RamSize - 1u);
        uint32_t nonZero = 0u;
        for (uint32_t i = 0; i < bytes; ++i)
        {
            const uint8_t value = source[i];
            m_ram[(destination + i) & (RamSize - 1u)] = value;
            if (value != 0u)
                ++nonZero;
        }
        uint32_t next = (tsa + bytes / 2u) & 0xFFFFFu;
        reg(kRegTsa + kCoreStride * core) = static_cast<uint16_t>(next >> 16u);
        reg(kRegTsa + 2u + kCoreStride * core) = static_cast<uint16_t>(next);
        // PCSX2 DoDMAwrite：传输期间 0x400 置位、0x80 清零；完成时由 dmaComplete 翻转。
        reg(kRegStatX + kCoreStride * core) &= static_cast<uint16_t>(~0x0080u);
        reg(kRegStatX + kCoreStride * core) |= 0x0400u;
        ++m_stats.dmaTransfers;
        m_stats.dmaBytes += bytes;
        m_stats.dmaNonZeroBytes += nonZero;
    }

    void IopSpu2::dmaComplete(int core)
    {
        // 对齐 PCSX2 SPU2interruptDMA4：完成时清 0x400；自动 DMA 模式下置 0x80。
        const uint32_t attr = reg(kRegAttr + kCoreStride * core);
        reg(kRegStatX + kCoreStride * core) &= static_cast<uint16_t>(~0x0400u);
        if (((attr >> 4u) & 0x3u) != 0u)
            reg(kRegStatX + kCoreStride * core) |= 0x0080u;
    }

    void IopSpu2::advance(uint64_t iopCycles)
    {
        m_cycleCarry += iopCycles;
        // 一次最多补 8192 个样本，避免长时间暂停后卡死主循环
        constexpr uint64_t kMaxSamples = 8192u;
        uint64_t produced = 0u;
        while (m_cycleCarry >= CyclesPerSample && produced < kMaxSamples)
        {
            m_cycleCarry -= CyclesPerSample;
            mixSample();
            ++produced;
        }
        if (produced >= kMaxSamples)
            m_cycleCarry = 0;

        while (m_stats.samples >= m_reportCountdown)
        {
            m_reportCountdown += SampleRate;
            reportStats();
        }
    }

    void IopSpu2::mixSample()
    {
        int32_t mixLeft = 0;
        int32_t mixRight = 0;
        uint32_t activeVoices = 0u;

        for (int core = 0; core < 2; ++core)
        {
            int32_t coreLeft = 0;
            int32_t coreRight = 0;
            for (int voiceIndex = 0; voiceIndex < 24; ++voiceIndex)
            {
                Voice &voice = m_voices[core][voiceIndex];
                if (!voice.active)
                    continue;

                const uint32_t base = kVoiceParamBase + kCoreStride * core + static_cast<uint32_t>(voiceIndex) * 0x10u;
                const int16_t volumeLeft = static_cast<int16_t>(reg(base));
                const int16_t volumeRight = static_cast<int16_t>(reg(base + 2u));
                const uint32_t pitch = reg(base + 4u);
                if (pitch == 0u)
                {
                    // pitch=0 表示声部还没配置好，直接跳过避免卡在同一个采样
                    voice.active = false;
                    continue;
                }
                ++activeVoices;

                const int16_t sample = voice.samples[std::clamp(voice.index, 0, 27)];
                coreLeft += (static_cast<int32_t>(sample) * volumeLeft) >> 15;
                coreRight += (static_cast<int32_t>(sample) * volumeRight) >> 15;

                voice.step += static_cast<double>(pitch) / 4096.0;
                while (voice.step >= 1.0)
                {
                    voice.step -= 1.0;
                    ++voice.index;
                    if (voice.index >= 28)
                    {
                        voice.index = 0;
                        decodeBlock(core, voiceIndex);
                        if (!voice.active)
                            break;
                    }
                }
            }

            const uint16_t attBase = static_cast<uint16_t>(kRegMasterVolL + (core == 1 ? 0x28u : 0u));
            const int32_t masterLeft = static_cast<int16_t>(reg(attBase));
            const int32_t masterRight = static_cast<int16_t>(reg(attBase + 2u));
            mixLeft += (coreLeft * masterLeft) >> 15;
            mixRight += (coreRight * masterRight) >> 15;
        }

        const int16_t left = clamp16(mixLeft);
        const int16_t right = clamp16(mixRight);
        m_stats.peak = std::max<int32_t>(m_stats.peak, std::max(std::abs(static_cast<int32_t>(left)),
                                                               std::abs(static_cast<int32_t>(right))));
        m_stats.activeVoices = activeVoices;
        ++m_stats.samples;
        pushSample(left, right);
    }

    void IopSpu2::pushSample(int16_t left, int16_t right)
    {
        std::lock_guard<std::mutex> lock(m_ringMutex);
        const size_t capacityFrames = m_ring.size() / 2u;
        if (m_ringCount >= capacityFrames)
        {
            // 覆盖最旧的一帧，保证不会因为宿主没取数据而阻塞
            const size_t tail = (m_ringHead + capacityFrames - m_ringCount) % capacityFrames;
            m_ring[tail * 2u] = left;
            m_ring[tail * 2u + 1u] = right;
            ++m_ringHead %= capacityFrames;
            return;
        }
        const size_t slot = (m_ringHead + m_ringCount) % capacityFrames;
        m_ring[slot * 2u] = left;
        m_ring[slot * 2u + 1u] = right;
        ++m_ringCount;
    }

    size_t IopSpu2::drain(int16_t *destination, size_t maxFrames)
    {
        std::lock_guard<std::mutex> lock(m_ringMutex);
        const size_t capacityFrames = m_ring.size() / 2u;
        const size_t frames = std::min(maxFrames, m_ringCount);
        for (size_t i = 0; i < frames; ++i)
        {
            const size_t slot = m_ringHead;
            destination[i * 2u] = m_ring[slot * 2u];
            destination[i * 2u + 1u] = m_ring[slot * 2u + 1u];
            m_ringHead = (m_ringHead + 1u) % capacityFrames;
        }
        m_ringCount -= frames;
        return frames;
    }

    void IopSpu2::reportStats()
    {
        const uint64_t dmaPerSecond = m_stats.dmaTransfers - m_lastDmaTransfers;
        m_lastDmaTransfers = m_stats.dmaTransfers;
        std::cerr << "[spu2] stat t=" << (m_stats.samples / SampleRate)
                  << " dma/s=" << dmaPerSecond
                  << "s keyon=" << m_stats.keyons
                  << " keyoff=" << m_stats.keyoffs
                  << " active=" << m_stats.activeVoices
                  << " peak=" << m_stats.peak
                  << " dma=" << m_stats.dmaTransfers
                  << " dmaBytes=" << m_stats.dmaBytes
                  << " dmaNz=" << m_stats.dmaNonZeroBytes
                  << " attr0=0x" << std::hex << reg(kRegAttr) << std::dec
                  << std::endl;
        m_stats.peak = 0;
    }
}
