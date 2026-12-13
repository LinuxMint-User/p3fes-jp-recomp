#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_calls.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "ps2_log.h"
#include "ps2_context.h"
#include <ps2_recompiled_functions.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <vector>

namespace
{
    std::mutex &registryMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::vector<ps2_game_overrides::Descriptor> &descriptorRegistry()
    {
        static std::vector<ps2_game_overrides::Descriptor> registry;
        return registry;
    }

    bool equalsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs)
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }

        for (size_t i = 0; i < lhs.size(); ++i)
        {
            const auto l = static_cast<unsigned char>(lhs[i]);
            const auto r = static_cast<unsigned char>(rhs[i]);
            if (std::tolower(l) != std::tolower(r))
            {
                return false;
            }
        }

        return true;
    }

    std::string basenameFromPath(const std::string &path)
    {
        std::error_code ec;
        const std::filesystem::path fsPath(path);
        const std::filesystem::path leaf = fsPath.filename();
        if (leaf.empty())
        {
            return path;
        }
        return leaf.string();
    }

    std::optional<PS2Runtime::RecompiledFunction> resolveHandlerByName(std::string_view handlerName)
    {
        const std::string_view resolvedSyscall = ps2_runtime_calls::resolveSyscallName(handlerName);
        if (!resolvedSyscall.empty())
        {
#define PS2_RESOLVE_SYSCALL(name)                   \
    if (resolvedSyscall == std::string_view{#name}) \
    {                                               \
        return &ps2_syscalls::name;                 \
    }
            PS2_SYSCALL_LIST(PS2_RESOLVE_SYSCALL)
#undef PS2_RESOLVE_SYSCALL
        }

        const std::string_view resolvedStub = ps2_runtime_calls::resolveStubName(handlerName);
        if (!resolvedStub.empty())
        {
#define PS2_RESOLVE_STUB(name)                   \
    if (resolvedStub == std::string_view{#name}) \
    {                                            \
        return &ps2_stubs::name;                 \
    }
            PS2_STUB_LIST(PS2_RESOLVE_STUB)
#undef PS2_RESOLVE_STUB
        }

        return std::nullopt;
    }
}
namespace ps2_game_overrides
{
    AutoRegister::AutoRegister(const Descriptor &descriptor)
    {
        registerDescriptor(descriptor);
    }

    void registerDescriptor(const Descriptor &descriptor)
    {
        if (!descriptor.apply)
        {
            std::cerr << "[game_overrides] ignoring descriptor with null apply callback." << std::endl;
            return;
        }

        std::lock_guard<std::mutex> lock(registryMutex());
        descriptorRegistry().push_back(descriptor);
    }

    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName)
    {
        const auto resolved = resolveHandlerByName(handlerName);
        if (!resolved.has_value())
        {
            std::cerr << "[game_overrides] unresolved handler '" << handlerName
                      << "' for address 0x" << std::hex << address << std::dec << std::endl;
            return false;
        }

        return runtime.replaceFunction(address, resolved.value());
    }

    void applyMatching(PS2Runtime &runtime,
                       const std::string &elfPath,
                       uint32_t entry,
                       uint32_t fileCrc32,
                       bool fileCrcValid)
    {

        std::vector<Descriptor> descriptors;
        {
            std::lock_guard<std::mutex> lock(registryMutex());
            descriptors = descriptorRegistry();
        }

        if (descriptors.empty())
        {
            return;
        }

        const std::string elfName = basenameFromPath(elfPath);
        size_t appliedCount = 0;
        for (const Descriptor &descriptor : descriptors)
        {
            if (!descriptor.apply)
            {
                continue;
            }

            if (descriptor.elfName && descriptor.elfName[0] != '\0')
            {
                if (!equalsIgnoreCaseAscii(descriptor.elfName, elfName))
                {
                    continue;
                }
            }

            if (descriptor.entry != 0u && descriptor.entry != entry)
            {
                continue;
            }

            if (descriptor.crc32 != 0u)
            {
                if (!fileCrcValid || fileCrc32 != descriptor.crc32)
                {
                    continue;
                }
            }

            const char *name = (descriptor.name && descriptor.name[0] != '\0')
                                   ? descriptor.name
                                   : "unnamed";
            RUNTIME_LOG("[game_overrides] applying '" << name << "'");
            descriptor.apply(runtime);
            ++appliedCount;
        }

        if (appliedCount > 0)
        {
            RUNTIME_LOG("[game_overrides] applied " << appliedCount << " matching override(s).");
        }
    }
}

// TODO(remove)：3D 场景整段同步循环的归因探针（只读，PS2X_EVT_PROBE=1 时安装）。
// 假设：事件场景状态机 0x36DA20 每轮被打回装载态，导致场景/对话框/立绘/语音一起重放。
namespace
{
    std::atomic<uint32_t> g_evtFrameCalls{0u};
    std::atomic<uint32_t> g_evtSceneTicks{0u};
    std::atomic<uint32_t> g_evtInterpCalls{0u};
    std::atomic<uint32_t> g_evtMsgReqCalls{0u};
    std::atomic<uint32_t> g_evtMsgDrvCalls{0u};
    uint32_t g_evtLastScene = 0u;
    int64_t g_evtStartMs = 0;

    bool evtProbeEnabled()
    {
        static const bool enabled = []()
        {
            const char *v = std::getenv("PS2X_EVT_PROBE");
            return v != nullptr && v[0] == '1' && v[1] == '\0';
        }();
        return enabled;
    }

    int64_t evtNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    uint32_t evtRead32(uint8_t *rdram, uint32_t address)
    {
        if (rdram == nullptr || address < 0x100000u || address > 0x1FFFFFCu)
        {
            return 0xFFFFFFFFu;
        }
        uint32_t value = 0u;
        std::memcpy(&value, rdram + address, sizeof(value));
        return value;
    }

    // 0x36DA20：事件场景状态机。状态字 [scene+0x960]（0..16 查表 0x7BC1B0）、
    // 装载闩锁 [scene+0x934]。只记录状态/闩锁变化与每秒心跳。
    void evtSceneStateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static std::atomic<uint32_t> s_calls{0u};
        static uint32_t s_lastState = 0xFFFFFFFFu;
        static uint32_t s_lastLatch = 0xFFFFFFFFu;
        const uint32_t n = s_calls.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const uint32_t a0 = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t scene = evtRead32(rdram, a0 + 0x3Cu);
        if (scene >= 0x100000u && scene < 0x2000000u)
        {
            g_evtLastScene = scene;
        }
        const uint32_t state = evtRead32(rdram, scene + 0x960u);
        const uint32_t latch = evtRead32(rdram, scene + 0x934u);
        if (state != s_lastState || latch != s_lastLatch || (n % 600u) == 1u)
        {
            const int64_t t = (g_evtStartMs != 0) ? (evtNowMs() - g_evtStartMs) : 0;
            RUNTIME_LOG("[evt] n=" << n << " t=" << t << "ms a0=0x" << std::hex << a0
                                   << " ra=0x" << ra << " scene=0x" << scene
                                   << " hs=0x" << evtRead32(rdram, scene + 0x93Cu) << " st=" << std::dec
                                   << state << " latch=" << latch << std::endl);
        }
        s_lastState = state;
        s_lastLatch = latch;
        sub_0036DA20_0x36da20(rdram, ctx, runtime);
    }

    // 0x3B5530/0x3B5B20/0x3B5870：场景装载/初始化子函数（正常应每轮场景各跑少数次）。
    void evtSceneLoadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        static uint32_t s_counts[3] = {0u, 0u, 0u};
        int idx = -1;
        if (pc == 0x3B5530u)
        {
            idx = 0;
        }
        else if (pc == 0x3B5B20u)
        {
            idx = 1;
        }
        else if (pc == 0x3B5870u)
        {
            idx = 2;
        }
        if (idx >= 0)
        {
            ++s_counts[idx];
            if (s_counts[idx] <= 30u || (s_counts[idx] % 100u) == 0u)
            {
                RUNTIME_LOG("[evtload] pc=0x" << std::hex << pc << " a0=0x" << getRegU32(ctx, 4)
                                              << std::dec << " n=" << s_counts[idx] << std::endl);
            }
        }
        switch (pc)
        {
        case 0x3B5530u: sub_003B5530_0x3b5530(rdram, ctx, runtime); break;
        case 0x3B5B20u: sub_003B5B20_0x3b5b20(rdram, ctx, runtime); break;
        case 0x3B5870u: sub_003B5870_0x3b5870(rdram, ctx, runtime); break;
        default: break;
        }
    }

    // 0x108590：每帧更新里只该跑一次的场景初始化入口。
    void evtOneShotHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        if (s_n <= 10u || (s_n % 100u) == 0u)
        {
            RUNTIME_LOG("[evt1shot] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                        << std::dec << std::endl);
        }
        sub_00108590_0x108590(rdram, ctx, runtime);
    }

    // 0x3669C0：事件脚本解释器入口。只计数；另在前 200 次记录候选游标字段的变化。
    void evtInterpHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        static uint32_t s_lastA = 0xFFFFFFFFu;
        static uint32_t s_lastB = 0xFFFFFFFFu;
        static uint32_t s_lastC = 0xFFFFFFFFu;
        ++s_n;
        const uint32_t a0 = getRegU32(ctx, 4);
        const uint32_t a = evtRead32(rdram, a0 + 0x15Cu);
        const uint32_t b = evtRead32(rdram, a0 + 0x160u);
        const uint32_t c = evtRead32(rdram, a0 + 0x168u);
        if (s_n <= 200u && (a != s_lastA || b != s_lastB || c != s_lastC))
        {
            RUNTIME_LOG("[evtint] n=" << s_n << " a0=0x" << std::hex << a0 << std::dec
                                      << " a=" << a << " b=" << b << " c=" << c << std::endl);
        }
        s_lastA = a;
        s_lastB = b;
        s_lastC = c;
        g_evtInterpCalls.fetch_add(1u, std::memory_order_relaxed);
        sub_003669C0_0x3669c0(rdram, ctx, runtime);
    }

    void evtSceneTickHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_evtSceneTicks.fetch_add(1u, std::memory_order_relaxed);
        sub_003B55D0_0x3b55d0(rdram, ctx, runtime);
    }

    // 0x10A5B0：状态 14 创建异步读取句柄（H_AfsSetProc，proc=0x11A3E0）。
    void evtSceneReadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        if (s_n <= 10u || (s_n % 50u) == 0u)
        {
            RUNTIME_LOG("[evtread] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                       << " proc=0x" << getRegU32(ctx, 7) << std::dec << std::endl);
        }
        sub_0010A5B0_0x10a5b0(rdram, ctx, runtime);
    }

    // 0x3A2FB0：消息请求状态机；0x39F300：消息每帧驱动。
    void evtMsgReqHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_evtMsgReqCalls.fetch_add(1u, std::memory_order_relaxed);
        sub_003A2FB0_0x3a2fb0(rdram, ctx, runtime);
    }

    void evtMsgDrvHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_evtMsgDrvCalls.fetch_add(1u, std::memory_order_relaxed);
        sub_0039F300_0x39f300(rdram, ctx, runtime);
    }

    // 允许读低地址（guest 0x0 起），用于看 [0x3C] 这类“空句柄”退化读取。
    uint32_t evtReadRaw(uint8_t *rdram, uint32_t address)
    {
        if (rdram == nullptr || address > 0x1FFFFFCu)
        {
            return 0xFFFFFFFFu;
        }
        uint32_t value = 0u;
        std::memcpy(&value, rdram + address, sizeof(value));
        return value;
    }

    // 0x194CC0：H_AfsSetProc 句柄创建入口。记录 string/proc/dtor/ctx 五个实参。
    void evtHandleCreateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        const uint32_t proc = getRegU32(ctx, 7);
        if (s_n <= 30u || proc == 0x36ED20u || proc == 0x1B9620u || proc == 0x1B92E0u)
        {
            RUNTIME_LOG("[evtnew] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                      << " str=0x" << getRegU32(ctx, 5) << " a2=0x" << getRegU32(ctx, 6)
                                      << " proc=0x" << proc << " dtor=0x" << getRegU32(ctx, 8)
                                      << " ctx=0x" << getRegU32(ctx, 9) << " ra=0x" << getRegU32(ctx, 31)
                                      << std::dec << std::endl);
        }
        sub_00194CC0_0x194cc0(rdram, ctx, runtime);
    }

    // 0x10A560：状态 15 的读取完成判定。记录句柄字段、退化读取链与返回值。
    void evtReadWaitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        const uint32_t handle = getRegU32(ctx, 4);
        const bool log = s_n <= 60u || (s_n % 200u) == 0u;
        uint32_t w30 = 0u, w34 = 0u, w38 = 0u, w3c = 0u, w3cval = 0u;
        if (log)
        {
            w30 = evtReadRaw(rdram, handle + 0x30u);
            w34 = evtReadRaw(rdram, handle + 0x34u);
            w38 = evtReadRaw(rdram, handle + 0x38u);
            w3c = evtReadRaw(rdram, handle + 0x3Cu);
            w3cval = evtReadRaw(rdram, w3c);
        }
        sub_0010A560_0x10a560(rdram, ctx, runtime);
        if (log)
        {
            RUNTIME_LOG("[evtwait] n=" << s_n << " h=0x" << std::hex << handle
                                       << " w30=" << w30 << " proc=" << w34 << " dtor=" << w38
                                       << " ctx=" << w3c << " [ctx]=" << w3cval
                                       << std::dec << " ret=" << getRegU32(ctx, 2) << std::endl);
        }
    }

    // 0x397400：写 [scene+0x970]（消息号）；0x397410/0x397FD0：状态 16 推进消息前的两个判据。
    void evtMesnoWriteHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        if (s_n <= 30u)
        {
            RUNTIME_LOG("[evtmesno] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                        << " mesno=" << std::dec << getRegU32(ctx, 5) << std::endl);
        }
        sub_00397400_0x397400(rdram, ctx, runtime);
    }

    void evtMesnoQueryHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        sub_00397410_0x397410(rdram, ctx, runtime);
        if (s_n <= 30u)
        {
            RUNTIME_LOG("[evtquery] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                        << std::dec << " ret=" << getRegU32(ctx, 2) << std::endl);
        }
    }

    void evtReadObjHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        sub_00397FD0_0x397fd0(rdram, ctx, runtime);
        if (s_n <= 30u)
        {
            RUNTIME_LOG("[evtobj] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                      << " ret=0x" << getRegU32(ctx, 2) << std::dec << std::endl);
        }
    }

    // 0x3941E0：按 descriptor 段表构造事件数据对象（+0x60 = type 0x1B 消息表段）。
    void evtBuildHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        sub_003941E0_0x3941e0(rdram, ctx, runtime);
        if (s_n <= 30u)
        {
            RUNTIME_LOG("[evtbuild] n=" << s_n << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                        << " a0=0x" << getRegU32(ctx, 4)
                                        << " a1=0x" << getRegU32(ctx, 5) << " a2=0x" << getRegU32(ctx, 6)
                                        << " a3=0x" << getRegU32(ctx, 7) << " t0=0x" << getRegU32(ctx, 8)
                                        << " ret=0x" << getRegU32(ctx, 2) << std::dec << std::endl);
        }
    }

    // 0x393D20：事件场景复位（memset [scene+0x960..0x97C]，状态回 0/1、mesno 回 0）。
    // 若它在片段结束时反复被调，就是「3D+2D 同步回到片段开头」的直接候选。
    void evtResetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        const uint32_t scene = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t st0 = evtRead32(rdram, scene + 0x960u);
        const uint32_t mesno0 = evtRead32(rdram, scene + 0x970u);
        sub_00393D20_0x393d20(rdram, ctx, runtime);
        if (s_n <= 40u)
        {
            RUNTIME_LOG("[evtreset] n=" << s_n << " scene=0x" << std::hex << scene
                                        << " ra=0x" << ra << std::dec << " st0=" << st0
                                        << " mesno0=" << mesno0
                                        << " -> st=" << evtRead32(rdram, scene + 0x960u)
                                        << " mesno=" << evtRead32(rdram, scene + 0x970u) << std::endl);
        }
    }

    // 0x36E1F0：事件子节点卸载→重建 FSM。a0 是事件对象，scene=[a0+0x3C]，状态在 [scene+0x8E0]。
    // 若它每 21.5s 回到状态 0，即整段 3D/UI 动画被卸载重建。
    void evtRebuildHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        const uint32_t scene = evtRead32(rdram, getRegU32(ctx, 4) + 0x3Cu);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t st0 = evtRead32(rdram, scene + 0x8E0u);
        sub_0036E1F0_0x36e1f0(rdram, ctx, runtime);
        const uint32_t st1 = evtRead32(rdram, scene + 0x8E0u);
        if (s_n <= 40u || st1 < st0)
        {
            RUNTIME_LOG("[evtrebuild] n=" << s_n << " scene=0x" << std::hex << scene
                                          << " ra=0x" << ra << std::dec << " st=" << st0
                                          << " -> " << st1 << std::endl);
        }
    }

    // 0x1B9620：事件节点 mt 任务。h=a0，node=[h+0x3C]，状态 [node+0]（0..18 查表 0x7C86E0）。
    // 状态 7 挂载 EventViewer（0x36F2A0）。只在节点/状态变化时打印，用于判断是否每轮新建 node。
    void evtNodeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        static uint32_t s_lastNode = 0xFFFFFFFFu;
        static uint32_t s_lastSt = 0xFFFFFFFFu;
        ++s_n;
        const uint32_t h = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t node = evtRead32(rdram, h + 0x3Cu);
        const uint32_t st = evtRead32(rdram, node);
        if (node != s_lastNode || st != s_lastSt || (s_n % 600u) == 1u)
        {
            RUNTIME_LOG("[evtnode] n=" << s_n << " h=0x" << std::hex << h << " node=0x" << node
                                       << " ra=0x" << ra << std::dec << " st=" << st
                                       << " f4=" << evtRead32(rdram, node + 0x4u)
                                       << " f14=" << evtRead32(rdram, node + 0x14u)
                                       << " f3c=0x" << std::hex << evtRead32(rdram, node + 0x3Cu)
                                       << " f38=0x" << evtRead32(rdram, node + 0x38u)
                                       << " p34=0x" << std::hex << evtRead32(rdram, h + 0x34u)
                                       << " mC=0x" << evtRead32(rdram, evtRead32(rdram, node + 0x38u) + 0xCu)
                                       << " m10=0x" << evtRead32(rdram, evtRead32(rdram, node + 0x38u) + 0x10u)
                                       << " m14=0x" << evtRead32(rdram, evtRead32(rdram, node + 0x38u) + 0x14u)
                                       << std::dec
                                       << std::endl);
        }
        s_lastNode = node;
        s_lastSt = st;
        sub_001B9620_0x1b9620(rdram, ctx, runtime);
    }

    // 0x1B92E0：与 0x1B9620 相邻切片的另一入口（a0=管理器, a1=节点）。只计数，确认谁是每帧 proc。
    void evtNodeInitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        if (s_n <= 20u || (s_n % 600u) == 0u)
        {
            RUNTIME_LOG("[evtinit] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                       << " a1=0x" << getRegU32(ctx, 5) << " ra=0x" << getRegU32(ctx, 31)
                                       << std::dec << std::endl);
        }
        sub_001B92E0_0x1b92e0(rdram, ctx, runtime);
    }

    // 0x36F2A0：把 EventViewer（proc=0x36ED20）注册为 mt 任务。记录参数与调用者。
    void evtMountHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        ++s_n;
        if (s_n <= 30u)
        {
            RUNTIME_LOG("[evtmount] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                        << " a1=0x" << getRegU32(ctx, 5) << " ra=0x" << getRegU32(ctx, 31)
                                        << std::dec << std::endl);
        }
        sub_0036F2A0_0x36f2a0(rdram, ctx, runtime);
    }

    // 0x36ED20：EventViewer 任务入口（调度器 0x194060 经 [h+0x34] 调用）。
    void evtViewerHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        static uint32_t s_lastMesno = 0xFFFFFFFFu;
        ++s_n;
        if (s_n <= 30u)
        {
            const uint32_t h = getRegU32(ctx, 4);
            RUNTIME_LOG("[evtview] n=" << s_n << " h=0x" << std::hex << h
                                       << " scene=0x" << evtRead32(rdram, h + 0x3Cu)
                                       << " ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl);
        }
        {
            const uint32_t h = getRegU32(ctx, 4);
            const uint32_t scene = evtRead32(rdram, h + 0x3Cu);
            const uint32_t mesno = evtRead32(rdram, scene + 0x970u);
            if (mesno != s_lastMesno)
            {
                RUNTIME_LOG("[evtmesno] n=" << s_n << " mesno=0x" << std::hex << mesno << " scene=0x"
                                            << scene << " ctx=0x" << evtRead32(rdram, scene + 0x934u)
                                            << std::dec << std::endl);
                s_lastMesno = mesno;
            }
            // [scene+0x934] 是 0x397DB0 建的任务节点，+0x3C 指向 ctx；
            // ctx+0xC/+0x10 是资源键，+0x14 是 mesno，+0x18 是查表解析结果。
            static uint32_t s_lastKey = 0xFFFFFFFFu;
            static uint32_t s_lastRes = 0xFFFFFFFFu;
            const uint32_t node = evtRead32(rdram, scene + 0x934u);
            const uint32_t c = evtRead32(rdram, node + 0x3Cu);
            const uint32_t key = evtRead32(rdram, c + 0x10u);
            const uint32_t res = evtRead32(rdram, c + 0x18u);
            if (key != s_lastKey || res != s_lastRes)
            {
                // 0x3BD4C0 用 [0x95D624]..[0x95D628] 的 8 字节条目表匹配 (u16, u8)。
                const uint32_t t0 = evtRead32(rdram, 0x95D624u);
                const uint32_t t1 = evtRead32(rdram, 0x95D628u);
                RUNTIME_LOG("[evtctx] n=" << s_n << " ctx=0x" << std::hex << c << " kC=0x"
                                          << evtRead32(rdram, c + 0xCu) << " k10=0x" << key
                                          << " k14=0x" << evtRead32(rdram, c + 0x14u) << " res=0x"
                                          << res << " tbl=0x" << t0 << "..0x" << t1);
                const uint32_t cnt = (t1 > t0 && (t1 - t0) < 0x10000u) ? ((t1 - t0) / 8u) : 0u;
                RUNTIME_LOG(" cnt=" << std::dec << cnt << std::hex);
                for (uint32_t i = 0; i < cnt && i < 10u; ++i)
                {
                    RUNTIME_LOG(" e" << std::dec << i << "=(" << std::hex
                                     << (evtRead32(rdram, t0 + i * 8u) & 0xFFFFu) << ","
                                     << ((evtRead32(rdram, t0 + i * 8u + 4u) >> 16) & 0xFFu) << ")");
                }
                RUNTIME_LOG(std::endl);
                s_lastKey = key;
                s_lastRes = res;
            }
        }
        sub_0036ED20_0x36ed20(rdram, ctx, runtime);
    }

    // 0x36ECC0 / 0x36EC20 / 0x36E590：EventViewer 收尾 -> 拆对象 -> 事件续跑 的下游链。
    // 只计数并记录前若干次，用于判定状态 16 之后实际走了哪条链、0x36E590 是否被执行。
    void evtChainHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        static uint32_t s_counts[3] = {0u, 0u, 0u};
        int idx = -1;
        if (pc == 0x36ECC0u)
        {
            idx = 0;
        }
        else if (pc == 0x36EC20u)
        {
            idx = 1;
        }
        else if (pc == 0x36E590u)
        {
            idx = 2;
        }
        if (idx >= 0)
        {
            ++s_counts[idx];
            if (s_counts[idx] <= 20u)
            {
                RUNTIME_LOG("[evtchain] pc=0x" << std::hex << pc << " a0=0x" << getRegU32(ctx, 4)
                                               << " ra=0x" << getRegU32(ctx, 31) << std::dec
                                               << " n=" << s_counts[idx] << std::endl);
            }
        }
        switch (pc)
        {
        case 0x36ECC0u: sub_0036ECC0_0x36ecc0(rdram, ctx, runtime); break;
        case 0x36EC20u: sub_0036EC20_0x36ec20(rdram, ctx, runtime); break;
        case 0x36E590u: sub_0036E590_0x36e590(rdram, ctx, runtime); break;
        default: break;
        }
    }

    // 0x194DF0：任务启动 API（写 [task+0x34]=proc、[task+0x3C]=参数、[task+0x1C]=1）。
    // 只记录事件区 proc（0x100000..0x2000000）的调用，用于定位“谁把 proc 装回 0x1B9620”。
    void evtSpawnHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        static uint32_t s_hits = 0u;
        const uint32_t proc = getRegU32(ctx, 6);
        ++s_n;
        if (proc >= 0x100000u && proc < 0x2000000u && s_hits < 120u)
        {
            ++s_hits;
            RUNTIME_LOG("[evtspawn] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                        << " a1=0x" << getRegU32(ctx, 5) << " proc=0x" << proc
                                        << " a3=0x" << getRegU32(ctx, 7) << " a4=0x" << getRegU32(ctx, 8)
                                        << " ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl);
        }
        sub_00194DF0_0x194df0(rdram, ctx, runtime);
    }

    // 0x194D20：任务挂链/启动的上层封装（a0=链根、a1=槽位、a2=proc、a3=dtor、a4=上下文）。
    // 记录调用者 ra，用来定位“谁把 proc=0x1B9620 的事件节点装回去”。
    void evtSpawn2Hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_n = 0u;
        static uint32_t s_hits = 0u;
        const uint32_t proc = getRegU32(ctx, 6);
        ++s_n;
        if (proc >= 0x100000u && proc < 0x2000000u && s_hits < 120u)
        {
            ++s_hits;
            RUNTIME_LOG("[evtspawn2] n=" << s_n << " a0=0x" << std::hex << getRegU32(ctx, 4)
                                         << " a1=0x" << getRegU32(ctx, 5) << " proc=0x" << proc
                                         << " a3=0x" << getRegU32(ctx, 7) << " a4=0x" << getRegU32(ctx, 8)
                                         << " ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl);
        }
        sub_00194D20_0x194d20(rdram, ctx, runtime);
    }

    // 0x180480 / 0x1813B0 / 0x16EC00：消息命令派发、按记录索引建节点、写忙碌标志 [0x8386AC]。
    // 用于判定“为什么每轮又选中同一条消息记录”。
    void evtMsgDispatchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        static uint32_t s_counts[3] = {0u, 0u, 0u};
        int idx = -1;
        if (pc == 0x180480u)
        {
            idx = 0;
        }
        else if (pc == 0x1813B0u)
        {
            idx = 1;
        }
        else if (pc == 0x16EC00u)
        {
            idx = 2;
        }
        if (idx >= 0)
        {
            ++s_counts[idx];
            if (s_counts[idx] <= 40u)
            {
                RUNTIME_LOG("[evtmsg] pc=0x" << std::hex << pc << " a0=0x" << getRegU32(ctx, 4)
                                             << " a1=0x" << getRegU32(ctx, 5) << " ra=0x"
                                             << getRegU32(ctx, 31) << std::dec << " n=" << s_counts[idx]
                                             << " busy=" << evtRead32(rdram, 0x8386ACu)
                                             << " aa=" << evtRead32(rdram, 0x8386AAu) << std::endl);
                if (idx == 1)
                {
                    // 0x3BD3A0 固定返回 0x95D558；表指针 = [0x95D558]，记录 = 表 + idx*24。
                    const uint32_t table = evtRead32(rdram, 0x95D558u);
                    const uint32_t rec = table + getRegU32(ctx, 5) * 24u;
                    RUNTIME_LOG("[evtrec] i=" << getRegU32(ctx, 5) << " tbl=0x" << std::hex << table
                                              << " rec=0x" << rec
                                              << " w=" << evtRead32(rdram, rec)
                                              << "," << evtRead32(rdram, rec + 4u)
                                              << "," << evtRead32(rdram, rec + 8u)
                                              << "," << evtRead32(rdram, rec + 12u)
                                              << "," << evtRead32(rdram, rec + 16u)
                                              << "," << evtRead32(rdram, rec + 20u) << std::dec
                                              << " id=" << (evtRead32(rdram, rec + 4u) & 0xFFFFu)
                                              << " b6=" << ((evtRead32(rdram, rec + 4u) >> 16) & 0xFFu)
                                              << " b7=" << ((evtRead32(rdram, rec + 4u) >> 24) & 0xFFu)
                                              << std::endl);
                }
            }
        }
        switch (pc)
        {
        case 0x180480u: sub_00180480_0x180480(rdram, ctx, runtime); break;
        case 0x1813B0u: sub_001813B0_0x1813b0(rdram, ctx, runtime); break;
        case 0x16EC00u: sub_0016EC00_0x16ec00(rdram, ctx, runtime); break;
        default: break;
        }
    }

    // 0x397DB0：消息对象入口。只记录入参（返回后 r2 会被续跑代码覆盖，不可靠）。
    void evtMsgObjHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_hits = 0u;
        if (s_hits < 60u)
        {
            ++s_hits;
            RUNTIME_LOG("[evtmsgobj] a0=0x" << std::hex << getRegU32(ctx, 4)
                                            << " a1=0x" << getRegU32(ctx, 5)
                                            << " a2=0x" << getRegU32(ctx, 6)
                                            << " a3=0x" << getRegU32(ctx, 7) << std::dec << std::endl);
        }
        sub_00397DB0_0x397db0(rdram, ctx, runtime);
    }

    // 0x10A6A0：每帧场景更新入口。每秒输出 frame/scene/interp 三类计数。
    void evtFrameHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_evtFrameCalls.fetch_add(1u, std::memory_order_relaxed);
        const int64_t now = evtNowMs();
        if (g_evtStartMs == 0)
        {
            g_evtStartMs = now;
        }
        static int64_t s_lastMs = 0;
        if (s_lastMs == 0)
        {
            s_lastMs = now;
        }
        if (now - s_lastMs >= 1000)
        {
            const int64_t dt = now - s_lastMs;
            s_lastMs = now;
            const uint32_t frames = g_evtFrameCalls.exchange(0u);
            const uint32_t ticks = g_evtSceneTicks.exchange(0u);
            const uint32_t interp = g_evtInterpCalls.exchange(0u);
            const uint32_t msgReq = g_evtMsgReqCalls.exchange(0u);
            const uint32_t msgDrv = g_evtMsgDrvCalls.exchange(0u);
            const uint32_t scene = g_evtLastScene;
            const uint32_t mesno = evtRead32(rdram, scene + 0x970u);
            const uint32_t hs = evtRead32(rdram, scene + 0x93Cu);
            const uint32_t hctx = evtRead32(rdram, hs + 0x3Cu);
            const uint32_t hst = evtRead32(rdram, hctx);
            const uint32_t r978 = evtRead32(rdram, scene + 0x978u);
            const uint32_t s8 = evtRead32(rdram, scene + 0x8u);
            const uint32_t s860 = (s8 != 0xFFFFFFFFu) ? evtRead32(rdram, s8 + 0x60u) : 0xFFFFFFFFu;
            static uint32_t s_sec_seen[4] = {0u, 0u, 0u, 0u};
            static uint32_t s_sec_count = 0u;
            bool dump_sec = false;
            if (s8 >= 0x100000u && s8 < 0x2000000u && s_sec_count < 4u)
            {
                dump_sec = true;
                for (uint32_t k = 0u; k < s_sec_count; ++k)
                {
                    if (s_sec_seen[k] == s8)
                    {
                        dump_sec = false;
                        break;
                    }
                }
                if (dump_sec)
                {
                    s_sec_seen[s_sec_count++] = s8;
                }
            }
            if (dump_sec)
            {
                const uint32_t hdr = evtRead32(rdram, s8 + 0x10u);
                const uint32_t cnt = evtRead32(rdram, hdr + 0x10u);
                const uint32_t tbl = evtRead32(rdram, s8 + 0x14u);
                RUNTIME_LOG("[evtsec] obj=0x" << std::hex << s8 << " hdr=0x" << hdr << " tbl=0x" << tbl
                                              << std::dec << " cnt=" << cnt << std::endl);
                if (cnt > 0u && cnt < 64u)
                {
                    const uint32_t show = (cnt < 16u) ? cnt : 16u;
                    for (uint32_t i = 0u; i < show; ++i)
                    {
                        const uint32_t entry = tbl + i * 16u;
                        RUNTIME_LOG("[evtsec] i=" << i << " type=" << evtRead32(rdram, entry)
                                                  << " off=0x" << std::hex << evtRead32(rdram, entry + 0xCu)
                                                  << std::dec << std::endl);
                    }
                }
            }
            RUNTIME_LOG("[rate] t=" << (now - g_evtStartMs) << "ms fps="
                                    << (dt > 0 ? (static_cast<int64_t>(frames) * 1000 / dt) : 0)
                                    << " scene=" << ticks << " interp=" << interp
                                    << " msgReq=" << msgReq << " msgDrv=" << msgDrv
                                    << " mesno=" << mesno << " r978=" << r978 << " hs=0x" << std::hex << hs
                                    << " hctx=0x" << hctx << " s8=0x" << s8
                                    << " s860=0x" << s860 << " hst=" << std::dec << hst << std::endl);
        }
        sub_0010A6A0_0x10a6a0(rdram, ctx, runtime);
    }

    void applyP3FesEventProbe(PS2Runtime &runtime)
    {
        if (!evtProbeEnabled())
        {
            return;
        }
        g_evtStartMs = evtNowMs();
        const bool ok = runtime.replaceFunction(0x36DA20u, &evtSceneStateHook) &&
                        runtime.replaceFunction(0x3B5530u, &evtSceneLoadHook) &&
                        runtime.replaceFunction(0x3B5B20u, &evtSceneLoadHook) &&
                        runtime.replaceFunction(0x3B5870u, &evtSceneLoadHook) &&
                        runtime.replaceFunction(0x108590u, &evtOneShotHook) &&
                        runtime.replaceFunction(0x3669C0u, &evtInterpHook) &&
                        runtime.replaceFunction(0x3B55D0u, &evtSceneTickHook) &&
                        runtime.replaceFunction(0x10A5B0u, &evtSceneReadHook) &&
                        runtime.replaceFunction(0x10A560u, &evtReadWaitHook) &&
                        runtime.replaceFunction(0x194CC0u, &evtHandleCreateHook) &&
                        runtime.replaceFunction(0x397400u, &evtMesnoWriteHook) &&
                        runtime.replaceFunction(0x397410u, &evtMesnoQueryHook) &&
                        runtime.replaceFunction(0x397FD0u, &evtReadObjHook) &&
                        runtime.replaceFunction(0x3941E0u, &evtBuildHook) &&
                        runtime.replaceFunction(0x3A2FB0u, &evtMsgReqHook) &&
                        runtime.replaceFunction(0x39F300u, &evtMsgDrvHook) &&
                        runtime.replaceFunction(0x393D20u, &evtResetHook) &&
                        runtime.replaceFunction(0x36E1F0u, &evtRebuildHook) &&
                        runtime.replaceFunction(0x1B9620u, &evtNodeHook) &&
                        runtime.replaceFunction(0x1B92E0u, &evtNodeInitHook) &&
                        runtime.replaceFunction(0x36F2A0u, &evtMountHook) &&
                        runtime.replaceFunction(0x36ED20u, &evtViewerHook) &&
                        runtime.replaceFunction(0x10A6A0u, &evtFrameHook) &&
                        runtime.replaceFunction(0x36ECC0u, &evtChainHook) &&
                        runtime.replaceFunction(0x36EC20u, &evtChainHook) &&
                        runtime.replaceFunction(0x36E590u, &evtChainHook) &&
                        runtime.replaceFunction(0x194DF0u, &evtSpawnHook) &&
                        runtime.replaceFunction(0x194D20u, &evtSpawn2Hook) &&
                        runtime.replaceFunction(0x180480u, &evtMsgDispatchHook) &&
                        runtime.replaceFunction(0x1813B0u, &evtMsgDispatchHook) &&
                        runtime.replaceFunction(0x16EC00u, &evtMsgDispatchHook) &&
                        runtime.replaceFunction(0x397DB0u, &evtMsgObjHook);
        RUNTIME_LOG("[evtprobe] install=" << (ok ? 1 : 0) << std::endl);
    }
}

PS2_REGISTER_GAME_OVERRIDE("p3fes-event-probe", "", 0u, 0u, &applyP3FesEventProbe)
