#include "iop_emulator.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            reset();
            memory.openMemoryCards(resolveMemoryCardPath(0), resolveMemoryCardPath(1));
        }

        // 记忆卡镜像路径：环境变量 PS2X_MC0/PS2X_MC1 优先，否则从宿主的记忆卡根目录派生
        // （<game>/mc0 -> <game>/mc0.ps2 与 <game>/mc1.ps2）。
        std::string resolveMemoryCardPath(int port) const
        {
            if (const char *value = std::getenv(port == 0 ? "PS2X_MC0" : "PS2X_MC1");
                value != nullptr && value[0] != '\0')
            {
                return std::string(value);
            }

            const std::string root = host.hostPath(HostPathKind::MemoryCardRoot);
            if (root.empty())
                return {};
            if (port == 0)
                return root + ".ps2";

            const size_t slash = root.find_last_of('/');
            const std::string directory = slash == std::string::npos ? std::string() : root.substr(0, slash + 1u);
            return directory + "mc1.ps2";
        }

        void reset()
        {
            memory.reset();
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            pendingGuestCallbacks.clear();
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            totalInstructions = 0;
            eeCycleCarry = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};

            // SIO2 等设备抛出的中断走和 DMA 一样的派发路径：
            // 排进 pendingDmaInterrupts，稍后调用 guest 的 RegisterIntrHandler 处理函数。
            memory.setInterruptSink([this](int irq)
                                    { pendingDmaInterrupts[irq] = PendingDma{totalCycles + 64u, 0u}; });
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
            {
                // 同一个 IRQ 已有未完成传输时，不推迟它的完成时刻（硬件忙时不会重新计时）。
                PendingDma &slot = pendingDmaInterrupts[dma->irq];
                if (slot.deadline == 0u)
                    slot = PendingDma{totalCycles + dma->delayCycles, dma->chcrAddress};
            }
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        // 调试探针：PS2X_IOPTRACE=0x21000-0x2a100 时，打印该 PC 区间内发起的导入调用，
        // 用来观察某个模块（例如 mc2_s1）初始化的调用序列卡在哪里。
        bool traceImportRange(uint32_t pc)
        {
            static bool initialised = false;
            static uint32_t low = 0u;
            static uint32_t high = 0u;
            if (!initialised)
            {
                initialised = true;
                if (const char *value = std::getenv("PS2X_IOPTRACE"); value != nullptr)
                {
                    const char *end = nullptr;
                    const unsigned long start = std::strtoul(value, const_cast<char **>(&end), 16);
                    if (end != nullptr && *end == '-')
                    {
                        const unsigned long stop = std::strtoul(end + 1, nullptr, 16);
                        if (stop > start)
                        {
                            low = static_cast<uint32_t>(start);
                            high = static_cast<uint32_t>(stop);
                        }
                    }
                }
            }
            return low != 0u && pc >= low && pc < high;
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            // 音频取证：统计整轮各模块导入调用次数，并定期打印 IOP 线程快照（谁在 Ready 空转）。
            {
                static uint64_t s_importCount = 0u;
                static std::map<std::string, uint64_t> s_importHist;
                ++s_importCount;
                const std::string key = call.library + ":" + std::to_string(call.ordinal);
                ++s_importHist[key];
                if ((s_importCount % 4000u) == 0u)
                {
                    std::vector<std::pair<uint64_t, std::string>> top;
                    top.reserve(s_importHist.size());
                    for (const auto &kv : s_importHist)
                        top.emplace_back(kv.second, kv.first);
                    std::sort(top.begin(), top.end(),
                              [](const auto &a, const auto &b) { return a.first > b.first; });
                    std::cerr << "[iopimp] total=" << s_importCount << " kinds=" << top.size() << std::endl;
                    for (size_t i = 0; i < top.size() && i < 10u; ++i)
                        std::cerr << "[iopimp]   " << top[i].second << " n=" << top[i].first << std::endl;
                }
                if ((s_importCount % 12000u) == 0u)
                {
                    std::cerr << "[iopthreads] total=" << s_importCount << std::endl;
                    for (const auto &kv : kernel.threads())
                    {
                        const IopThread &t = kv.second;
                        std::cerr << "[iopthreads]   id=" << t.id
                                  << " state=" << static_cast<int>(t.state)
                                  << " prio=" << std::dec << t.priority
                                  << " pc=0x" << std::hex << t.cpu.pc
                                  << " waitId=" << std::dec << t.waitId
                                  << " starve=" << t.starveCount << std::endl;
                    }
                }
            }

            const uint32_t a0 = cpu.gpr[4];
            // 记忆卡排查探针：cri_adxi 的线程 14 一直 Ready，把 sio2d/mc2man 的线程饿死。
            // 打出它在循环里调的导入调用，看哪个本该阻塞却直接返回了。
            if (const IopThread *thread = kernel.currentThread(); thread != nullptr && thread->id == 14)
            {
                static uint32_t s_thread14Calls = 0u;
                if (s_thread14Calls < 120u)
                {
                    ++s_thread14Calls;
                    std::cerr << "[th14] pc=0x" << std::hex << cpu.pc << ' ' << call.library << ':'
                              << std::dec << call.ordinal << " a0=0x" << std::hex << cpu.gpr[4]
                              << " a1=0x" << cpu.gpr[5] << std::dec << std::endl;
                }
            }
            if (traceImportRange(cpu.pc))
            {
                std::cerr << "[ioptrace] pc=0x" << std::hex << cpu.pc << ' ' << call.library << ':'
                          << std::dec << call.ordinal << " a0=0x" << std::hex << cpu.gpr[4]
                          << " a1=0x" << cpu.gpr[5] << " a2=0x" << cpu.gpr[6] << " a3=0x"
                          << cpu.gpr[7] << std::dec << std::endl;
            }
            else if (iequals(call.library, "thbase") && cpu.gpr[6] >= 0x20000u && cpu.gpr[6] < 0x31000u)
            {
                std::cerr << "[ioptrace] CreateThread entry=0x" << std::hex << cpu.gpr[6]
                          << " arg=0x" << cpu.gpr[7] << std::dec << std::endl;
            }
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "libsd") && cpu.gpr[6] >= 0x100000u && cpu.gpr[6] < 0x2000000u)
            {
                // 音色库上传走 libsd 的 EE→SPU2 传输：a2 是 EE 侧缓冲区地址。
                static uint32_t s_sdTransLog = 0u;
                if (s_sdTransLog < 40u)
                {
                    ++s_sdTransLog;
                    std::cerr << "[iopimp:libsd] ord=" << std::dec << call.ordinal
                              << " a0=0x" << std::hex << cpu.gpr[4]
                              << " a1=0x" << cpu.gpr[5]
                              << " a2=0x" << cpu.gpr[6]
                              << " a3=0x" << cpu.gpr[7] << std::dec << std::endl;
                }
            }

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kCdvdCompletionCycles,
                        ScheduledGuestCallback{
                            callback->address,
                            callback->gp,
                            callback->reason,
                        });
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                return rpc.dispatchSifCmdImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 6: // SecrAuthCard(port, slot, cnum)
                {
                    // sio2d 的导出 12 就是 SecrAuthCard 的包装（日志里 sio2d:12 -> 0x12804 就是 secrman:6 的 stub）。
                    // 我们的记忆卡是直接应答 SIO2 命令的仿真卡，不做 MagicGate 挑战应答，
                    // 这里直接按“认证成功”返回 1（ps2sdk 的 card_auth_write/read 成功也是返回 1）。
                    static uint32_t s_authLog = 0u;
                    if (const char *trace = std::getenv("PS2X_IOPHW");
                        trace != nullptr && trace[0] != '\0' && trace[0] != '0' && s_authLog < 8u)
                    {
                        ++s_authLog;
                        std::cerr << "[iophw] secrman SecrAuthCard port=" << std::dec << a0
                                  << " slot=" << cpu.gpr[5] << " cnum=" << cpu.gpr[6] << std::endl;
                    }
                    setV0(1);
                    return ImportDisposition::Handled;
                }
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                return rpc.dispatchSifManImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                // sio2man/mc2man 的数据全部走 DMA11（IOP→SIO2）/ DMA12（SIO2→IOP），
                // 描述符里“立即发送长度”(+0x6c) 是 0，只有 DMA 会真正搬字节。
                // 28 号负责把 MADR/BCR/CHCR 写进通道寄存器（由 IopMemory 的 SIO2 DMA
                // 引擎实际搬运），32 号是同步/等待；我们的模型里搬运是同步完成的。
                if (call.ordinal == 28u)
                {
                    const uint32_t channel = a0;
                    const uint32_t address = cpu.gpr[5];
                    const uint32_t size = cpu.gpr[6];
                    static uint32_t s_dmaLog = 0u;
                    if (const char *trace = std::getenv("PS2X_IOPHW");
                        trace != nullptr && trace[0] != '\0' && trace[0] != '0' && s_dmaLog < 32u)
                    {
                        ++s_dmaLog;
                        std::cerr << "[iophw] dmacman send ch=" << std::dec << channel
                                  << " addr=0x" << std::hex << address << " size=0x" << size
                                  << std::dec << std::endl;
                    }
                    if ((channel == 11u || channel == 12u) && size != 0u)
                    {
                        const bool outbound = channel == 12u; // SIO2 -> IOP
                        const uint32_t base = outbound ? 0x1F801550u : 0x1F801540u;
                        const uint32_t words = (size + 3u) / 4u;
                        memory.write32(base, address);
                        memory.write32(base + 4u, (1u << 16u) | words);
                        memory.write32(base + 8u, outbound ? 0x41000200u : 0x01000201u);
                    }
                    setV0(0);
                    return ImportDisposition::Handled;
                }
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
            log(LogLevel::Warning, out.str());
            setV0(0);
            return ImportDisposition::Missing;
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            if (traceImportRange(cpu.pc))
            {
                // 分区间统计执行次数，用来判断某个模块的代码在什么时候还活着。
                static uint64_t s_dbcHits = 0u;
                static uint64_t s_mc2Hits = 0u;
                static uint64_t s_hdlHits = 0u;
                const uint32_t pc = cpu.pc;
                if (pc < 0x21000u)
                {
                    if (++s_dbcHits <= 3u || (s_dbcHits % 20000u) == 0u)
                        std::cerr << "[ioptrace] dbcman hits=" << s_dbcHits << " pc=0x" << std::hex
                                  << pc << std::dec << std::endl;
                }
                else
                {
                    if (++s_mc2Hits <= 3u || (s_mc2Hits % 20000u) == 0u)
                        std::cerr << "[ioptrace] mc2man hits=" << s_mc2Hits << " pc=0x" << std::hex
                                  << pc << std::dec << std::endl;
                }
                // DBCMAN 的 RPC 入口。它一旦被调用，说明请求真的进到了 guest 处理函数。
                if (pc >= 0x1f600u && pc < 0x1f800u)
                {
                    if (++s_hdlHits <= 5u || (s_hdlHits % 500u) == 0u)
                        std::cerr << "[ioptrace] dbcman-rpc hits=" << s_hdlHits << " pc=0x"
                                  << std::hex << pc << std::dec << std::endl;
                }
            }

            if (const auto import = imports.decode(cpu.pc))
            {
                const ImportDisposition disposition = dispatchImport(*import, cpu);
                ++totalInstructions;
                ++totalCycles;
                if (disposition == ImportDisposition::JumpToGuest)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            const uint64_t start = totalInstructions;
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                {
                    static std::map<uint32_t, uint32_t> s_hotPcs;
                    static uint64_t s_nextBucket = 0u;
                    const uint64_t bucket = totalCycles / 5000000ull;
                    if (bucket != s_nextBucket)
                    {
                        if (s_nextBucket != 0u && !s_hotPcs.empty())
                        {
                            std::vector<std::pair<uint32_t, uint32_t>> top(s_hotPcs.begin(), s_hotPcs.end());
                            std::partial_sort(top.begin(),
                                              top.begin() + std::min<size_t>(top.size(), 6u),
                                              top.end(),
                                              [](const auto &l, const auto &r) { return l.second > r.second; });
                            std::cerr << "[iop-hot] cycle=" << totalCycles;
                            for (size_t i = 0; i < top.size() && i < 6u; ++i)
                            {
                                std::cerr << " 0x" << std::hex << top[i].first << std::dec << "x" << top[i].second;
                            }
                            std::cerr << std::endl;
                            s_hotPcs.clear();
                        }
                        s_nextBucket = bucket;
                    }
                    ++s_hotPcs[cpu.pc];
                }
                if (cpu.pc >= 0x5C1E0u && cpu.pc < 0x5C2E0u)
                    ++g_sksoundTickHits;
                g_dbgIopPc = cpu.pc;
                g_dbgIopRa = cpu.gpr[31];
                if (!step(cpu))
                    break;
                if (!servicingDmaInterrupts && !pendingDmaInterrupts.empty())
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
            }
            activeCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            cpu.gpr[31] = kCallReturnSentinel;
            runCpu(cpu, budget);
            return cpu.gpr[2];
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts || pendingDmaInterrupts.empty())
                return;

            servicingDmaInterrupts = true;

            std::vector<std::pair<int, uint32_t>> completed;
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second.deadline > totalCycles)
                {
                    ++it;
                    continue;
                }
                completed.emplace_back(it->first, it->second.chcrAddress);
                it = pendingDmaInterrupts.erase(it);
            }
            try
            {
                for (const auto &[irq, chcrAddress] : completed)
                {
                    // 对齐 PCSX2 psxDma4Interrupt：先清 CHCR.start，再派发中断。
                    memory.completeDma(chcrAddress);
                    (void)intrman.dispatchInterrupt(irq, *this);
                }
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty())
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           0u,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        void runCycles(uint64_t cycles) noexcept
        {
            try
            {
                const uint64_t target = totalCycles + cycles;
                while (totalCycles < target)
                {
                    servicePendingDmaInterrupts();
                    servicePendingGuestCallbacks();
                    timrman.serviceDue(totalCycles, *this);
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(target);
                        for (const auto &[irq, pending] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, pending.deadline);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        continue;
                    }
                    const uint64_t before = totalCycles;
                    runCpu(next->cpu, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                        ++totalCycles;
                }
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;

            uint32_t args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            const size_t threadsBeforeStart = kernel.threadCount();
            const uint32_t startResult = callFunction(module.entry, argumentSize, args, 0u, 0u, module.gp);
            if (args)
                freeAllocation(args);
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());

            // 补一段 IOP 时间，模拟“加载模块要读盘”期间调度器仍在跑。
            // 没有它，模块 start 里新建的线程会一直压到整批模块加载完才运行：
            // SDRDRV 的 RPC 循环线程初始化时会清空 0x90F0 的 user command 分发表，
            // 于是后加载的 SKSOUND 注册进来的处理器会被这次清空抹掉。
            if (modules[result.moduleId].resident &&
                kernel.threadCount() > threadsBeforeStart &&
                activeCpu == nullptr)
            {
                runCycles(kModuleStartSettleCycles);
            }
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            // 受控实验（路线 B · M0）：
            //   PS2X_SKIP_AUDIO=1 → 只旁路 Sony 音频栈（SDRDRV/LIBSD/SK*）
            //   PS2X_SKIP_IRX=1   → 旁路全部 IRX，验证"不加载任何 IRX 仍能进游戏"
            {
                const char *skipAllEnv = std::getenv("PS2X_SKIP_IRX");
                const char *skipAudioEnv = std::getenv("PS2X_SKIP_AUDIO");
                const bool skipAll = skipAllEnv != nullptr && skipAllEnv[0] == '1';
                const bool skipAudio = skipAudioEnv != nullptr && skipAudioEnv[0] == '1';
                if (skipAll || skipAudio)
                {
                    std::string name(path);
                    const std::size_t slash = name.find_last_of("/\\");
                    if (slash != std::string::npos)
                        name = name.substr(slash + 1u);
                    for (char &c : name)
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    static const std::array<std::string_view, 6> kAudioModules{
                        "sdrdrv", "libsd", "sksound", "sksesq", "skhsynth", "skmidi"};
                    const std::string stem = name.substr(0u, name.find_last_of('.'));
                    const bool audioModule =
                        std::find(kAudioModules.begin(), kAudioModules.end(), stem) != kAudioModules.end();
                    if (skipAll || audioModule)
                    {
                        static int32_t s_fakeId = 0x4000;
                        std::cerr << "[iopskip] skip module " << name << std::endl;
                        return {true, s_fakeId++, 0};
                    }
                }
            }
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        struct PendingDma
        {
            uint64_t deadline = 0;
            uint32_t chcrAddress = 0;
        };
        std::map<int, PendingDma> pendingDmaInterrupts;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        const uint64_t total = m_impl->eeCycleCarry + eeCycles;
        const uint64_t iopCycles = total / 8u;
        m_impl->eeCycleCarry = total % 8u;
        if (iopCycles)
            m_impl->runCycles(iopCycles);
        m_impl->memory.spu2().advance(iopCycles);
    }

    size_t IopEmulator::drainAudio(int16_t *destination, size_t maxFrames)
    {
        return m_impl->memory.spu2().drain(destination, maxFrames);
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

}
