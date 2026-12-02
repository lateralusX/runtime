// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Samples RuntimeAsync (V2) dispatcher chains of suspended threads into reference-free buffers.
// Shared by CoreCLR and NativeAOT. Mirrors AsyncProfiler.AsyncCallstackSamplingContext.

#ifndef ASYNC_CALLSTACK_SAMPLER_H
#define ASYNC_CALLSTACK_SAMPLER_H

#include <stdint.h>

enum class AsyncSampledDispatcherKind : uint32_t
{
    StateMachine = 1,
    RuntimeAsync = 2,
};

struct AsyncSampledDispatcher
{
    uint64_t threadId;
    uint64_t dispatcherId;
    AsyncSampledDispatcherKind kind;
    uint32_t continuationIndex;
    uint32_t frameOffset;
    uint32_t frameCount;
};

struct AsyncSampledFrame
{
    uint64_t methodId;
    int64_t state;
};

// Offsets are relative to the start of the AsyncDispatcherInfo struct or to the object's MethodTable pointer.
struct RuntimeAsyncLayout
{
    uint32_t dispatcherSize;
    uint32_t dispatcherNextOffset;
    uint32_t dispatcherNextContinuationOffset;
    uint32_t dispatcherCurrentTaskOffset;
    uint32_t dispatcherContextOffset;
    uint32_t dispatcherCurrentContinuationOffset;
    uint32_t dispatcherContinuationIndexOffset;
    uint32_t continuationIndexMask;
    uint32_t continuationNextOffset;
    uint32_t continuationResumeInfoOffset;
    uint32_t resumeInfoDiagnosticIPOffset;
    uint32_t taskIdOffset;
};

// Dispatchers are innermost first. A thread whose dispatchers can't be fully read is omitted.
// Counts include entries beyond capacity, which are not written, so they report the capacity needed.
struct AsyncCallstackSamplingContext
{
    // Address of AsyncDispatcherInfo.t_current on the requesting thread; only used by NativeAOT.
    void *tlsSlot;
    RuntimeAsyncLayout layout;
    AsyncSampledDispatcher *dispatchers;
    AsyncSampledFrame *frames;
    uint32_t dispatcherCapacity;
    uint32_t frameCapacity;
    uint64_t timestamp;
    uint32_t dispatcherCount;
    uint32_t frameCount;

    // Matches the byte-sized frame count of AsyncEvents callstacks.
    static constexpr uint32_t MaxFrames = 255;
    // Outer dispatchers live in outer frames, so each accepted dispatcher raises stackLow past itself.
    // This rejects cycles and backward links in corrupted chains without a fixed depth limit.
    bool StartDispatcher(AsyncSampledDispatcher *entry, uint64_t threadId, void *head,
        uintptr_t &stackLow, uintptr_t stackHigh, uint32_t dispatcherSize, AsyncSampledDispatcherKind kind, uint32_t taskOffset);

    void AddFrame(AsyncSampledDispatcher *entry, uint64_t methodId, int64_t state)
    {
        if (frameCount < frameCapacity)
        {
            frames[frameCount] = { methodId, state };
        }

        ++frameCount;
        ++entry->frameCount;
    }

    void FinishDispatcher(const AsyncSampledDispatcher *entry)
    {
        if (dispatcherCount < dispatcherCapacity)
        {
            dispatchers[dispatcherCount] = *entry;
        }

        ++dispatcherCount;
    }

    // Drops a partially sampled thread, keeping the sample consistent for the remaining threads.
    void RollbackThread(uint32_t threadDispatcherCount, uint32_t threadFrameCount)
    {
        dispatcherCount = threadDispatcherCount;
        frameCount = threadFrameCount;
    }

    bool SampleRuntimeAsyncDispatcher(uint64_t threadId, void *head, uintptr_t &stackLow, uintptr_t stackHigh);
    void SampleRuntimeAsyncThread(uint64_t threadId, void *head, uintptr_t stackLow, uintptr_t stackHigh);
};

#endif // ASYNC_CALLSTACK_SAMPLER_H
