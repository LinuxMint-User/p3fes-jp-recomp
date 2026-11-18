#include "iop_heap.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace ps2x::iop
{
    namespace
    {
        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            if (alignment <= 1u)
            {
                return value;
            }
            const uint32_t remainder = value % alignment;
            if (remainder == 0u)
            {
                return value;
            }
            return value + (alignment - remainder);
        }
    }

    IopHeap::IopHeap()
    {
        reset();
    }

    void IopHeap::reset()
    {
        m_ram.assign(RamSize, 0u);
        m_blocks.clear();
        m_blocks.push_back({HeapBase, HeapLimit - HeapBase, true});
    }

    uint32_t IopHeap::allocate(uint32_t size, uint32_t alignment)
    {
        if (size == 0u)
        {
            return 0u;
        }
        if (alignment == 0u || (alignment & (alignment - 1u)) != 0u)
        {
            alignment = 16u;
        }

        for (size_t i = 0; i < m_blocks.size(); ++i)
        {
            Block &block = m_blocks[i];
            if (!block.free)
            {
                continue;
            }
            const uint32_t aligned = alignUp(block.address, alignment);
            const uint32_t pad = aligned - block.address;
            if (block.size < pad || block.size - pad < size)
            {
                continue;
            }

            if (pad != 0u)
            {
                m_blocks.insert(m_blocks.begin() + static_cast<std::ptrdiff_t>(i),
                                Block{block.address, pad, true});
                ++i;
            }
            Block &target = m_blocks[i];
            const uint32_t blockAddress = target.address;
            const uint32_t tail = target.size - size;
            target.free = false;
            if (tail != 0u)
            {
                target.size = size;
                m_blocks.insert(m_blocks.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                                Block{blockAddress + size, tail, true});
            }
            return blockAddress;
        }
        return 0u;
    }

    bool IopHeap::free(uint32_t address)
    {
        for (size_t i = 0; i < m_blocks.size(); ++i)
        {
            if (m_blocks[i].address == address && !m_blocks[i].free)
            {
                m_blocks[i].free = true;
                coalesce();
                return true;
            }
        }
        return false;
    }

    void IopHeap::coalesce()
    {
        if (m_blocks.empty())
        {
            return;
        }
        size_t i = 1u;
        while (i < m_blocks.size())
        {
            Block &prev = m_blocks[i - 1u];
            Block &curr = m_blocks[i];
            if (prev.free && curr.free)
            {
                prev.size += curr.size;
                m_blocks.erase(m_blocks.begin() + static_cast<std::ptrdiff_t>(i));
                continue;
            }
            ++i;
        }
    }

    bool IopHeap::read(uint32_t address, void *destination, size_t size) const
    {
        if (!destination && size != 0u)
        {
            return false;
        }
        if (!isRange(address, size))
        {
            return false;
        }
        if (size != 0u)
        {
            std::memcpy(destination, m_ram.data() + address, size);
        }
        return true;
    }

    bool IopHeap::write(uint32_t address, const void *source, size_t size)
    {
        if (!source && size != 0u)
        {
            return false;
        }
        if (!isRange(address, size))
        {
            return false;
        }
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + address, source, size);
        }
        return true;
    }

    bool IopHeap::zero(uint32_t address, size_t size)
    {
        if (!isRange(address, size))
        {
            return false;
        }
        if (size != 0u)
        {
            std::memset(m_ram.data() + address, 0, size);
        }
        return true;
    }

    bool IopHeap::isRange(uint32_t address, size_t size) const
    {
        if (size == 0u)
        {
            return address <= RamSize;
        }
        if (size - 1u > std::numeric_limits<uint32_t>::max() - address)
        {
            return false;
        }
        return static_cast<uint64_t>(address) + size <= RamSize;
    }
}
