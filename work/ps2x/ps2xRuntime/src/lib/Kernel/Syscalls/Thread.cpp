#include "Common.h"
#include "Thread.h"
#include "runtime/ee_scheduler.h"
#include "ps2_log.h"

#include <chrono>
#include <cstdlib>
#include <unordered_map>

namespace ps2_syscalls
{
    namespace
    {
        bool threadProbeEnabled()
        {
            static const bool enabled = []()
            {
                const char *v = std::getenv("PS2X_THREAD_PROBE");
                return v != nullptr && v[0] != '\0' && v[0] != '0';
            }();
            return enabled;
        }

        // 模拟"翻转到真正上屏要下一场才完成"：线程睡下后的同一场内，
        // ReferThreadStatus 不报 WAIT，这样游戏自己的 VBlank 回调会晚一场再唤醒它
        // （循环周期 2 场 = 30fps，与真机/PCSX2 的呈现延迟一致）。
        // 按场号计数而不是墙上时间：宿主快慢、调度抖动都不会改变判定。
        std::unordered_map<int, uint64_t> &sleepTicks()
        {
            static std::unordered_map<int, uint64_t> ticks;
            return ticks;
        }

        bool flipLatencyHidesWake(int threadId, uint64_t nowTick)
        {
            const auto it = sleepTicks().find(threadId);
            if (it == sleepTicks().end())
            {
                return false;
            }
            // 睡下后的一场之内（含紧接着的下一场 VBlank）仍然报 RUN：
            // 游戏要等的那张"上屏完成"信号要下一场才到，所以唤醒必须晚一场。
            return nowTick - it->second <= 1u;
        }

        EeScheduler &scheduler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            EeScheduler &result = runtime->eeScheduler();
            result.bindMainContextForSyscall(*ctx, rdram);
            return result;
        }

        int rawThreadStatus(EeThreadStatus status)
        {
            switch (status)
            {
            case EeThreadStatus::Running:
                return THS_RUN;
            case EeThreadStatus::Ready:
                return THS_READY;
            case EeThreadStatus::Waiting:
                return THS_WAIT;
            case EeThreadStatus::WaitingSuspended:
                return THS_WAITSUSPEND;
            case EeThreadStatus::Suspended:
                return THS_SUSPEND;
            case EeThreadStatus::Dormant:
                return THS_DORMANT;
            }
            return THS_DORMANT;
        }

        int rawWaitType(EeWaitReason reason)
        {
            switch (reason)
            {
            case EeWaitReason::Sleep:
                return TSW_SLEEP;
            case EeWaitReason::Semaphore:
                return TSW_SEMA;
            case EeWaitReason::EventFlag:
                return TSW_EVENT;
            case EeWaitReason::VSync:
                return 4;
            case EeWaitReason::External:
            case EeWaitReason::Mpeg:
                return 5;
            case EeWaitReason::None:
                return TSW_NONE;
            }
            return TSW_NONE;
        }

        int waitId(const GuestThread &thread)
        {
            if (thread.wait.reason == EeWaitReason::Semaphore)
            {
                return std::get<EeSemaphoreWait>(thread.wait.payload).id;
            }
            if (thread.wait.reason == EeWaitReason::EventFlag)
            {
                return std::get<EeEventFlagWait>(thread.wait.payload).id;
            }
            return 0;
        }

        [[noreturn]] void exitThreadWithHandlers(int tid,
                                                 R5900Context *ctx,
                                                 PS2Runtime *runtime,
                                                 bool deleteThread)
        {
            EeScheduler &ee = runtime->eeScheduler();
            const auto handlers = runtime->takeEeExitHandlers(tid);
            std::vector<GuestInvocation> invocations;
            invocations.reserve(handlers.size());
            for (const PS2Runtime::EeExitHandlerRegistration &handler : handlers)
            {
                if (handler.function == 0u || !runtime->hasFunction(handler.function))
                {
                    continue;
                }
                GuestInvocation invocation{};
                invocation.kind = GuestInvocationKind::ExitHandler;
                invocation.context = *ctx;
                invocation.context.pc = handler.function;
                SET_GPR_U32(&invocation.context, 4, handler.argument);
                SET_GPR_U32(&invocation.context, 29, ee.invocationStackTop());
                SET_GPR_U32(&invocation.context, 31, 0u);
                invocations.push_back(std::move(invocation));
            }
            if (invocations.empty())
            {
                ee.exitCurrent(deleteThread);
            }
            invocations.back().onComplete = [runtime, deleteThread](const R5900Context &, R5900Context &)
            {
                runtime->eeScheduler().exitCurrent(deleteThread);
            };
            ee.invokeCurrentSequence(std::move(invocations));
        }

