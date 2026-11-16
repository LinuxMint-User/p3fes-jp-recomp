#include "sio2.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kSend3Base = 0x1F808200u;
        constexpr uint32_t kSend3End = 0x1F808240u;
        constexpr uint32_t kSend12Base = 0x1F808240u;
        constexpr uint32_t kSend12End = 0x1F808260u;
        constexpr uint32_t kTx = 0x1F808260u;
        constexpr uint32_t kRx = 0x1F808264u;
        constexpr uint32_t kCtrl = 0x1F808268u;
        constexpr uint32_t kCmdStat = 0x1F80826Cu;
        constexpr uint32_t kPortStat = 0x1F808270u;
        constexpr uint32_t kFifoStat = 0x1F808274u;
        constexpr uint32_t kFifoTxPos = 0x1F808278u;
        constexpr uint32_t kFifoRxPos = 0x1F80827Cu;
        constexpr uint32_t kIntr = 0x1F808280u;

        constexpr uint32_t kSio2Irq = 17u;
        constexpr uint32_t kStartTransfer = 0x1u;

        // SIO 模式字节（SEND3 长度 > 0 时收到的第一个字节）
        constexpr uint8_t kModeMemcard = 0x81u;

        // 记忆卡命令
        constexpr uint8_t kCmdProbe = 0x11u;
        constexpr uint8_t kCmdUnknownWriteDeleteEnd = 0x12u;
        constexpr uint8_t kCmdSetEraseSector = 0x21u;
        constexpr uint8_t kCmdSetWriteSector = 0x22u;
        constexpr uint8_t kCmdSetReadSector = 0x23u;
        constexpr uint8_t kCmdGetSpecs = 0x26u;
        constexpr uint8_t kCmdSetTerminator = 0x27u;
        constexpr uint8_t kCmdGetTerminator = 0x28u;
        constexpr uint8_t kCmdWriteData = 0x42u;
        constexpr uint8_t kCmdReadData = 0x43u;
        constexpr uint8_t kCmdReadWriteEnd = 0x81u;
        constexpr uint8_t kCmdEraseBlock = 0x82u;
        constexpr uint8_t kCmdUnknownBoot = 0xBFu;
        constexpr uint8_t kCmdAuthXor = 0xF0u;
        constexpr uint8_t kCmdAuthF3 = 0xF3u;
        constexpr uint8_t kCmdAuthF7 = 0xF7u;

        bool traceEnabled()
        {
            static const bool enabled = []
            {
                const char *value = std::getenv("PS2X_IOPHW");
                return value != nullptr && value[0] != '\0' && value[0] != '0';
            }();
            return enabled;
        }
    }

    Sio2Device::Sio2Device()
    {
        reset();
    }

    Sio2Device::~Sio2Device()
    {
        for (Card &card : m_cards)
        {
            if (card.file)
                std::fclose(card.file);
            card.file = nullptr;
        }
    }

    void Sio2Device::setInterruptHandler(std::function<void(int)> handler)
    {
        m_interruptHandler = std::move(handler);
    }

    void Sio2Device::reset()
    {
        m_cmdQueue.fill(0u);
        m_portCtrl0.fill(0u);
        m_portCtrl1.fill(0u);
        m_ctrl = 0x000003BCu;
        // PCSX2 复位值是 DISCONNECTED(0x1d100)，不是 0：sio2d 探测时用
        // (cmdStat & 0xf000) == 0x1000 判断“没有设备缺失”，0 会让它一直重试。
        m_cmdStat = 0x1D100u;
        m_portStat = 0xFu;
        m_fifoStat = 0u;
        m_fifoTxPos = 0u;
        m_fifoRxPos = 0u;
        m_iStat = 0u;
        softReset();
        m_fifoIn.clear();
        m_fifoOut.clear();
        for (Card &card : m_cards)
        {
            if (!card.file)
                continue;
            card.term = 0x55u;
            card.sectorAddr = 0u;
            card.transferAddr = 0u;
            card.goodSector = true;
        }
    }

    void Sio2Device::openMemoryCards(const std::string &port0, const std::string &port1)
    {
        openCard(0u, port0);
        openCard(1u, port1);
    }

    void Sio2Device::openCard(uint32_t port, const std::string &path)
    {
        Card &card = m_cards[port & 1u];
        const auto refreshCmdStat = [this]()
        {
            const bool present = m_cards[0].file != nullptr || m_cards[1].file != nullptr;
            m_cmdStat = present ? 0x1100u : 0x1D100u;
        };
        if (card.file)
        {
            std::fclose(card.file);
            card.file = nullptr;
        }
        if (path.empty())
        {
            refreshCmdStat();
            return;
        }

        std::FILE *file = std::fopen(path.c_str(), "r+b");
        if (!file)
        {
            std::cerr << "[sio2] memory card image not available: " << path << std::endl;
            refreshCmdStat();
            return;
        }

        std::fseek(file, 0, SEEK_END);
        const long size = std::ftell(file);
        std::fseek(file, 0, SEEK_SET);
        if (size <= 0)
        {
            std::fclose(file);
            std::cerr << "[sio2] memory card image is empty: " << path << std::endl;
            refreshCmdStat();
            return;
        }

        card.file = file;
        card.fileSize = static_cast<uint32_t>(size);
        card.term = 0x55u;
        card.sectorAddr = 0u;
        card.transferAddr = 0u;
        card.goodSector = true;
        refreshCmdStat();

        std::cerr << "[sio2] memory card port" << port << ": " << path << " (" << size
                  << " bytes, " << card.sizeInSectors() << " sectors)" << std::endl;
    }

    bool Sio2Device::handlesAddress(uint32_t address)
    {
        return address >= kSend3Base && address <= 0x1F8082BFu;
    }

    uint32_t Sio2Device::read32(uint32_t address) const
    {
        if (address >= kSend3Base && address < kSend3End)
            return m_cmdQueue[(address - kSend3Base) / 4u];
        if (address >= kSend12Base && address < kSend12End)
        {
            const size_t index = (address - kSend12Base) / 8u;
            return (address & 4u) != 0u ? m_portCtrl1[index] : m_portCtrl0[index];
        }

        switch (address)
        {
        case kCtrl:
            return m_ctrl;
        case kCmdStat:
            return m_cmdStat;
        case kPortStat:
            return m_portStat;
        case kFifoStat:
            return m_fifoStat;
        case kFifoTxPos:
            return m_fifoTxPos;
        case kFifoRxPos:
            return m_fifoRxPos;
        case kIntr:
            return m_iStat;
        default:
            return 0u;
        }
    }

    void Sio2Device::write32(uint32_t address, uint32_t value)
    {
        if (address >= kSend3Base && address < kSend3End)
        {
            setCmd((address - kSend3Base) / 4u, value);
            return;
        }
        if (address >= kSend12Base && address < kSend12End)
        {
            const size_t index = (address - kSend12Base) / 8u;
            if ((address & 4u) != 0u)
                m_portCtrl1[index] = value;
            else
                m_portCtrl0[index] = value;
            return;
        }

        switch (address)
        {
        case kCtrl:
            setCtrl(value);
            return;
        case kCmdStat:
            m_cmdStat = value;
            return;
        case kPortStat:
            m_portStat = value;
            return;
        case kFifoStat:
            m_fifoStat = value;
            return;
        case kFifoTxPos:
            m_fifoTxPos = value;
            return;
        case kFifoRxPos:
            m_fifoRxPos = value;
            return;
        case kIntr:
            m_iStat &= ~value;
            return;
        default:
            return;
        }
    }

    uint8_t Sio2Device::readData() const
    {
        const uint8_t value = m_fifoOut.empty() ? 0xFFu : m_fifoOut.front();
        if (!m_fifoOut.empty())
            m_fifoOut.pop_front();

        static uint32_t s_readCount = 0u;
        if (traceEnabled() && s_readCount < 48u)
        {
            ++s_readCount;
            std::cerr << "[sio2] rx byte=0x" << std::hex << static_cast<unsigned>(value)
                      << std::dec << " n=" << s_readCount << std::endl;
        }
        return value;
    }

    void Sio2Device::writeData(uint8_t value)
    {
        static uint32_t s_writeCount = 0u;
        if (traceEnabled() && s_writeCount < 48u)
        {
            ++s_writeCount;
            std::cerr << "[sio2] tx byte=0x" << std::hex << static_cast<unsigned>(value)
                      << " pos=" << std::dec << m_queuePosition << " len=" << m_commandLength
                      << " n=" << s_writeCount << std::endl;
        }

        if (!m_queueRead)
        {
            if (m_queuePosition >= m_cmdQueue.size())
                return;

            const uint32_t command = m_cmdQueue[m_queuePosition];
            m_port = command & 0x1u;
            m_commandLength = (command >> 8) & 0x3FFu;
            m_queueRead = true;

            if (m_commandLength == 0u)
                m_queueComplete = true;

            m_fifoIn.clear();
        }

        if (m_queueComplete)
            return;

        m_fifoIn.push_back(value);

        const bool complete = (m_dmaBlockSize == 0u)
                                  ? (m_fifoIn.size() == m_commandLength)
                                  : (m_fifoIn.size() == m_dmaBlockSize);
        if (!complete)
            return;

        m_queueRead = false;
        ++m_queuePosition;

        const uint8_t mode = popIn();
        if (mode == kModeMemcard)
        {
            memcard();
        }
        else
        {
            // 手柄/多分插/红外：保持改造前“寄存器读到 0”的旧行为，避免影响已经可用的手柄通路。
            static std::array<bool, 256> s_seenModes{};
            if (!s_seenModes[mode])
            {
                s_seenModes[mode] = true;
                std::cerr << "[sio2] sio mode=0x" << std::hex << static_cast<unsigned>(mode)
                          << std::dec << " port=" << m_port << " len=" << m_commandLength
                          << std::endl;
            }
            for (size_t i = 0; i < m_commandLength; ++i)
                m_fifoOut.push_back(0x00u);
        }

        if (m_dmaBlockSize > 0u)
        {
            const size_t remainder = m_fifoOut.size() % m_dmaBlockSize;
            if (remainder != 0u)
            {
                for (size_t i = 0; i < m_dmaBlockSize - remainder; ++i)
                    m_fifoOut.push_back(0x00u);
            }
        }
    }

    void Sio2Device::softReset()
    {
        m_queueRead = false;
        m_queuePosition = 0;
        m_commandLength = 0;
        m_dmaBlockSize = 0;
        m_queueComplete = false;
        m_fifoIn.clear();
    }

    void Sio2Device::setCtrl(uint32_t value)
    {
        m_ctrl = value;
        if ((m_ctrl & kStartTransfer) != 0u)
            interrupt();
    }

    void Sio2Device::setCmd(uint32_t position, uint32_t value)
    {
        if (position >= m_cmdQueue.size())
            return;
        m_cmdQueue[position] = value;
        if (position == 0u)
            softReset();
    }

    void Sio2Device::interrupt()
    {
        if (m_iStat != 0u)
            return;
        m_iStat |= 1u;
        if (m_interruptHandler)
            m_interruptHandler(static_cast<int>(kSio2Irq));
    }

    uint32_t Sio2Device::Card::sizeInSectors() const
    {
        if (fileSize < 528u)
            return 0u;
        return fileSize / 528u;
    }

    uint8_t Sio2Device::Card::sizeXor() const
    {
        uint8_t value = 18u; // 0x02 ^ 0x00 ^ 0x00 ^ 0x10
        const uint32_t sectors = sizeInSectors();
        value ^= static_cast<uint8_t>(sectors & 0xFFu);
        value ^= static_cast<uint8_t>((sectors >> 8) & 0xFFu);
        value ^= static_cast<uint8_t>((sectors >> 16) & 0xFFu);
        value ^= static_cast<uint8_t>((sectors >> 24) & 0xFFu);
        return value;
    }

    void Sio2Device::Card::read(uint8_t *destination, uint32_t size)
    {
        if (!file)
        {
            std::memset(destination, 0, size);
            return;
        }
        std::fseek(file, static_cast<long>(transferAddr), SEEK_SET);
        const size_t read = std::fread(destination, 1u, size, file);
        if (read < size)
            std::memset(destination + read, 0, size - read);
    }

    void Sio2Device::Card::write(const uint8_t *source, uint32_t size)
    {
        if (!file)
            return;

        std::vector<uint8_t> current(size, 0u);
        std::fseek(file, static_cast<long>(transferAddr), SEEK_SET);
        const size_t read = std::fread(current.data(), 1u, size, file);
        if (read < size)
            std::memset(current.data() + read, 0, size - read);

        // 闪存语义：只能把 1 写成 0。
        for (uint32_t i = 0; i < size; ++i)
            current[i] &= source[i];

        std::fseek(file, static_cast<long>(transferAddr), SEEK_SET);
        std::fwrite(current.data(), 1u, size, file);
        std::fflush(file);
    }

    void Sio2Device::Card::eraseBlock()
    {
        if (!file)
            return;
        std::vector<uint8_t> erased(528u * 16u, 0xFFu);
        std::fseek(file, static_cast<long>(transferAddr), SEEK_SET);
        std::fwrite(erased.data(), 1u, erased.size(), file);
        std::fflush(file);
    }

    void Sio2Device::pushOut(uint8_t value)
    {
        m_fifoOut.push_back(value);
    }

    uint8_t Sio2Device::popIn()
    {
        if (m_fifoIn.empty())
            return 0xFFu;
        const uint8_t value = m_fifoIn.front();
        m_fifoIn.pop_front();
        return value;
    }

    void Sio2Device::the2bTerminator(size_t length)
    {
        while (m_fifoOut.size() < length - 2u)
            pushOut(0x00u);
        pushOut(0x2Bu);
        pushOut(m_currentCard->term);
    }

    void Sio2Device::memcard()
    {
        m_currentCard = &m_cards[m_port & 1u];

        // 驱动在发完命令后会读 CMD_STAT 判断“设备在不在”。这个状态必须由设备这边给，
        // 只靠驱动回写是不够的：CONNECTED=0x1100 / DISCONNECTED=0x1D100。
        m_cmdStat = m_currentCard->present() ? 0x1100u : 0x1D100u;

        const uint8_t command = popIn();
        const uint8_t response = m_currentCard->present() ? 0x00u : 0xFFu;
        const size_t outStart = m_fifoOut.size();
        pushOut(response);
        pushOut(response);
        const std::vector<uint8_t> payload(m_fifoIn.begin(), m_fifoIn.end());

        switch (command)
        {
        case kCmdProbe:
            probe();
            break;
        case kCmdUnknownWriteDeleteEnd:
            the2bTerminator(4u);
            break;
        case kCmdSetEraseSector:
        case kCmdSetWriteSector:
        case kCmdSetReadSector:
            setSector();
            break;
        case kCmdGetSpecs:
            getSpecs();
            break;
        case kCmdSetTerminator:
            setTerminator();
            break;
        case kCmdGetTerminator:
            getTerminator();
            break;
        case kCmdWriteData:
            writeDataBlock();
            break;
        case kCmdReadData:
            readDataBlock();
            break;
        case kCmdReadWriteEnd:
            readWriteEnd();
            break;
        case kCmdEraseBlock:
            eraseBlock();
            break;
        case kCmdUnknownBoot:
            unknownBoot();
            break;
        case kCmdAuthXor:
            authXor();
            break;
        case kCmdAuthF3:
            authF3();
            break;
        case kCmdAuthF7:
            authF7();
            break;
        default:
            if (traceEnabled())
                std::cerr << "[sio2] unhandled memcard command 0x" << std::hex
                          << static_cast<unsigned>(command) << std::dec << std::endl;
            break;
        }

        {
            static uint32_t s_logged = 0u;
            if (s_logged < 60u)
            {
                ++s_logged;
                std::cerr << "[sio2] mc tx cmd=0x" << std::hex << static_cast<unsigned>(command)
                          << " port=" << std::dec << m_port << " in=";
                for (const uint8_t value : payload)
                    std::cerr << ' ' << std::hex << static_cast<unsigned>(value);
                std::cerr << " | out=";
                for (size_t i = outStart; i < m_fifoOut.size(); ++i)
                    std::cerr << ' ' << std::hex << static_cast<unsigned>(m_fifoOut[i]);
                std::cerr << std::dec << std::endl;
            }
        }
    }

    void Sio2Device::probe()
    {
        if (!m_currentCard->present())
        {
            pushOut(0xFFu);
            pushOut(0xFFu);
            pushOut(0xFFu);
            pushOut(0xFFu);
            return;
        }
        the2bTerminator(4u);
    }

    void Sio2Device::setSector()
    {
        const uint8_t lsb = popIn();
        const uint8_t second = popIn();
        const uint8_t third = popIn();
        const uint8_t msb = popIn();
        const uint8_t expectedChecksum = popIn();

        const uint8_t computedChecksum = static_cast<uint8_t>(lsb ^ second ^ third ^ msb);
        m_currentCard->goodSector = computedChecksum == expectedChecksum;
        m_currentCard->sectorAddr = static_cast<uint32_t>(lsb) | (static_cast<uint32_t>(second) << 8u) |
                            (static_cast<uint32_t>(third) << 16u) | (static_cast<uint32_t>(msb) << 24u);
        m_currentCard->transferAddr = (m_currentCard->sectorSize() + 16u) * m_currentCard->sectorAddr;

        the2bTerminator(9u);
    }

    void Sio2Device::getSpecs()
    {
        const uint32_t sectors = m_currentCard->sizeInSectors();
        pushOut(0x2Bu);
        pushOut(static_cast<uint8_t>(m_currentCard->sectorSize() & 0xFFu));
        pushOut(static_cast<uint8_t>((m_currentCard->sectorSize() >> 8u) & 0xFFu));
        pushOut(static_cast<uint8_t>(m_currentCard->eraseBlockSectors() & 0xFFu));
        pushOut(static_cast<uint8_t>((m_currentCard->eraseBlockSectors() >> 8u) & 0xFFu));
        pushOut(static_cast<uint8_t>(sectors & 0xFFu));
        pushOut(static_cast<uint8_t>((sectors >> 8u) & 0xFFu));
        pushOut(static_cast<uint8_t>((sectors >> 16u) & 0xFFu));
        pushOut(static_cast<uint8_t>((sectors >> 24u) & 0xFFu));
        pushOut(m_currentCard->sizeXor());
        pushOut(m_currentCard->term);
    }

    void Sio2Device::setTerminator()
    {
        m_currentCard->term = popIn();
        pushOut(0x00u);
        pushOut(0x2Bu);
        pushOut(m_currentCard->term);
    }

    void Sio2Device::getTerminator()
    {
        pushOut(0x2Bu);
        pushOut(m_currentCard->term);
        pushOut(m_currentCard->term);
    }

    void Sio2Device::writeDataBlock()
    {
        pushOut(0x00u);
        pushOut(0x2Bu);

        const uint8_t length = popIn();
        std::vector<uint8_t> buffer;
        buffer.reserve(length);

        uint8_t checksum = 0u;
        for (uint32_t i = 0; i < length; ++i)
        {
            const uint8_t value = popIn();
            checksum ^= value;
            buffer.push_back(value);
            pushOut(0x00u);
        }

        m_currentCard->write(buffer.data(), static_cast<uint32_t>(buffer.size()));

        pushOut(checksum);
        pushOut(m_currentCard->term);
        m_currentCard->transferAddr += length;
    }

    void Sio2Device::readDataBlock()
    {
        const uint8_t length = popIn();
        pushOut(0x00u);
        pushOut(0x2Bu);

        std::vector<uint8_t> buffer(length, 0u);
        m_currentCard->read(buffer.data(), length);

        uint8_t checksum = 0u;
        for (const uint8_t value : buffer)
        {
            checksum ^= value;
            pushOut(value);
        }

        pushOut(checksum);
        pushOut(m_currentCard->term);
        m_currentCard->transferAddr += length;
    }

    void Sio2Device::readWriteEnd()
    {
        the2bTerminator(4u);
    }

    void Sio2Device::eraseBlock()
    {
        m_currentCard->eraseBlock();
        the2bTerminator(4u);
    }

    void Sio2Device::unknownBoot()
    {
        the2bTerminator(5u);
    }

    void Sio2Device::authXor()
    {
        const uint8_t mode = popIn();
        switch (mode)
        {
        case 0x01:
        case 0x02:
        case 0x04:
        case 0x0F:
        case 0x11:
        case 0x13:
        {
            pushOut(0x00u);
            pushOut(0x2Bu);
            uint8_t result = 0u;
            for (uint32_t i = 0; i < 8u; ++i)
            {
                result ^= popIn();
                pushOut(0x00u);
            }
            pushOut(result);
            pushOut(m_currentCard->term);
            break;
        }
        case 0x00:
        case 0x03:
        case 0x05:
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x10:
        case 0x12:
        case 0x14:
            the2bTerminator(5u);
            break;
        case 0x06:
        case 0x07:
        case 0x0B:
            the2bTerminator(14u);
            break;
        default:
            break;
        }
    }

    void Sio2Device::authF3()
    {
        if (!m_currentCard->present())
        {
            pushOut(0xFFu);
            pushOut(0xFFu);
            pushOut(0xFFu);
            pushOut(0xFFu);
            return;
        }
        m_currentCard->term = 0x55u;
        the2bTerminator(5u);
    }

    void Sio2Device::authF7()
    {
        the2bTerminator(5u);
    }
}
