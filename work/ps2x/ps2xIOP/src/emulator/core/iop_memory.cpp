#include "iop_memory.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace ps2x::iop::detail
{
    uint32_t g_dbgIopPc = 0u;
    uint32_t g_dbgIopRa = 0u;
    std::atomic<uint32_t> g_sksoundTickHits{0u};

    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;

        // SIO2 的 DMA11（IOP -> SIO2）与 DMA12（SIO2 -> IOP）
        constexpr uint32_t kDmaSio2InMadr = 0x1F801540u;
        constexpr uint32_t kDmaSio2InChcr = 0x1F801548u;
        constexpr uint32_t kDmaSio2OutMadr = 0x1F801550u;
        constexpr uint32_t kDmaSio2OutChcr = 0x1F801558u;
        constexpr int kDmaIrq = 3;

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }

        // 记忆卡排查探针：只读，只打印 IOP 侧对 SIO2 寄存器窗（0x1F808240-0x1F8082BF）
        // 和 DMA11/DMA12 通道寄存器的访问。用来确认 mc2man 是否真的走到 SIO2 硬件这一层。
        bool iopHwTraceEnabled()
        {
            static const bool enabled = []
            {
                const char *value = std::getenv("PS2X_IOPHW");
                return value != nullptr && value[0] != '\0' && value[0] != '0';
            }();
            return enabled;
        }

        bool isSio2Window(uint32_t address)
        {
            return address >= 0x1F808200u && address <= 0x1F8082BFu;
        }

        void traceIopHw(bool write, uint32_t address, uint32_t value)
        {
            constexpr uint32_t kSio2TraceLimit = 400u;
            constexpr uint32_t kDmaTraceLimit = 24u;
            static uint32_t s_sio2Count = 0u;
            static uint32_t s_dmaCount = 0u;

            // SEND1/SEND2 只是端口控制字，每条命令都写 8 次，纯噪声，跳过。
            if (address >= 0x1F808240u && address < 0x1F808260u)
                return;

            if (isSio2Window(address))
            {
                if (s_sio2Count >= kSio2TraceLimit)
                    return;
                ++s_sio2Count;
                std::cerr << "[iophw] " << (write ? "w" : "r") << " addr=0x" << std::hex << address
                          << " val=0x" << value << std::dec << " n=" << s_sio2Count << std::endl;
                return;
            }

            const bool isDmaChannel = address >= 0x1F801548u && address <= 0x1F801558u;
            if (isDmaChannel && write && (value & 0x01000000u) != 0u)
            {
                if (s_dmaCount >= kDmaTraceLimit)
                    return;
                ++s_dmaCount;
                std::cerr << "[iophw] dma" << (address == 0x1F801548u ? 11 : 12)
                          << " start chcr=0x" << std::hex << value
                          << " n=" << std::dec << s_dmaCount << std::endl;
            }
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        m_sio2.setInterruptHandler([this](int irq)
                                   {
                                       // SIO2 的中断在真实硬件上走 INTC 0x1070 的 bit17。
                                       // 这里和 DMA 中断保持一致：直接交给上层派发到 guest 的
                                       // RegisterIntrHandler 处理函数，不额外触发 CPU 异常。
                                       if (m_interruptSink)
                                           m_interruptSink(irq);
                                   });
        reset();
    }

    void IopMemory::openMemoryCards(const std::string &port0, const std::string &port1)
    {
        m_sio2.openMemoryCards(port0, port1);
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_heapCursor = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart.reset();
        m_sio2.reset();
        m_spu2.reset();
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        return address & 0x1FFFFFFFu;
    }

    uint8_t IopMemory::read8(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        if (phys == 0x1F808264u)
            return m_sio2.readData();
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys >= Spu2Base && phys + 1u < Spu2Base + 0x800u)
        {
            const uint32_t offset = phys - Spu2Base;
            const uint16_t value = m_spu2.read16(offset);
            if (offset >= 0x180u && offset != 0x78Au)
            {
                static std::atomic<uint32_t> s_spu16Reads{0u};
                const uint32_t n = s_spu16Reads.fetch_add(1u) + 1u;
                if (n <= 160u || (n % 4000u) == 0u)
                {
                    std::cerr << "[spu2] r16 n=" << n << " reg=0x" << std::hex << offset
                              << " val=0x" << value
                              << " pc=0x" << g_dbgIopPc
                              << " ra=0x" << g_dbgIopRa << std::dec << std::endl;
                }
            }
            return value;
        }
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        if (phys == 0x1F808260u)
        {
            m_sio2.writeData(value);
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys >= Spu2Base && phys + 1u < Spu2Base + 0x800u)
        {
            static std::atomic<uint32_t> s_spu16Writes{0u};
            const uint32_t n = s_spu16Writes.fetch_add(1u) + 1u;
            if (n <= 200u || (n % 1000u) == 0u)
            {
                std::cerr << "[spu2] w16 n=" << n << " reg=0x" << std::hex << (phys - Spu2Base)
                          << " val=0x" << value
                          << " pc=0x" << g_dbgIopPc
                          << " ra=0x" << g_dbgIopRa << std::dec << std::endl;
            }
            m_spu2.write16(phys - Spu2Base, value);
            return;
        }
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        // 探针：SKSOUND 的命令处理器表（模块基址 0x5b300 + 0x1750，16 项）。
        if (phys >= 0x5CA50u && phys < 0x5CA94u)
        {
            static std::atomic<uint32_t> s_handlerWrites{0u};
            const uint32_t n = s_handlerWrites.fetch_add(1u) + 1u;
            if (n <= 80u)
            {
                std::cerr << "[sksound:table] n=" << n
                          << " addr=0x" << std::hex << phys
                          << " val=0x" << value
                          << " pc=0x" << g_dbgIopPc
                          << " ra=0x" << g_dbgIopRa << std::dec << std::endl;
            }
        }
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
            // 音频排查探针：EE 侧大块写入 IOP 内存（SIF 传输）时，记录落地地址与大小，
            // 用来判断 BGM 的 ADPCM/PCM 数据到底有没有跨过 SIF 到达 IOP。
            if (size >= 0x400u)
            {
                static uint32_t s_bulkWrites = 0u;
                const uint32_t n = ++s_bulkWrites;
                if (n <= 40u || (n % 200u) == 0u)
                {
                    uint32_t nonZero = 0u;
                    const uint8_t *bytes = static_cast<const uint8_t *>(source);
                    for (size_t i = 0; i < size; ++i)
                    {
                        if (bytes[i] != 0u)
                            ++nonZero;
                    }
                    std::cerr << "[iopwr] n=" << n << " dst=0x" << std::hex << phys
                              << " size=0x" << size << " nz=" << std::dec << nonZero
                              << std::endl;
                }
            }
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        uint32_t result = 0u;
        if (address == kDmaSpu0Chcr || address == kDmaSpu1Chcr)
        {
            const auto entry = m_hardware.find(address);
            const uint32_t chcr = (entry != m_hardware.end()) ? entry->second : 0u;
            static std::atomic<uint32_t> s_chcrReads{0u};
            const uint32_t n = s_chcrReads.fetch_add(1u) + 1u;
            if (n <= 120u || (n % 4000u) == 0u)
            {
                std::cerr << "[dma] chcrRead n=" << n << " addr=0x" << std::hex << address
                          << " val=0x" << chcr
                          << " pc=0x" << g_dbgIopPc << " ra=0x" << g_dbgIopRa
                          << std::dec << std::endl;
            }
        }
        if (address >= Spu2Base && address + 3u < Spu2Base + 0x800u)
        {
            result = m_spu2.read32(address - Spu2Base);
            if (iopHwTraceEnabled())
                traceIopHw(false, address, result);
            return result;
        }
        if (Sio2Device::handlesAddress(address))
        {
            result = m_sio2.read32(address);
            if (iopHwTraceEnabled())
                traceIopHw(false, address, result);
            return result;
        }

        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
        {
            result = value->second;
        }
        else
        {
            switch (address)
            {
            case 0x1F801070u:
                result = m_interruptStatus;
                break;
            case 0x1F801074u:
                result = m_interruptMask;
                break;
            case 0x1F801078u:
                result = m_interruptControl;
                break;
            default:
                break;
            }
        }
        // SPU2 取证：记录对 SPU2 窗口的读（轮询状态时会疯狂重复同一个地址）。
        if ((address >= 0x1F801C00u && address < 0x1F801E00u) || (address >= Spu2Base && address < Spu2End))
        {
            static std::atomic<uint32_t> s_spuReads{0u};
            const uint32_t n = s_spuReads.fetch_add(1u) + 1u;
            if (n <= 400u || (n % 5000u) == 0u)
            {
                std::cerr << "[spu2] r n=" << n << " addr=0x" << std::hex << address
                          << " val=0x" << result << std::dec << std::endl;
            }
        }
        if (iopHwTraceEnabled())
            traceIopHw(false, address, result);
        return result;
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        if (iopHwTraceEnabled())
            traceIopHw(true, address, value);

        if (address == kDmaSpu0Chcr || address == kDmaSpu1Chcr)
        {
            static std::atomic<uint32_t> s_chcrWrites{0u};
            const uint32_t n = s_chcrWrites.fetch_add(1u) + 1u;
            if (n <= 120u || (n % 2000u) == 0u)
            {
                std::cerr << "[dma] chcrWrite n=" << n << " addr=0x" << std::hex << address
                          << " val=0x" << value
                          << " pc=0x" << g_dbgIopPc << " ra=0x" << g_dbgIopRa
                          << std::dec << std::endl;
            }
        }

        if (Sio2Device::handlesAddress(address))
        {
            m_sio2.write32(address, value);
            return;
        }

        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        // SPU2 取证：libsd 用 KSEG1(0xBF801C00) 访问寄存器、0xBF900000 访问 2MB SPU RAM，
        // 物理地址都落到这两个窗口。先确认它到底有没有在写，写的是什么。
        if ((address >= 0x1F801C00u && address < 0x1F801E00u) || (address >= Spu2Base && address < Spu2End))
        {
            static std::atomic<uint64_t> s_spuWrites{0u};
            const uint64_t n = s_spuWrites.fetch_add(1u) + 1u;
            if (n <= 240u || (n % 2000u) == 0u)
            {
                std::cerr << "[spu2] w n=" << n << " addr=0x" << std::hex << address
                          << " val=0x" << value << std::dec << std::endl;
            }
            if (n <= 60000u)
            {
                static std::FILE *s_spuTrace = nullptr;
                if (!s_spuTrace)
                    s_spuTrace = std::fopen("/tmp/ps2x_spuwrite.log", "w");
                if (s_spuTrace)
                    std::fprintf(s_spuTrace, "%llu %08x %08x\n",
                                 static_cast<unsigned long long>(n), address, value);
            }
        }
        // 取证：每 80 万次硬件访问把整块 IOP RAM(2MB) 落盘一次（最多 12 份），
        // 用来离线找合成器/流式缓冲里的 PCM/ADPCM 数据。
        {
            static std::atomic<uint32_t> s_hwOps{0u};
            const uint32_t op = s_hwOps.fetch_add(1u) + 1u;
            if ((op % 800000u) == 0u)
            {
                static std::atomic<uint32_t> s_ramDumps{0u};
                const uint32_t index = s_ramDumps.fetch_add(1u);
                if (index < 12u)
                {
                    char path[64];
                    std::snprintf(path, sizeof(path), "/tmp/ps2x_iopram_%02u.bin", index);
                    if (std::FILE *f = std::fopen(path, "wb"))
                    {
                        std::fwrite(m_ram.data(), 1u, RamSize, f);
                        std::fclose(f);
                    }
                    std::cerr << "[iopram] dump=" << index << " atHwOps=" << op << std::endl;
                }
            }
        }
        if (address >= Spu2Base && address + 3u < Spu2Base + 0x800u)
        {
            m_spu2.write32(address - Spu2Base, value);
            return;
        }

        m_hardware[address] = value;

        if ((address == kDmaSio2InChcr || address == kDmaSio2OutChcr) && (value & kDmaStart) != 0u)
        {
            runSio2Dma(address == kDmaSio2OutChcr);
            return;
        }

        if ((address != kDmaSpu0Chcr && address != kDmaSpu1Chcr) || (value & kDmaStart) == 0u)
            return;

        const bool secondCore = address == kDmaSpu1Chcr;
        {
            // SPU2 取证：SPU DMA 每次启动都记一笔（madr/bcr 直接决定传到 SPU RAM 的哪一块）。
            const uint32_t madrAddress = address - 8u;
            uint32_t madr = 0u;
            uint32_t bcr = 0u;
            if (const auto e = m_hardware.find(madrAddress); e != m_hardware.end())
                madr = e->second;
            if (const auto e = m_hardware.find(madrAddress + 4u); e != m_hardware.end())
                bcr = e->second;
            static std::atomic<uint32_t> s_spuDmaStarts{0u};
            const uint32_t n = s_spuDmaStarts.fetch_add(1u) + 1u;
            if (n <= 120u || (n % 500u) == 0u)
            {
                std::cerr << "[spu2] dmaStart n=" << n << " core=" << (secondCore ? 1 : 0)
                          << " chcr=0x" << std::hex << value << " madr=0x" << madr
                          << " bcr=0x" << bcr << " pc=0x" << g_dbgIopPc
                          << " ra=0x" << g_dbgIopRa << std::dec << " ram=0x" << std::hex
                          << m_ram[madr & (RamSize - 1u)] << std::dec << std::endl;
            }
            // 把 SPU DMA 的源数据抽样落盘（前 200 次 + 之后每 100 次），
            // 用于离线判断它是不是 SPU2 ADPCM / PCM。
            const bool captureDma = n <= 200u || (n % 100u) == 0u;
            if (captureDma && n <= 700000u)
            {
                static std::FILE *s_dmaBin = nullptr;
                static std::FILE *s_dmaIdx = nullptr;
                if (!s_dmaBin)
                {
                    s_dmaBin = std::fopen("/tmp/ps2x_spudma.bin", "wb");
                    s_dmaIdx = std::fopen("/tmp/ps2x_spudma.idx", "w");
                }
                const uint32_t words = bcr & 0xFFFFu;
                const uint32_t blocks = bcr >> 16u;
                uint32_t bytes = words * blocks * 4u;
                if (bytes > 0x10000u)
                    bytes = 0x10000u;
                if (bytes == 0)
                    bytes = 0x100u;
                if (s_dmaBin)
                {
                    std::fwrite(m_ram.data() + (madr & (RamSize - 1u)), 1u, bytes, s_dmaBin);
                    std::fflush(s_dmaBin);
                }
                if (s_dmaIdx)
                {
                    std::fprintf(s_dmaIdx, "%u %08x %08x %u\n", n, madr, bcr, bytes);
                    std::fflush(s_dmaIdx);
                }
                // 只要源数据出现过非零字节，就单独打一条（说明合成器/流式管线真的在产出数据）。
                static std::atomic<uint32_t> s_nonZeroCount{0u};
                const uint8_t *src = m_ram.data() + (madr & (RamSize - 1u));
                uint32_t nz = 0u;
                for (uint32_t i = 0; i < bytes; ++i)
                {
                    if (src[i] != 0u)
                        ++nz;
                }
                if (nz != 0u && s_nonZeroCount.fetch_add(1u) < 60u)
                {
                    std::cerr << "[spu2] dmaNonZero n=" << n << " madr=0x" << std::hex << madr
                              << " bcr=0x" << bcr << " bytes=" << std::dec << bytes
                              << " nonzero=" << nz << " head=";
                    for (uint32_t i = 0; i < 16u && i < bytes; ++i)
                        std::cerr << std::hex << (src[i] < 16u ? "0" : "") << static_cast<uint32_t>(src[i]);
                    std::cerr << std::dec << std::endl;
                }
            }
        }
        // 保留 start 位：真实硬件（以及 PCSX2 psxDma4）在传输完成前 CHCR.start 一直为 1。
        // 之前在这里立刻清零，guest 的“等 DMA 传完”判断永远成立，导致回声/输出线程空转。
        m_hardware[address] = value;

        const uint32_t madrAddress = address - 8u;
        uint32_t madr = 0u;
        if (const auto entry = m_hardware.find(madrAddress); entry != m_hardware.end())
            madr = entry->second;
        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        uint32_t blockControl = 0u;
        if (const auto current = m_hardware.find(blockControlAddress); current != m_hardware.end())
            blockControl = current->second;
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;

        // 真正把 IOP RAM 的数据搬进 SPU2 声音 RAM（之前只写状态位，数据全丢）。
        {
            const uint32_t offset = madr & (RamSize - 1u);
            // PCSX2 IopDma.cpp：size 是 16bit 字数，字节数 = size * 2（之前按 *4 多传了一倍）。
            uint64_t bytes = transferWords * 2u;
            bytes = std::min<uint64_t>(bytes, RamSize - offset);
            m_spu2.dmaWrite(secondCore ? 1 : 0, m_ram.data() + offset, static_cast<uint32_t>(bytes));
        }

        // PCSX2 SPU2 Dma.cpp：CYCLES_PER_WORD = 24，整个传输按字数计时完成后才发中断并清 start。
        m_dmaStart = DmaStart{
            secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
            std::max<uint64_t>(transferWords * 24u, 24u),
            address,
        };
    }

    void IopMemory::runSio2Dma(bool outbound)
    {
        const uint32_t base = outbound ? kDmaSio2OutMadr : kDmaSio2InMadr;
        const uint32_t chcrAddress = outbound ? kDmaSio2OutChcr : kDmaSio2InChcr;

        uint32_t madr = 0u;
        if (const auto entry = m_hardware.find(base); entry != m_hardware.end())
            madr = entry->second;

        uint32_t bcr = 0u;
        if (const auto entry = m_hardware.find(base + 4u); entry != m_hardware.end())
            bcr = entry->second;

        const uint32_t blocks = std::max<uint32_t>(bcr >> 16u, 1u);
        const uint32_t blockBytes = (bcr & 0xFFFFu) * 4u;
        const uint32_t totalBytes = blocks * blockBytes;

        if (outbound)
        {
            for (uint32_t i = 0; i < totalBytes; ++i)
            {
                m_ram[madr & (RamSize - 1u)] = m_sio2.readData();
                ++madr;
            }
        }
        else
        {
            m_sio2.setDmaBlockSize(blockBytes);
            for (uint32_t i = 0; i < totalBytes; ++i)
            {
                m_sio2.writeData(m_ram[madr & (RamSize - 1u)]);
                ++madr;
            }
        }

        m_hardware[base] = madr;
        if (const auto entry = m_hardware.find(chcrAddress); entry != m_hardware.end())
            entry->second &= ~kDmaStart;

        m_dmaStart = DmaStart{kDmaIrq, std::max<uint64_t>(totalBytes, 64u)};
        if (iopHwTraceEnabled())
            std::cerr << "[iophw] sio2 dma" << (outbound ? 12 : 11) << " bytes=" << totalBytes
                      << std::endl;
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        std::optional<DmaStart> result = m_dmaStart;
        m_dmaStart.reset();
        return result;
    }

    void IopMemory::completeDma(uint32_t chcrAddress)
    {
        if (chcrAddress == 0u)
            return;
        if (const auto entry = m_hardware.find(chcrAddress); entry != m_hardware.end())
            entry->second &= ~kDmaStart;
        if (chcrAddress == kDmaSpu0Chcr || chcrAddress == kDmaSpu1Chcr)
            m_spu2.dmaComplete(chcrAddress == kDmaSpu1Chcr ? 1 : 0);
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        if (fixed)
        {
            const uint32_t address = *fixed;
            if (address < HeapBase || address + size > HeapLimit)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
            m_allocations.push_back({address, size});
            markOwned(address, size);
            return address;
        }

        uint32_t candidate = alignUp(m_heapCursor, alignment);
        for (;;)
        {
            bool overlap = false;
            for (const auto &block : m_allocations)
            {
                if (candidate < block.address + block.size && block.address < candidate + size)
                {
                    candidate = alignUp(block.address + block.size, alignment);
                    overlap = true;
                    break;
                }
            }
            if (!overlap)
                break;
        }
        if (candidate > HeapLimit || size > HeapLimit - candidate)
            return 0u;
        m_allocations.push_back({candidate, size});
        markOwned(candidate, size);
        m_heapCursor = std::max(m_heapCursor, candidate + size);
        return candidate;
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        return m_heapCursor < HeapLimit ? HeapLimit - m_heapCursor : 0u;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }
}