        void changePriorityImpl(uint8_t *rdram,
                                R5900Context *ctx,
                                PS2Runtime *runtime,
                                bool interruptSafe)
        {
            EeScheduler &ee = scheduler(rdram, ctx, runtime);
            const int id = static_cast<int>(getRegU32(ctx, 4));
            const int priority = static_cast<int>(getRegU32(ctx, 5));
            int oldPriority = 0;
            const int result = ee.changePriority(id, priority, interruptSafe, oldPriority);
            if (threadProbeEnabled() && (id == 0 || id == 1))
            {
                static std::atomic<uint32_t> s_prioLog{0u};
                if (s_prioLog.fetch_add(1u) < 40u)
                {
                    RUNTIME_LOG("[ee:prio] id=" << id << " prio=" << priority
                                                << " ret=" << result
                                                << " caller=" << ee.currentThreadId()
                                                << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                                << std::dec << std::endl);
                }
            }
            setReturnS32(ctx, result);
            ee.transferIfRequested(interruptSafe);
        }

        void rotateReadyQueueImpl(uint8_t *rdram,
                                  R5900Context *ctx,
                                  PS2Runtime *runtime,
                                  bool interruptSafe)
        {
            EeScheduler &ee = scheduler(rdram, ctx, runtime);
            const int result = ee.rotateReadyQueue(static_cast<int>(getRegU32(ctx, 4)), interruptSafe);
            setReturnS32(ctx, result);
            ee.transferIfRequested(interruptSafe);
        }

        void wakeupThreadImpl(uint8_t *rdram,
                              R5900Context *ctx,
                              PS2Runtime *runtime,
                              bool interruptSafe)
        {
            EeScheduler &ee = scheduler(rdram, ctx, runtime);
            const int target = static_cast<int>(getRegU32(ctx, 4));
            const int result = ee.wakeupThread(target, interruptSafe);
            if (threadProbeEnabled())
            {
                static std::atomic<uint32_t> s_wakeLog{0u};
                const uint32_t n = s_wakeLog.fetch_add(1u, std::memory_order_relaxed);
                if (n < 300u || target == 1 || target == 5 || target == 6)
                {
                    RUNTIME_LOG("[ee:wakeup] target=" << target
                                                      << " tid=" << ee.currentThreadId()
                                                      << " result=" << result
                                                      << " n=" << n
                                                      << " ra=0x" << std::hex << getRegU32(ctx, 31) << std::dec
                                                      << std::endl);
                }
            }
            setReturnS32(ctx, result);
            ee.transferIfRequested(interruptSafe);
        }

