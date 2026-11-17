#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace ps2x::iop::detail
{
    // 最小可用的 SPU2：寄存器窗 + 2MB 声音 RAM + DMA 落盘 + 24x2 个 ADPCM 声部 + 48kHz 混音。
    // 目标只有一个：让 guest 的 libsd/声音驱动按真实硬件的方式跑起来并能出声。
    class IopSpu2
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t RegSize = 0x800u;
        static constexpr uint32_t SampleRate = 48000u;
        static constexpr uint32_t CyclesPerSample = 768u; // 36.864MHz / 48kHz

        struct Stats
        {
            uint64_t keyons = 0;
            uint64_t keyoffs = 0;
            uint64_t dmaTransfers = 0;
            uint64_t dmaBytes = 0;
            uint64_t dmaNonZeroBytes = 0;
            uint64_t samples = 0;
            int32_t peak = 0;
            uint32_t activeVoices = 0;
        };

        void reset();

        void setInterruptSink(std::function<void(int)> sink) { m_interruptSink = std::move(sink); }

        [[nodiscard]] uint16_t read16(uint32_t offset) const;
        void write16(uint32_t offset, uint16_t value);

        [[nodiscard]] uint32_t read32(uint32_t offset) const
        {
            return static_cast<uint32_t>(read16(offset)) |
                   (static_cast<uint32_t>(read16(offset + 2u)) << 16u);
        }
        void write32(uint32_t offset, uint32_t value)
        {
            write16(offset, static_cast<uint16_t>(value));
            write16(offset + 2u, static_cast<uint16_t>(value >> 16u));
        }

        // DMA ch4/ch7 把 IOP RAM 的数据搬进声音 RAM（TSA 以 16bit 为单位）。
        void dmaWrite(int core, const uint8_t *source, uint32_t bytes);
        // DMA 实际完成（对齐 PCSX2 SPU2interruptDMA4 对 STATX 的处理）。
        void dmaComplete(int core);

        // 按 IOP 周期推进混音。
        void advance(uint64_t iopCycles);

        // 取走已生成的立体声样本（交错 int16），返回实际帧数。
        size_t drain(int16_t *destination, size_t maxFrames);

        [[nodiscard]] const Stats &stats() const noexcept { return m_stats; }

    private:
        struct Voice
        {
            bool active = false;
            bool loopRepeat = false;
            uint32_t address = 0;   // 当前 ADPCM 块地址（16bit 字单位）
            uint32_t loopAddress = 0;
            int16_t samples[28]{};
            int index = 0;
            double step = 0.0;
            int32_t previous1 = 0;
            int32_t previous2 = 0;
        };

        void keyOn(int core, uint32_t mask);
        void keyOff(int core, uint32_t mask);
        void startVoice(int core, int voice);
        void decodeBlock(int core, int voice);
        void mixSample();
        void pushSample(int16_t left, int16_t right);
        void reportStats();

        [[nodiscard]] uint16_t &reg(uint32_t offset) { return m_registers[(offset >> 1u) & (RegSize / 2u - 1u)]; }
        [[nodiscard]] uint16_t reg(uint32_t offset) const { return m_registers[(offset >> 1u) & (RegSize / 2u - 1u)]; }

        std::vector<uint8_t> m_ram = std::vector<uint8_t>(RamSize);
        std::vector<uint16_t> m_registers = std::vector<uint16_t>(RegSize / 2u);
        Voice m_voices[2][24];
        std::mutex m_ringMutex;
        std::vector<int16_t> m_ring = std::vector<int16_t>(SampleRate * 2u * 2u); // 2 秒立体声
        size_t m_ringHead = 0;
        size_t m_ringCount = 0;
        uint64_t m_cycleCarry = 0;
        uint32_t m_irqInfo = 0;
        uint32_t m_irqLastAddress[2]{};
        uint64_t m_reportCountdown = SampleRate;
        uint64_t m_lastDmaTransfers = 0;
        Stats m_stats;
        std::function<void(int)> m_interruptSink;
    };
}
