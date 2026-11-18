#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps2x::iop
{
    // 路线 B（M0）：不再模拟 IOP 硬件，只保留游戏可见的 2MB IOP 地址空间。
    // SIF DMA 和 sceSifAllocIopHeap 仍按 IOP 地址工作，所以需要一块独立的 RAM 镜像；
    // 这里只做内存与堆分配，不执行任何 IOP 指令。
    class IopHeap
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t HeapBase = 0x00120000u;
        static constexpr uint32_t HeapLimit = 0x001F0000u;

        IopHeap();

        void reset();

        [[nodiscard]] uint32_t allocate(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] bool free(uint32_t address);

        [[nodiscard]] bool read(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool write(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zero(uint32_t address, size_t size);
        [[nodiscard]] bool isRange(uint32_t address, size_t size) const;

    private:
        struct Block
        {
            uint32_t address = 0;
            uint32_t size = 0;
            bool free = true;
        };

        void coalesce();

        std::vector<uint8_t> m_ram;
        std::vector<Block> m_blocks;
    };
}
