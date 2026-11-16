#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>

namespace ps2x::iop::detail
{
    // PS2 SIO2 控制器 + 记忆卡设备。
    //
    // 寄存器窗口：0x1F808200 - 0x1F8082BF
    //   SEND3  : 0x1F808200 - 0x1F80823F（16 个命令描述字）
    //   SEND1/2: 0x1F808240 - 0x1F80825F（端口控制字，仅回读）
    //   TX     : 0x1F808260（8 位写 = 发送一个字节）
    //   RX     : 0x1F808264（8 位读 = 接收一个字节）
    //   CTRL   : 0x1F808268（bit0 = 启动传输，会触发 IRQ17）
    //   CMD_STAT/PORT_STAT/FIFO_STAT/FIFO_TX_POS/FIFO_RX_POS : 0x1F80826C - 0x1F80827C
    //   INTR   : 0x1F808280（写 1 清对应位）
    //
    // 目前只实现记忆卡（SIO 模式 0x81）。手柄/多分插/红外保持“无设备”的旧行为，
    // 以免影响当前已经可用的手柄通路。
    class Sio2Device
    {
    public:
        Sio2Device();
        ~Sio2Device();

        Sio2Device(const Sio2Device &) = delete;
        Sio2Device &operator=(const Sio2Device &) = delete;

        void setInterruptHandler(std::function<void(int)> handler);

        void reset();

        // 打开记忆卡镜像（528 字节/页：512 数据 + 16 spare）。路径为空表示该槽不插卡。
        void openMemoryCards(const std::string &port0, const std::string &port1);

        [[nodiscard]] static bool handlesAddress(uint32_t address);

        [[nodiscard]] uint32_t read32(uint32_t address) const;
        void write32(uint32_t address, uint32_t value);

        [[nodiscard]] uint8_t readData() const;
        void writeData(uint8_t value);

        // DMA11 每次启动时通知一个数据块大小（字节）。为 0 时按 SEND3 的长度判断包结束。
        void setDmaBlockSize(size_t size) { m_dmaBlockSize = size; }

    private:
        struct Card
        {
            std::FILE *file = nullptr;
            uint32_t fileSize = 0;
            uint8_t term = 0x55;
            uint32_t sectorAddr = 0;
            uint32_t transferAddr = 0;
            bool goodSector = true;

            [[nodiscard]] bool present() const { return file != nullptr; }
            [[nodiscard]] uint32_t sectorSize() const { return 512u; }
            [[nodiscard]] uint32_t eraseBlockSectors() const { return 16u; }
            [[nodiscard]] uint32_t sizeInSectors() const;
            [[nodiscard]] uint8_t sizeXor() const;
            void read(uint8_t *destination, uint32_t size);
            void write(const uint8_t *source, uint32_t size);
            void eraseBlock();
        };

        void openCard(uint32_t port, const std::string &path);

        void softReset();
        void setCtrl(uint32_t value);
        void setCmd(uint32_t position, uint32_t value);
        void interrupt();

        void memcard();
        void probe();
        void setSector();
        void getSpecs();
        void setTerminator();
        void getTerminator();
        void writeDataBlock();
        void readDataBlock();
        void readWriteEnd();
        void eraseBlock();
        void unknownBoot();
        void authXor();
        void authF3();
        void authF7();
        void the2bTerminator(size_t length);

        [[nodiscard]] uint8_t popIn();
        void pushOut(uint8_t value);

        std::function<void(int)> m_interruptHandler;
        Card m_cards[2];
        Card *m_currentCard = nullptr;

        std::array<uint32_t, 16> m_cmdQueue{};
        std::array<uint32_t, 4> m_portCtrl0{};
        std::array<uint32_t, 4> m_portCtrl1{};

        uint32_t m_ctrl = 0x000003BCu;
        uint32_t m_cmdStat = 0u;
        uint32_t m_portStat = 0xFu;
        uint32_t m_fifoStat = 0u;
        uint32_t m_fifoTxPos = 0u;
        uint32_t m_fifoRxPos = 0u;
        uint32_t m_iStat = 0u;

        uint32_t m_port = 0u;
        bool m_queueRead = false;
        size_t m_queuePosition = 0;
        size_t m_commandLength = 0;
        size_t m_dmaBlockSize = 0;
        bool m_queueComplete = false;

        mutable std::deque<uint8_t> m_fifoIn;
        mutable std::deque<uint8_t> m_fifoOut;
    };
}