        void releaseWaitImpl(uint8_t *rdram,
                             R5900Context *ctx,
                             PS2Runtime *runtime,
                             bool interruptSafe)
        {
            EeScheduler &ee = scheduler(rdram, ctx, runtime);
            const int result = ee.releaseWait(static_cast<int>(getRegU32(ctx, 4)), interruptSafe);
            setReturnS32(ctx, result);
            ee.transferIfRequested(interruptSafe);
        }
    }

    void FlushCache(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        setReturnS32(ctx, KE_OK);
    }

    void iFlushCache(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        FlushCache(rdram, ctx, runtime);
    }

    void EnableCache(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        setReturnS32(ctx, KE_OK);
    }

    void DisableCache(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        setReturnS32(ctx, KE_OK);
    }

    void ResetEE(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        setReturnS32(ctx, KE_OK);
    }

    void SetMemoryMode(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        setReturnS32(ctx, KE_OK);
    }

    void InitThread(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        setReturnS32(ctx, EeScheduler::kMainThreadId);
    }

    void CreateThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t address = getRegU32(ctx, 4);
        if (address == 0u)
        {
            setReturnS32(ctx, KE_ERROR);
            return;
        }
        const auto *param = getEeGuestStruct<ee_thread_t>(rdram, address);
        if (!param)
        {
            setReturnS32(ctx, KE_ERROR);
            return;
        }
        if (param->initial_priority == 0)
        {
            static std::atomic<uint32_t> s_specDump{0u};
            if (s_specDump.fetch_add(1u) < 8u)
            {
                const uint32_t *words = reinterpret_cast<const uint32_t *>(param);
                std::ostringstream dump;
                dump << std::hex;
                for (int i = 0; i < 10; ++i)
                    dump << (i == 0 ? "0x" : " 0x") << words[i];
                RUNTIME_LOG("[ee:thread-spec] ptr=0x" << address
                                                        << " words=" << dump.str()
                                                        << " ra=0x" << getRegU32(ctx, 31)
                                                        << std::dec << std::endl);
            }
        }

        if (param->stack_size < 0)
        {
            setReturnS32(ctx, KE_ERROR);
            return;
        }
        if (param->stack != 0u)
        {
            uint32_t stackOffset = 0u;
            bool scratch = false;
            if (!resolveEeGuestRange(param->stack,
                                     static_cast<size_t>(param->stack_size),
                                     stackOffset,
                                     scratch))
            {
                RUNTIME_LOG("[ee:create-fail] entry=0x" << std::hex << param->func
                                                        << " stack=0x" << param->stack
                                                        << " size=0x" << static_cast<uint32_t>(param->stack_size)
                                                        << std::dec << " reason=stack-range" << std::endl);
                setReturnS32(ctx, KE_ERROR);
                return;
            }
        }

        // PS2SDK EE t_ee_thread: status, func, stack, stack_size, gp_reg,
        // initial_priority, current_priority, attr, option.
        const EeThreadCreateParams decoded{
            param->attr,
            param->func,
            param->stack,
            static_cast<uint32_t>(param->stack_size),
            param->gp_reg,
            param->initial_priority,
            param->option,
        };
        const int newThreadId = scheduler(rdram, ctx, runtime).createThread(decoded);
        RUNTIME_LOG("[ee:create-call] entry=0x" << std::hex << param->func
                                                << " stack=0x" << param->stack
                                                << " size=0x" << static_cast<uint32_t>(param->stack_size)
                                                << " gp=0x" << param->gp_reg
                                                << std::dec
                                                << " prio=" << param->initial_priority
                                                << " attr=0x" << std::hex << param->attr << std::dec
                                                << " id=" << newThreadId
                                                << std::endl);
        setReturnS32(ctx, newThreadId);
    }

    void DeleteThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        const int id = static_cast<int>(getRegU32(ctx, 4));
        uint32_t ownedStack = 0;
        const int result = ee.deleteThread(id, ownedStack);
        if (result == KE_OK)
        {
            runtime->removeEeExitHandlers(id);
        }
        if (ownedStack != 0u)
        {
            runtime->guestFree(ownedStack);
        }
        setReturnS32(ctx, result);
    }

    void StartThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        const int id = static_cast<int>(getRegU32(ctx, 4));
        const uint32_t arg = getRegU32(ctx, 5);
        GuestThread *target = ee.thread(id);
        if (!target)
        {
            setReturnS32(ctx, KE_UNKNOWN_THID);
            return;
        }
        if (target->status != EeThreadStatus::Dormant)
        {
            setReturnS32(ctx, KE_NOT_DORMANT);
            return;
        }
        if (!runtime->hasFunction(target->entry))
        {
            setReturnS32(ctx, KE_ERROR);
            return;
        }
        if (target->stack == 0u && target->stackSize != 0u)
        {
            target->stack = runtime->guestMalloc(target->stackSize, 16u);
            if (target->stack == 0u)
            {
                setReturnS32(ctx, KE_ERROR);
                return;
            }
            target->ownsStack = true;
        }
        const int result = ee.startThread(id, arg, *ctx, false);
        RUNTIME_LOG("[ee:start] id=" << id << " entry=0x" << std::hex << target->entry
                                     << " arg=0x" << arg << " ret=0x" << result
                                     << std::dec << std::endl);
        setReturnS32(ctx, result);
        ee.transferIfRequested(false);
    }

    void ExitThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        exitThreadWithHandlers(ee.currentThreadId(), ctx, runtime, false);
    }

    void ExitDeleteThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        exitThreadWithHandlers(ee.currentThreadId(), ctx, runtime, true);
    }

    void TerminateThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        uint32_t ownedStack = 0;
        const int result = ee.terminateThread(static_cast<int>(getRegU32(ctx, 4)), ownedStack, false);
        if (ownedStack != 0u)
        {
            runtime->guestFree(ownedStack);
        }
        setReturnS32(ctx, result);
    }

    void SuspendThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        const int target = static_cast<int>(getRegU32(ctx, 4));
        const int result = ee.suspendThread(target, false);
        if (threadProbeEnabled())
        {
            static std::atomic<uint32_t> s_sus{0u};
            const uint32_t n = s_sus.fetch_add(1u);
            if (n < 40u || (n % 200u) == 0u)
            {
                RUNTIME_LOG("[ee:suspend] n=" << n
                                              << " target=" << target
                                              << " cur=" << ee.currentThreadId()
                                              << " ret=" << result
                                              << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                              << std::dec << std::endl);
            }
        }
        setReturnS32(ctx, result);
        ee.transferIfRequested(false);
    }

    void ResumeThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        const int target = static_cast<int>(getRegU32(ctx, 4));
        const int result = ee.resumeThread(target, false);
        if (threadProbeEnabled())
        {
            static std::atomic<uint32_t> s_res{0u};
            const uint32_t n = s_res.fetch_add(1u);
            if (n < 40u || (n % 200u) == 0u)
            {
                RUNTIME_LOG("[ee:resume] n=" << n
                                             << " target=" << target
                                             << " cur=" << ee.currentThreadId()
                                             << " ret=" << result
                                             << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                             << std::dec << std::endl);
            }
        }
        setReturnS32(ctx, result);
        ee.transferIfRequested(false);
    }

    void GetThreadId(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int id = scheduler(rdram, ctx, runtime).currentThreadId();
        if (threadProbeEnabled())
        {
            static std::atomic<uint32_t> s_getLog{0u};
            const uint32_t n = s_getLog.fetch_add(1u, std::memory_order_relaxed);
            if (n < 40u)
            {
                RUNTIME_LOG("[ee:get-tid] ret=" << id
                                                << " ra=0x" << std::hex << getRegU32(ctx, 31)
                                                << " sp=0x" << getRegU32(ctx, 29)
                                                << std::dec << std::endl);
            }
        }
        setReturnS32(ctx, id);
    }

    void ReferThreadStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        int id = static_cast<int>(getRegU32(ctx, 4));
        if (id == 0)
        {
            id = ee.currentThreadId();
        }
        const GuestThread *thread = ee.thread(id);
        if (!thread)
        {
            setReturnS32(ctx, KE_UNKNOWN_THID);
            return;
        }
        auto *status = getEeGuestStruct<ee_thread_status_t>(rdram, getRegU32(ctx, 5));
        if (!status)
        {
            setReturnS32(ctx, KE_ERROR);
            return;
        }
        *status = {};
        status->status = rawThreadStatus(thread->status);
        if ((thread->status == EeThreadStatus::Waiting || thread->status == EeThreadStatus::WaitingSuspended) &&
            flipLatencyHidesWake(id, ee.vsyncTick()))
        {
            status->status = THS_RUN;
        }
        status->func = thread->entry;
        status->stack = thread->stack;
        status->stack_size = static_cast<int>(thread->stackSize);
        status->gp_reg = thread->gp;
        status->initial_priority = thread->initialPriority;
        status->current_priority = thread->currentPriority;
        status->attr = thread->attr;
        status->option = thread->option;
        status->waitType = rawWaitType(thread->wait.reason);
        status->waitId = waitId(*thread);
        status->wakeupCount = thread->wakeupCount;
        setReturnS32(ctx, KE_OK);
    }

    void iReferThreadStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ReferThreadStatus(rdram, ctx, runtime);
    }

    void SleepThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = scheduler(rdram, ctx, runtime);
        sleepTicks()[ee.currentThreadId()] = ee.vsyncTick();
        ee.sleepCurrent();
        setReturnS32(ctx, KE_OK);
    }

    void WakeupThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        wakeupThreadImpl(rdram, ctx, runtime, false);
    }

    void iWakeupThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        wakeupThreadImpl(rdram, ctx, runtime, true);
    }

    void CancelWakeupThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx,
                     scheduler(rdram, ctx, runtime).cancelWakeup(static_cast<int>(getRegU32(ctx, 4))));
    }

    void iCancelWakeupThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 4) == 0u)
        {
            setReturnS32(ctx, KE_ILLEGAL_THID);
            return;
        }
        CancelWakeupThread(rdram, ctx, runtime);
    }

    void ChangeThreadPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        changePriorityImpl(rdram, ctx, runtime, false);
    }

    void iChangeThreadPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        changePriorityImpl(rdram, ctx, runtime, true);
    }

    void RotateThreadReadyQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        rotateReadyQueueImpl(rdram, ctx, runtime, false);
    }

    void iRotateThreadReadyQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        rotateReadyQueueImpl(rdram, ctx, runtime, true);
    }

    void ReleaseWaitThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        releaseWaitImpl(rdram, ctx, runtime, false);
    }

    void iReleaseWaitThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        releaseWaitImpl(rdram, ctx, runtime, true);
    }
}
