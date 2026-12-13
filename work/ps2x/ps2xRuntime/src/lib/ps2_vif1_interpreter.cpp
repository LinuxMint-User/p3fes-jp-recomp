// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include "runtime/ps2_probe_stats.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    // [M2 3D 诊断] VIF1 命令流计数，2 秒一次的 [3d] 摘要读取。
    struct VifProbeCounters
    {
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> bytes{0};
        std::atomic<uint64_t> mscal{0};
        std::atomic<uint64_t> mscnt{0};
        std::atomic<uint64_t> mpg{0};
        std::atomic<uint64_t> mpgBytes{0};
        std::atomic<uint64_t> directBytes{0};
        std::atomic<uint64_t> unpack{0};
    };
    VifProbeCounters g_vifProbe;

    // [PROBE] TODO(remove) PS2X_VU0_PROBE=1：VIF0（EE→VU0）命令流。用途：确认游戏是否
    // 通过 VIF0 装载/启动 VU0 微程序（当前 MSCAL/MSCNT 未实现，解析到即停）。
    bool vu0ProbeEnabled()
    {
        static const bool enabled = std::getenv("PS2X_VU0_PROBE") != nullptr;
        return enabled;
    }

    struct Vu0Vif0Counters
    {
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> bytes{0};
        std::atomic<uint64_t> mpg{0};
        std::atomic<uint64_t> mscal{0};
        std::atomic<uint64_t> mscnt{0};
        std::atomic<uint64_t> unpack{0};
    };
    Vu0Vif0Counters g_vu0Vif0;

    constexpr uint8_t kGifFmtImage = 2u;

    // [PROBE] PS2X_VIF1_DUMPUNPACK=1：按“签名”打印 VIF1 UNPACK 参数（格式/掩码/CL/WL/模式/源数据）。
    // 同一签名只打印首次出现（附首个源数据 16 字节与全局序号），避免 30000 条上限把 3D 场景截掉。
    bool vifUnpackDumpEnabled()
    {
        static const bool enabled = std::getenv("PS2X_VIF1_DUMPUNPACK") != nullptr;
        return enabled;
    }

    struct VifUnpackSignature
    {
        uint64_t key;
        uint64_t mask;
        uint32_t count;
        uint8_t src[16];
    };
    constexpr uint32_t kUnpackSigCapacity = 512u;
    VifUnpackSignature g_unpackSigs[kUnpackSigCapacity];
    uint32_t g_unpackSigUsed = 0u;
    uint64_t g_unpackTotal = 0u;
    bool g_unpackSigFullReported = false;

    void logVifUnpack(uint32_t maskFlag, uint32_t vn, uint32_t vl, uint32_t num,
                      uint32_t imm, uint32_t dest, uint32_t cl, uint32_t wl, uint32_t stcycl,
                      uint32_t mode, uint32_t mask, uint32_t bytes,
                      const uint8_t *src, uint32_t srcAvailable, uint32_t srcAddr)
    {
        if (!vifUnpackDumpEnabled())
            return;
        const uint64_t key = static_cast<uint64_t>(dest & 0x3FFu) |
                             (static_cast<uint64_t>(maskFlag) << 10) |
                             (static_cast<uint64_t>(vn) << 11) |
                             (static_cast<uint64_t>(vl) << 13) |
                             (static_cast<uint64_t>(num) << 15) |
                             (static_cast<uint64_t>(mode) << 23) |
                             (static_cast<uint64_t>(stcycl) << 25) |
                             (static_cast<uint64_t>((imm >> 14) & 1u) << 41);
        const uint64_t keyMask = mask;
        const uint64_t n = g_unpackTotal++;
        const uint32_t srcBytes = (bytes < 16u) ? bytes : 16u;

        uint32_t slot = kUnpackSigCapacity;
        for (uint32_t i = 0; i < g_unpackSigUsed; ++i)
        {
            if (g_unpackSigs[i].key == key && g_unpackSigs[i].mask == keyMask)
            {
                slot = i;
                break;
            }
        }
        VifUnpackSignature *entry = nullptr;
        uint32_t sigIndex = slot;
        if (slot < kUnpackSigCapacity)
        {
            entry = &g_unpackSigs[slot];
            ++entry->count;
            // 每 512 次重放一次源数据快照，覆盖后出现的场景（比如 3D），不刷屏。
            if ((entry->count & 0x1FFu) != 0u)
                return;
        }
        else
        {
            if (g_unpackSigUsed >= kUnpackSigCapacity)
            {
                if (!g_unpackSigFullReported)
                {
                    g_unpackSigFullReported = true;
                    std::fprintf(stderr, "[vif:unpack] signature table full (%u)\n",
                                 kUnpackSigCapacity);
                }
                return;
            }
            sigIndex = g_unpackSigUsed++;
            entry = &g_unpackSigs[sigIndex];
            entry->key = key;
            entry->mask = keyMask;
            entry->count = 1u;
        }

        std::memset(entry->src, 0, sizeof(entry->src));
        if (src && srcAvailable >= srcBytes)
            std::memcpy(entry->src, src, srcBytes);

        char hex[33] = {};
        static const char *digits = "0123456789abcdef";
        for (uint32_t i = 0; i < 16u; ++i)
        {
            hex[i * 2u] = digits[(entry->src[i] >> 4) & 0xFu];
            hex[i * 2u + 1u] = digits[entry->src[i] & 0xFu];
        }
        if (srcAddr == 0xFFFFFFFFu)
            std::fprintf(stderr,
                         "[vif:unpack] sig=%u cnt=%u n=%llu m=%u vn=%u vl=%u num=%u imm=0x%04x "
                         "dest=0x%03x cl=%u wl=%u stcycl=0x%04x mode=%u mask=%08x bytes=%u "
                         "srcAddr=na src=%s\n",
                         sigIndex, entry->count, static_cast<unsigned long long>(n), maskFlag, vn,
                         vl, num, imm, dest, cl, wl, stcycl, mode, mask, bytes, hex);
        else
            std::fprintf(stderr,
                         "[vif:unpack] sig=%u cnt=%u n=%llu m=%u vn=%u vl=%u num=%u imm=0x%04x "
                         "dest=0x%03x cl=%u wl=%u stcycl=0x%04x mode=%u mask=%08x bytes=%u "
                         "srcAddr=0x%x src=%s\n",
                         sigIndex, entry->count, static_cast<unsigned long long>(n), maskFlag, vn,
                         vl, num, imm, dest, cl, wl, stcycl, mode, mask, bytes, srcAddr, hex);
    }

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    // [PROBE] TODO(remove) PS2X_VU0_PROBE=1
    if (vu0ProbeEnabled())
    {
        const uint64_t n = g_vu0Vif0.calls.fetch_add(1u, std::memory_order_relaxed) + 1u;
        g_vu0Vif0.bytes.fetch_add(sizeBytes, std::memory_order_relaxed);
        if (n == 1u || (n % 600u) == 0u)
        {
            std::fprintf(stderr,
                         "[vif0] n=%llu bytes=%llu mpg=%llu mscal=%llu mscnt=%llu unpack=%llu\n",
                         static_cast<unsigned long long>(n),
                         static_cast<unsigned long long>(sizeBytes),
                         static_cast<unsigned long long>(g_vu0Vif0.mpg.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_vu0Vif0.mscal.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_vu0Vif0.mscnt.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_vu0Vif0.unpack.load(std::memory_order_relaxed)));
        }
    }

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            if (vu0ProbeEnabled())
            {
                const uint64_t n = g_vu0Vif0.mpg.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (n <= 8u)
                {
                    std::fprintf(stderr, "[vif0:mpg] n=%llu dest=0x%x instrs=%u\n",
                                 static_cast<unsigned long long>(n), destAddr, instructionCount);
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF || opcode == VIF_MSCNT)
        {
            // [PROBE] TODO(remove) PS2X_VU0_PROBE=1：当前 VIF0 不启动 VU0 微程序。
            // 只记录并按原行为停止解析本包（与改动前一致），不改变 guest 行为。
            if (vu0ProbeEnabled())
            {
                Vu0Vif0Counters &c = g_vu0Vif0;
                const uint64_t n = (opcode == VIF_MSCNT
                                        ? c.mscnt.fetch_add(1u, std::memory_order_relaxed)
                                        : c.mscal.fetch_add(1u, std::memory_order_relaxed)) +
                                   1u;
                if (n <= 8u)
                {
                    std::fprintf(stderr, "[vif0:start] n=%llu op=0x%x imm=0x%x\n",
                                 static_cast<unsigned long long>(n), opcode, imm);
                }
            }
            break;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            if (vu0ProbeEnabled())
                g_vu0Vif0.unpack.fetch_add(1u, std::memory_order_relaxed);
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    g_vifProbe.calls.fetch_add(1, std::memory_order_relaxed);
    g_vifProbe.bytes.fetch_add(sizeBytes, std::memory_order_relaxed);

    // [PROBE] UNPACK 源数据的 guest 物理地址基址，用于和 PCSX2 EE RAM 同地址对照。
    uint32_t guestBase = 0xFFFFFFFFu;
    if (data >= m_rdram && data < m_rdram + PS2_RAM_SIZE)
        guestBase = static_cast<uint32_t>(data - m_rdram);
    else if (data >= m_scratchpad && data < m_scratchpad + PS2_SCRATCHPAD_SIZE)
        guestBase = PS2_SCRATCHPAD_BASE + static_cast<uint32_t>(data - m_scratchpad);

    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, availableQw);
            std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
            std::memcpy(imagePacket.data() + 16u, data + pos, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2, imagePacket.data(), static_cast<uint32_t>(imagePacket.size()), true, m_vif1PendingPath2DirectHl);

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            if (vifUnpackDumpEnabled())
                std::fprintf(stderr, "[vif:stcycl] cl=%u wl=%u\n", imm & 0xFFu, (imm >> 8) & 0xFFu);
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            if (vifUnpackDumpEnabled())
                std::fprintf(stderr, "[vif:stmod] mode=%u\n", vif1_regs.mode);
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            g_vifProbe.mscal.fetch_add(1, std::memory_order_relaxed);
            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            g_vifProbe.mscnt.fetch_add(1, std::memory_order_relaxed);
            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            if (vifUnpackDumpEnabled())
                std::fprintf(stderr, "[vif:stmask] 0x%08x\n", maskValue);
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            if (vifUnpackDumpEnabled())
                std::fprintf(stderr, "[vif:strow] %08x %08x %08x %08x\n",
                             vif1_regs.row[0], vif1_regs.row[1],
                             vif1_regs.row[2], vif1_regs.row[3]);
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            if (vifUnpackDumpEnabled())
                std::fprintf(stderr, "[vif:stcol] %08x %08x %08x %08x\n",
                             vif1_regs.col[0], vif1_regs.col[1],
                             vif1_regs.col[2], vif1_regs.col[3]);
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            g_vifProbe.mpg.fetch_add(1, std::memory_order_relaxed);
            g_vifProbe.mpgBytes.fetch_add(mpgBytes, std::memory_order_relaxed);
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0)
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                    markVU1CodeModified();
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;
            g_vifProbe.directBytes.fetch_add(static_cast<uint64_t>(qwCount) * 16ull, std::memory_order_relaxed);

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                submitGifPacket(GifPathId::Path2, data + pos, qwCount * 16, true, directHl);

                const uint32_t pendingImageQw = pendingGifImageQwc(data + pos, qwCount * 16u);
                if (pendingImageQw != 0u)
                {
                    m_vif1PendingPath2ImageQwc = pendingImageQw;
                    m_vif1PendingPath2DirectHl = directHl;
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            g_vifProbe.unpack.fetch_add(1, std::memory_order_relaxed);
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            logVifUnpack(maskEnable ? 1u : 0u, vn, vl, num, imm, vuAddr, cl, wl,
                         vif1_regs.cycle & 0xFFFFu,
                         vif1_regs.mode & 3u, vif1_regs.mask, totalBytes,
                         (pos < sizeBytes) ? (data + pos) : nullptr,
                         (pos < sizeBytes) ? (sizeBytes - pos) : 0u,
                         (guestBase == 0xFFFFFFFFu) ? guestBase : (guestBase + pos));

            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: 16-bit packed RGBA5551，按 PCSX2 UNPACK_V4_5 展开到 8 位：
                        // R=bits0-4<<3, G=bits5-9<<3, B=bits10-14<<3, A=bit15<<7(=0 或 0x80)。
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = (static_cast<uint32_t>(packed) & 0x1Fu) << 3;
                        decompressed[1] = (static_cast<uint32_t>(packed) >> 2) & 0xF8u;
                        decompressed[2] = (static_cast<uint32_t>(packed) >> 7) & 0xF8u;
                        decompressed[3] = (static_cast<uint32_t>(packed) >> 8) & 0x80u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // 3-component unpacks use the V4 unpacker on real hardware (PCSX2 v2.8.2
                    // VIFfuncTable: upkNum 8..10 -> UNPACK_V4), so W is read from src[3],
                    // i.e. the first component of the following source vector.
                    if (handledFormat && components == 3 && vl <= 2u)
                    {
                        const uint32_t elementBytes = (vl == 0u) ? 4u : ((vl == 1u) ? 2u : 1u);
                        const uint32_t sourceOffset = static_cast<uint32_t>(srcVec - srcBase);
                        const uint32_t sourceSpan = sourceVectorCount * bytesPerVector;
                        if (sourceOffset + 4u * elementBytes <= sourceSpan)
                        {
                            if (vl == 0u)
                            {
                                uint32_t extra = 0;
                                std::memcpy(&extra, srcVec + 12, sizeof(extra));
                                decompressed[3] = extra;
                            }
                            else if (vl == 1u)
                            {
                                uint16_t extra = 0;
                                std::memcpy(&extra, srcVec + 6, sizeof(extra));
                                decompressed[3] = extend16(extra);
                            }
                            else
                            {
                                decompressed[3] = extend8(srcVec[3]);
                            }
                        }
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    // STMASK: 4 groups of 4 components.  Hardware advances the group counter
                    // once per written vector (PCSX2 v2.8.2 _nVifUnpackLoop: ++vif.cl, reset
                    // when vif.cl >= STCYCL.WL) and writeXYZW selects group min(vif.cl,3).
                    // So the group is the position inside the WL-long write cycle.
                    const uint32_t cyclePosMask = writeIndex % wl;
                    const uint32_t maskCycle = (cyclePosMask < 3u) ? cyclePosMask : 3u;
                    const uint32_t colIdx = maskCycle;

                    // V2 unpacks replicate both components into z/w (real hardware behavior,
                    // PCSX2 UNPACK_V2); several games depend on it.
                    if (handledFormat && canAdd && components == 2)
                    {
                        decompressed[2] = decompressed[0];
                        decompressed[3] = decompressed[1];
                    }

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd)
                                {
                                    // PCSX2 writeXYZW: mode 1 adds MaskRow, mode 2 adds and
                                    // stores MaskRow, mode 3 stores MaskRow without adding.
                                    if (mode == 1u)
                                    {
                                        writeVal = writeVal + vif1_regs.row[field];
                                    }
                                    else if (mode == 2u)
                                    {
                                        writeVal = writeVal + vif1_regs.row[field];
                                        vif1_regs.row[field] = writeVal;
                                    }
                                    else if (mode == 3u)
                                    {
                                        vif1_regs.row[field] = writeVal;
                                    }
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}

VIFProbeStats getVIFProbeStats()
{
    VIFProbeStats stats{};
    stats.calls = g_vifProbe.calls.load(std::memory_order_relaxed);
    stats.bytes = g_vifProbe.bytes.load(std::memory_order_relaxed);
    stats.mscal = g_vifProbe.mscal.load(std::memory_order_relaxed);
    stats.mscnt = g_vifProbe.mscnt.load(std::memory_order_relaxed);
    stats.mpg = g_vifProbe.mpg.load(std::memory_order_relaxed);
    stats.mpgBytes = g_vifProbe.mpgBytes.load(std::memory_order_relaxed);
    stats.directBytes = g_vifProbe.directBytes.load(std::memory_order_relaxed);
    stats.unpack = g_vifProbe.unpack.load(std::memory_order_relaxed);
    return stats;
}
