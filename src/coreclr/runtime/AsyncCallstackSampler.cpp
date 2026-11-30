// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"

#ifdef FEATURE_PERFTRACING

#include "AsyncCallstackSampler.h"
#include <string.h>

bool AsyncCallstackSamplingContext::StartDispatcher(AsyncSampledDispatcher *entry, uint64_t threadId, void *head,
    uintptr_t &stackLow, uintptr_t stackHigh, uint32_t dispatcherSize, AsyncSampledDispatcherKind kind, uint32_t taskOffset)
{
    uintptr_t address = (uintptr_t)head;
    if (address < stackLow || address >= stackHigh ||
        stackHigh - address < dispatcherSize || address % sizeof(void *) != 0)
    {
        return false;
    }

    // Both dispatchers publish TLS just before initializing their GC-tracked Task.
    if (*(void **)((uint8_t *)head + taskOffset) == nullptr)
    {
        return false;
    }

    stackLow = address + dispatcherSize;

    memset(entry, 0, sizeof(*entry));
    entry->threadId = threadId;
    entry->kind = kind;
    entry->frameOffset = frameCount;
    return true;
}

bool AsyncCallstackSamplingContext::SampleRuntimeAsyncDispatcher(uint64_t threadId, void *head, uintptr_t &stackLow, uintptr_t stackHigh)
{
    AsyncSampledDispatcher entry;
    if (!StartDispatcher(&entry, threadId, head, stackLow, stackHigh, layout.dispatcherSize,
        AsyncSampledDispatcherKind::RuntimeAsync, layout.dispatcherCurrentTaskOffset))
    {
        return false;
    }

    uint8_t *dispatcher = (uint8_t *)head;
    uint8_t *task = *(uint8_t **)(dispatcher + layout.dispatcherCurrentTaskOffset);
    entry.dispatcherId = (uint64_t)(int64_t)*(int32_t *)(task + layout.taskIdOffset);

    uint8_t *continuation = *(uint8_t **)(dispatcher + layout.dispatcherNextContinuationOffset);
    // GC fields are zero-initialized even on the uninstrumented path; other profiler fields are not.
    if (*(void **)(dispatcher + layout.dispatcherContextOffset) != nullptr)
    {
        entry.continuationIndex = *(uint32_t *)(dispatcher + layout.dispatcherContinuationIndexOffset) & layout.continuationIndexMask;
        uint8_t *current = *(uint8_t **)(dispatcher + layout.dispatcherCurrentContinuationOffset);
        if (current != nullptr)
        {
            continuation = current;
        }
    }

    // Deeper callstacks are truncated, matching the instrumented callstack events.
    while (continuation != nullptr && entry.frameCount < MaxFrames)
    {
        uint8_t *resumeInfo = *(uint8_t **)(continuation + layout.continuationResumeInfoOffset);
        uintptr_t ip = resumeInfo != nullptr ? *(uintptr_t *)(resumeInfo + layout.resumeInfoDiagnosticIPOffset) : 0;
        AddFrame(&entry, ip, 0);
        continuation = *(uint8_t **)(continuation + layout.continuationNextOffset);
    }

    FinishDispatcher(&entry);
    return true;
}

void AsyncCallstackSamplingContext::SampleRuntimeAsyncThread(uint64_t threadId, void *head, uintptr_t stackLow, uintptr_t stackHigh)
{
    uint32_t threadDispatcherCount = dispatcherCount;
    uint32_t threadFrameCount = frameCount;

    while (head != nullptr)
    {
        if (!SampleRuntimeAsyncDispatcher(threadId, head, stackLow, stackHigh))
        {
            RollbackThread(threadDispatcherCount, threadFrameCount);
            return;
        }

        head = *(void **)((uint8_t *)head + layout.dispatcherNextOffset);
    }
}

#endif // FEATURE_PERFTRACING
