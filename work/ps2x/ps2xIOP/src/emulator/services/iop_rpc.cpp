#include "iop_rpc.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace ps2x::iop::detail
{
    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_nextDmaId = 1u;
        // The real IOP boots with sifman already initialised by the kernel
        // boot image, so modules that probe sceSifCheckInit must see 1 here.
        m_sifInitialized = true;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7: // sceSifSetDma
        {
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                setV0(0u);
                return true;
            }

            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                const uint32_t destination = descriptorWords[i * 4u + 1u];
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                if (!m_memory.ownsRamRange(source, size))
                {
                    setV0(0u);
                    return true;
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_host.readGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
                if (transfer.destination >= 0x7A0000u && transfer.destination < 0x7C0000u)
                {
                    uint32_t sum = 2166136261u;
                    for (uint32_t b = 0u; b < transfer.size; ++b)
                    {
                        sum ^= scratch[b];
                        sum *= 16777619u;
                    }
                    static uint32_t s_lastSum = 0u;
                    static uint32_t s_sameRun = 0u;
                    static std::atomic<uint32_t> s_probeCount{0u};
                    const uint32_t probe = s_probeCount.fetch_add(1u);
                    if (sum == s_lastSum && s_sameRun < 0xFFFFFFFFu)
                    {
                        ++s_sameRun;
                    }
                    else
                    {
                        s_sameRun = 0u;
                        s_lastSum = sum;
                    }
                    if (probe < 16u || (probe % 200u) == 0u || s_sameRun == 0u)
                    {
                        std::cerr << "[iopdma:to-ee] n=" << std::dec << probe
                                  << " src=0x" << std::hex << transfer.source
                                  << " dst=0x" << transfer.destination
                                  << " size=0x" << transfer.size
                                  << " sum=0x" << sum
                                  << std::dec << " sameRun=" << s_sameRun
                                  << " iopPc=0x" << std::hex << cpu.pc
                                  << std::dec << std::endl;
                    }
                }
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // InitCmd
        case 5:
        case 6:
        case 7:
        case 8:
        case 9:
        case 10:
        case 11:
        case 14: // InitRpc
        case 15:
        case 16:
            setV0(0);
            return true;
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !m_memory.ownsRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            m_servers[server.sid] = server;
            std::cerr << "[ioprpc:register] sid=0x" << std::hex << server.sid
                      << " func=0x" << server.function
                      << " gp=0x" << server.gp
                      << " buf=0x" << server.buffer
                      << " pc=0x" << cpu.pc
                      << " ra=0x" << cpu.gpr[31]
                      << std::dec << std::endl;
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.sleepCurrent(cpu);
            setV0(0);
            return true;
        case 23:
            setV0(0);
            return true;
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
        case 28:
        case 29:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        uint32_t returnPointer = executor.executeGuestFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp);
        if (request.sid == 0x80000701u)
        {
            // 探针：解码 EE 侧发来的命令包 [class, op, ...]，统计分布；
            // 同时观察 SDRDRV 分发表、SKSOUND 处理器表与 tick 计数。
            static std::mutex s_sdMutex;
            static uint32_t s_sdCount = 0u;
            static std::map<uint32_t, uint32_t> s_sdHist;
            static std::map<uint32_t, uint32_t> s_paramHist;
            uint32_t n = 0u;
            uint32_t histSize = 0u;
            const uint32_t physical = IopMemory::physicalAddress(server.buffer);
            const uint32_t classId = (m_memory.read32(physical) >> 24u) & 0x7Fu;
            const uint32_t opCode = m_memory.read32(physical + 4u) & 0xFFFFu;
            const uint32_t paramByte = m_memory.read32(physical + 12u) & 0xFFu;
            {
                std::lock_guard<std::mutex> lock(s_sdMutex);
                n = s_sdCount++;
                ++s_sdHist[(classId << 16u) | opCode];
                if (opCode == 2u)
                    ++s_paramHist[paramByte];
                histSize = static_cast<uint32_t>(s_sdHist.size());
            }
            {
                // 处理器返回非 0（错误码）的命令单独记一笔。
                const uint32_t drvResult = m_memory.read32(0x474e0u);
                if (drvResult != 0u)
                {
                    static std::mutex s_errMutex;
                    static uint32_t s_errCount = 0u;
                    uint32_t errIndex = 0u;
                    {
                        std::lock_guard<std::mutex> lock(s_errMutex);
                        errIndex = s_errCount++;
                    }
                    if (errIndex < 80u)
                    {
                        std::cerr << "[ioprpc:sdr:err] n=" << std::dec << errIndex
                                  << " fn=0x" << std::hex << request.function
                                  << " words=";
                        for (uint32_t i = 0u; i < 6u; ++i)
                            std::cerr << " " << m_memory.read32(physical + i * 4u);
                        std::cerr << " result=0x" << drvResult << std::dec << std::endl;
                    }
                }
            }
            if (n < 10u || (n % 2000u) == 0u)
            {
                std::cerr << "[ioprpc:sdr] n=" << std::dec << n
                          << " fn=0x" << std::hex << request.function
                          << " words=";
                for (uint32_t i = 0u; i < 6u; ++i)
                {
                    std::cerr << " " << m_memory.read32(physical + i * 4u);
                }
                std::cerr << " drvResult=0x" << m_memory.read32(0x474e0u)
                          << " sdTable15=0x" << m_memory.read32(0x474f0u + 15u * 4u)
                          << " skTable=";
                for (uint32_t i = 0u; i < 8u; ++i)
                {
                    std::cerr << " " << m_memory.read32(0x5CA50u + i * 4u);
                }
                std::cerr << " tick=0x" << m_memory.read32(0x5CAF8u)
                          << " active=0x" << m_memory.read32(0x5CA90u)
                          << " init1738=0x" << m_memory.read32(0x5CA38u)
                          << std::dec << " tickHits=" << g_sksoundTickHits
                          << std::hex << " histN=" << histSize << std::dec << std::endl;
                if ((n % 2000u) == 0u && n != 0u)
                {
                    std::lock_guard<std::mutex> lock(s_sdMutex);
                    for (const auto &entry : s_sdHist)
                    {
                        std::cerr << "  hist class=0x" << std::hex << (entry.first >> 16u)
                                  << " op=0x" << (entry.first & 0xFFFFu)
                                  << std::dec << " x" << entry.second << std::endl;
                    }
                    for (const auto &entry : s_paramHist)
                    {
                        std::cerr << "  hist param=0x" << std::hex << entry.first
                                  << std::dec << " x" << entry.second << std::endl;
                    }
                }
            }
        }

        if (request.sid == 0x90000200u || (request.sid >= 0x80001300u && request.sid <= 0x8000131Fu))
        {
            static std::mutex s_dispMutex;
            static std::map<uint32_t, uint32_t> s_disp;
            uint32_t n = 0u;
            {
                std::lock_guard<std::mutex> lock(s_dispMutex);
                n = s_disp[request.sid]++;
            }
            if (n < 40u || (n % 200u) == 0u)
            {
                std::cerr << "[ioprpc" << (request.sid == 0x90000200u ? ":cdvd" : ":mc") << "] sid=0x"
                          << std::hex << request.sid << " n=" << std::dec << n
                          << " fn=0x" << std::hex << request.function
                          << " sendSize=0x" << request.send.size
                          << " recvSize=0x" << request.receive.size
                          << " ret=0x" << returnPointer
                          << " ret0=0x" << (returnPointer && IopMemory::physicalAddress(returnPointer) < IopMemory::RamSize
                                                ? m_memory.read32(IopMemory::physicalAddress(returnPointer))
                                                : 0u)
                          << std::dec << std::endl;
            }
        }
        if (returnPointer == 0u)
            returnPointer = server.buffer;
        if (request.receive.address != 0u && request.receive.size != 0u && returnPointer != 0u)
        {
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical < IopMemory::RamSize)
            {
                const uint32_t copySize = std::min<uint32_t>(request.receive.size, IopMemory::RamSize - physical);
                (void)m_host.writeGuest(request.receive.address, m_memory.ram().data() + physical, copySize);
                if (copySize < request.receive.size)
                    (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
            }
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
