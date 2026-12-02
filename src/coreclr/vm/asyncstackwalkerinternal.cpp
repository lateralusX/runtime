// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"

#include "asyncstackwalkerinternal.h"
#include "threadsuspend.h"
#include "AsyncStackWalker.h"
#include <minipal/time.h>

// Published after the layout during startup; FieldDesc lookup may load types, so it can't run under suspension.
static FieldDesc *s_asyncDispatcherCurrentField;

bool CaptureAsyncCallstack(Thread *thread, AsyncStackWalkerCaptureContext *context)
{
    CONTRACTL
    {
        NOTHROW;
        GC_NOTRIGGER;
    }
    CONTRACTL_END;

    _ASSERTE(ThreadSuspend::SysIsSuspended());

    FieldDesc *field = VolatileLoad(&s_asyncDispatcherCurrentField);
    if (field == nullptr)
    {
        return false;
    }

    // Unstarted threads, and threads still attaching in preemptive mode, may not have initialized
    // their thread static data or the spin lock guarding it.
    if (!thread->HasThreadState(Thread::TS_FullyInitialized) || thread->HasThreadState(Thread::TS_Dead))
    {
        return true;
    }

#ifdef FEATURE_MULTITHREADING
    TADDR slot = thread->GetStaticFieldAddrNoCreate(field);
    context->CaptureRuntimeAsyncCallstacks(thread->GetOSThreadId64(), slot != 0 ? *(void **)slot : nullptr,
        (uintptr_t)thread->GetCachedStackLimit(), (uintptr_t)thread->GetCachedStackBase());
    return true;
#else
    return false;
#endif // FEATURE_MULTITHREADING
}

static void CaptureAsyncCallstacks(AsyncStackWalkerCaptureContext *context)
{
    _ASSERTE(ThreadSuspend::SysIsSuspended());
    _ASSERTE(ThreadSuspend::GetSuspensionThread() == GetThread());
    _ASSERTE(ThreadStore::HoldingThreadStore());
    GCX_COOP();
    GCX_FORBID();
    CONTRACTL
    {
        GC_NOTRIGGER;
        MODE_COOPERATIVE;
    }
    CONTRACTL_END;

    context->timestamp = minipal_hires_ticks();
    Thread *thread = nullptr;

    while ((thread = ThreadStore::GetThreadList(thread)) != nullptr)
    {
        CaptureAsyncCallstack(thread, context);
    }
}

extern "C" void QCALLTYPE AsyncStackWalker_Initialize(
    const RuntimeAsyncLayout *layout,
    void * /* tlsSlot */,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    BEGIN_QCALL;
#ifdef FEATURE_MULTITHREADING
    // Without multithreading there are no other threads to capture, so leave the walker uninitialized.
    if (VolatileLoad(&s_asyncDispatcherCurrentField) == nullptr)
    {
        PublishRuntimeAsyncLayout(*layout);
        VolatileStore(&s_asyncDispatcherCurrentField, CoreLibBinder::GetField(FIELD__ASYNC_DISPATCHER_INFO__CURRENT));
    }
#endif // FEATURE_MULTITHREADING
    END_QCALL;
}

extern "C" INT32 QCALLTYPE AsyncStackWalker_CaptureAsyncCallstacks(
    AsyncStackWalkerCaptureContext *context,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;
    INT32 success = 0;

    BEGIN_QCALL;
    if (VolatileLoad(&s_asyncDispatcherCurrentField) != nullptr)
    {
        ThreadSuspend::SuspendEE(ThreadSuspend::SUSPEND_OTHER);
        CaptureAsyncCallstacks(context);
        ThreadSuspend::RestartEE(true /* SuspendSucceeded */);
        success = 1;
    }
    END_QCALL;

    return success;
}
