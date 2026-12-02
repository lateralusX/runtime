// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "eventpipeadapter.h"
#include "eventpipeinternal.h"

#ifdef TARGET_UNIX
#include "pal.h"
#endif // TARGET_UNIX

#include <minipal/guid.h>
#include <minipal/time.h>

#ifdef FEATURE_PERFTRACING

#include "threadsuspend.h"
#include <eventpipe/ep-rt.h>
#include "AsyncCallstackSampler.h"

namespace
{
    // Matches AsyncProfiler.AsyncCallstack.AsyncStateMachineCompletedState.
    constexpr int32_t StateMachineCompletedState = -2;

    // Bound continuation resolution through cyclic or deeply nested continuation objects.
    constexpr uint32_t MaxVisitedContinuations = 4096;
    constexpr uint32_t MaxResolveDepth = 64;

    struct StateMachineAsyncLayout
    {
        uint32_t size;
        uint32_t nextOffset;
        uint32_t dispatcherOffset;
        uint32_t currentContinuationOffset;
        uint32_t dispatcherIdOffset;
        uint32_t actionTargetOffset;
        uint32_t taskContinuationOffset;
        uint32_t wrapperContinuationOffset;
        uint32_t listItemsOffset;
        uint32_t listSizeOffset;
        MethodTable *actionType;
        MethodTable *dispatcherType;
        MethodTable *wrapperType;
        MethodTable *listType;
        MethodTable *taskBoxType;
        MethodTable *valueTaskBoxType;
    };

    // The binder may load types, so this must run before suspension.
    static StateMachineAsyncLayout GetStateMachineAsyncLayout()
    {
        StateMachineAsyncLayout layout;
        uint32_t stateMachineInfoOffset = CoreLibBinder::GetField(FIELD__ASYNC_STATE_MACHINE_DISPATCHER_INFO__ASYNC_PROFILER_INFO)->GetOffset();
        layout.size = CoreLibBinder::GetClass(CLASS__ASYNC_STATE_MACHINE_DISPATCHER_INFO)->GetNumInstanceFieldBytes();
        layout.nextOffset = CoreLibBinder::GetField(FIELD__ASYNC_STATE_MACHINE_DISPATCHER_INFO__NEXT)->GetOffset();
        layout.dispatcherOffset = CoreLibBinder::GetField(FIELD__ASYNC_STATE_MACHINE_DISPATCHER_INFO__DISPATCHER)->GetOffset();
        layout.currentContinuationOffset = stateMachineInfoOffset + CoreLibBinder::GetField(FIELD__ASYNC_PROFILER_INFO__CURRENT_CONTINUATION)->GetOffset();
        layout.dispatcherIdOffset = stateMachineInfoOffset + CoreLibBinder::GetField(FIELD__ASYNC_PROFILER_INFO__DISPATCHER_ID)->GetOffset();
        layout.actionTargetOffset = CoreLibBinder::GetField(FIELD__DELEGATE__TARGET)->GetOffset();
        layout.taskContinuationOffset = CoreLibBinder::GetField(FIELD__TASK__CONTINUATION_OBJECT)->GetOffset();
        layout.wrapperContinuationOffset = CoreLibBinder::GetField(FIELD__CONTINUATION_WRAPPER__CONTINUATION)->GetOffset();
        layout.actionType = CoreLibBinder::GetClass(CLASS__ACTION);
        layout.dispatcherType = CoreLibBinder::GetClass(CLASS__ASYNC_STATE_MACHINE_DISPATCHER);
        layout.wrapperType = CoreLibBinder::GetClass(CLASS__CONTINUATION_WRAPPER);
        layout.listItemsOffset = CoreLibBinder::GetField(FIELD__LISTGENERIC__ITEMS)->GetOffset();
        layout.listSizeOffset = CoreLibBinder::GetField(FIELD__LISTGENERIC__SIZE)->GetOffset();
        layout.listType = CoreLibBinder::GetClass(CLASS__LISTGENERIC);
        layout.taskBoxType = CoreLibBinder::GetClass(CLASS__ASYNC_STATE_MACHINE_BOX);
        layout.valueTaskBoxType = CoreLibBinder::GetClass(CLASS__POOLING_STATE_MACHINE_BOX);
        return layout;
    }

    // Fields whose offsets depend on the instantiation, or on compiler-generated state machines, resolved by name.
    struct StateMachineAsyncSamplingCache
    {
        enum class Field
        {
            IsLeaf,
            ValueTaskSource,
            ContinuationState,
            StateMachine,
            State,
            Count
        };

        enum class Kind
        {
            Unknown,
            Other,
            TaskBox,
            ValueTaskBox,
            Dispatcher,
            Action,
            Wrapper,
            List
        };

        struct Classification
        {
            Kind kind;
            MethodTable *boxType;
        };

        struct Entry
        {
            MethodTable *type;
            Classification classification;
            FieldDesc *fields[(uint32_t)Field::Count];
            uint32_t resolvedFields;
            MethodDesc *moveNext;
            bool resolvedMoveNext;
        };

        static constexpr uint32_t Capacity = 128;
        Entry *entries;
        const StateMachineAsyncLayout *layout;

        Entry &FindType(MethodTable *type)
        {
            uintptr_t hash = (uintptr_t)type >> 3;
            Entry &entry = entries[(hash ^ (hash >> 7)) % Capacity];

            // Replace collisions so new types can still reuse metadata within the current frame.
            if (entry.type != type)
            {
                entry = {};
                entry.type = type;
            }

            return entry;
        }

        FieldDesc *FindField(MethodTable *type, Field field)
        {
            static const char *const names[] =
            {
                "_isLeaf", "_valueTaskSource", "_continuationState", "StateMachine", "<>1__state"
            };

            static_assert(ARRAY_SIZE(names) == (uint32_t)Field::Count);
            uint32_t index = (uint32_t)field;
            uint32_t mask = 1u << index;

            Entry &entry = FindType(type);
            if ((entry.resolvedFields & mask) != 0)
            {
                return entry.fields[index];
            }

            FieldDesc *result = FindFieldUncached(type, names[index]);

            entry.fields[index] = result;
            entry.resolvedFields |= mask;

            return result;
        }

        static FieldDesc *FindFieldUncached(MethodTable *type, const char *name)
        {
            for (; type != nullptr; type = type->GetParentMethodTable())
            {
                ApproxFieldDescIterator fields(type, ApproxFieldDescIterator::INSTANCE_FIELDS);
                while (FieldDesc *field = fields.Next())
                {
                    LPCUTF8 fieldName;
                    if (!field->IsEnCNew() && SUCCEEDED(field->GetName_NoThrow(&fieldName)) && strcmp(fieldName, name) == 0)
                    {
                        return field;
                    }
                }
            }

            return nullptr;
        }

        Classification Classify(MethodTable *type)
        {
            Entry &entry = FindType(type);
            if (entry.classification.kind != Kind::Unknown)
            {
                return entry.classification;
            }

            Classification classification = { Kind::Other, nullptr };
            if (type == layout->dispatcherType)
            {
                classification.kind = Kind::Dispatcher;
            }
            else if (type == layout->actionType)
            {
                classification.kind = Kind::Action;
            }
            else if (type == layout->wrapperType)
            {
                classification.kind = Kind::Wrapper;
            }
            else if (type->HasSameTypeDefAs(layout->listType) && type->GetInstantiation()[0].AsMethodTable() == g_pObjectClass)
            {
                classification.kind = Kind::List;
            }
            else
            {
                for (MethodTable *parent = type; parent != nullptr; parent = parent->GetParentMethodTable())
                {
                    if (parent->HasSameTypeDefAs(layout->taskBoxType))
                    {
                        classification = { Kind::TaskBox, parent };
                        break;
                    }

                    if (parent->HasSameTypeDefAs(layout->valueTaskBoxType))
                    {
                        classification = { Kind::ValueTaskBox, parent };
                        break;
                    }
                }
            }

            entry.classification = classification;
            return classification;
        }

        MethodDesc *FindMoveNext(MethodTable *type)
        {
            Entry &entry = FindType(type);
            if (entry.resolvedMoveNext)
            {
                return entry.moveNext;
            }

            MethodDesc *result = nullptr;
            for (MethodTable::IntroducedMethodIterator methods(type->GetCanonicalMethodTable()); methods.IsValid(); methods.Next())
            {
                MethodDesc *method = methods.GetMethodDesc();
                LPCUTF8 name = method->GetNameOnNonArrayClass();
                if (name != nullptr && strcmp(name, "MoveNext") == 0)
                {
                    result = method->IsUnboxingStub() ? method->GetMethodTable()->GetExistingUnboxedEntryPointMD(method) : method;
                    break;
                }
            }

            entry.moveNext = result;
            entry.resolvedMoveNext = true;

            return result;
        }
    };

    // Only inspect loaded layouts and code. No managed calls, type loading, or code-version locks under suspension.
    struct StateMachineAsyncStackSampler
    {
        using Field = StateMachineAsyncSamplingCache::Field;
        using Kind = StateMachineAsyncSamplingCache::Kind;

        AsyncCallstackSamplingContext *sample;
        StateMachineAsyncSamplingCache *cache;
        uint32_t visited = 0;

        static Object *ReadReference(Object *object, uint32_t offset)
        {
            return *(Object **)(object->GetData() + offset);
        }

        // Returns the next box or dispatcher; exceeding the visit limits truncates the callstack.
        Object *Resolve(Object *continuation, uint32_t depth = 0)
        {
            if (continuation == nullptr || visited == MaxVisitedContinuations || depth == MaxResolveDepth)
            {
                return nullptr;
            }

            ++visited;
            MethodTable *type = continuation->GetMethodTable();
            switch (cache->Classify(type).kind)
            {
                case Kind::TaskBox:
                case Kind::ValueTaskBox:
                case Kind::Dispatcher:
                    return continuation;

                case Kind::Action:
                {
                    Object *target = ReadReference(continuation, cache->layout->actionTargetOffset);
                    return target != continuation ? Resolve(target, depth + 1) : nullptr;
                }

                case Kind::Wrapper:
                    return Resolve(ReadReference(continuation, cache->layout->wrapperContinuationOffset), depth + 1);

                case Kind::List:
                {
                    PtrArray *items = (PtrArray *)ReadReference(continuation, cache->layout->listItemsOffset);
                    if (items != nullptr)
                    {
                        int32_t size = *(int32_t *)(continuation->GetData() + cache->layout->listSizeOffset);
                        for (int32_t i = 0; i < size && (SIZE_T)i < items->GetNumComponents() && visited < MaxVisitedContinuations; ++i)
                        {
                            Object *resolved = Resolve(OBJECTREFToObject(items->GetAt(i)), depth + 1);
                            if (resolved != nullptr)
                            {
                                return resolved;
                            }
                        }
                    }

                    return nullptr;
                }

                default:
                    return nullptr;
            }
        }

        bool IsLeaf(Object *box)
        {
            if (cache->Classify(box->GetMethodTable()).kind == Kind::Dispatcher)
            {
                return true;
            }

            FieldDesc *leaf = cache->FindField(box->GetMethodTable(), Field::IsLeaf);
            return leaf != nullptr && *(uint8_t *)(box->GetData() + leaf->GetOffset()) != 0;
        }

        Object *Next(Object *box)
        {
            Object *next = nullptr;
            if (cache->Classify(box->GetMethodTable()).kind == Kind::TaskBox)
            {
                next = ReadReference(box, cache->layout->taskContinuationOffset);
            }
            else
            {
                FieldDesc *source = cache->FindField(box->GetMethodTable(), Field::ValueTaskSource);
                TypeHandle sourceType = source != nullptr ? source->LookupApproxFieldTypeHandle() : TypeHandle();
                FieldDesc *state = !sourceType.IsNull() ? cache->FindField(sourceType.AsMethodTable(), Field::ContinuationState) : nullptr;
                if (state != nullptr)
                {
                    next = ReadReference(box, source->GetOffset() + state->GetOffset());
                }
            }

            return next != box ? next : nullptr;
        }

        bool Frame(Object *box, uint64_t *methodId, int32_t *state)
        {
            MethodTable *boxType = cache->Classify(box->GetMethodTable()).boxType;
            if (boxType == nullptr)
            {
                return false;
            }

            FieldDesc *machineField = cache->FindField(boxType, Field::StateMachine);
            if (machineField == nullptr)
            {
                return false;
            }

            MethodTable *machineType;
            uint8_t *data = box->GetData() + machineField->GetOffset();
            if (machineField->IsByValue())
            {
                Instantiation arguments = boxType->GetInstantiation();
                machineType = arguments[arguments.GetNumArgs() - 1].AsMethodTable();
            }
            else
            {
                Object *machine = *(Object **)data;
                if (machine == nullptr)
                {
                    return false;
                }
                machineType = machine->GetMethodTable();
                data = machine->GetData();
            }

            FieldDesc *stateField = cache->FindField(machineType, Field::State);
            uint32_t stateOffset = stateField != nullptr ? stateField->GetOffset() : 0;
            if (machineType->GetNumInstanceFieldBytes() < stateOffset + sizeof(*state))
            {
                return false;
            }

            memcpy(state, data + stateOffset, sizeof(*state));

            *methodId = 0;
            MethodDesc *method = cache->FindMoveNext(machineType);
            if (method != nullptr)
            {
                PCODE code = method->GetNativeCode();
                if (code != (PCODE)NULL)
                {
                    *methodId = GetDiagnosticCodeStartFromEntryPoint(method, code);
                }
            }

            return true;
        }

        bool Sample(uint64_t threadId, void *head, uintptr_t &stackLow, uintptr_t stackHigh)
        {
            const StateMachineAsyncLayout *layout = cache->layout;
            AsyncSampledDispatcher entry;
            if (!sample->StartDispatcher(&entry, threadId, head, stackLow, stackHigh, layout->size,
                    AsyncSampledDispatcherKind::StateMachine, layout->dispatcherOffset))
            {
                return false;
            }

            // The dispatcher publishes TLS before assigning its ID.
            memcpy(&entry.dispatcherId, (uint8_t *)head + layout->dispatcherIdOffset, sizeof(entry.dispatcherId));
            if (entry.dispatcherId == 0)
            {
                return false;
            }

            // Deeper callstacks are truncated, matching the instrumented callstack events.
            Object *continuation = *(Object **)((uint8_t *)head + layout->currentContinuationOffset);
            while (entry.frameCount < AsyncCallstackSamplingContext::MaxFrames)
            {
                Object *box = Resolve(continuation);
                if (box == nullptr || IsLeaf(box))
                {
                    break;
                }

                uint64_t methodId;
                int32_t state;
                if (!Frame(box, &methodId, &state))
                {
                    return false;
                }

                continuation = Next(box);
                if (state != StateMachineCompletedState)
                {
                    sample->AddFrame(&entry, methodId, state);
                }
            }

            sample->FinishDispatcher(&entry);
            return true;
        }
    };

#ifdef FEATURE_MULTITHREADING
    struct AsyncCallstackSamplingRuntimeContext
    {
        AsyncCallstackSamplingContext *sample;
        FieldDesc *field;
        FieldDesc *stateMachineField;
        StateMachineAsyncSamplingCache *stateMachineCache;
    };

    static void SampleAsyncCallstacks(void *data)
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

        AsyncCallstackSamplingRuntimeContext *context = (AsyncCallstackSamplingRuntimeContext *)data;
        AsyncCallstackSamplingContext *sample = context->sample;
        sample->timestamp = minipal_hires_ticks();
        Thread *thread = nullptr;

        while ((thread = ThreadStore::GetThreadList(thread)) != nullptr)
        {
            TADDR stateMachineSlot = thread->GetStaticFieldAddrNoCreate(context->stateMachineField);
            void *stateMachineHead = stateMachineSlot != 0 ? *(void **)stateMachineSlot : nullptr;
            TADDR slot = thread->GetStaticFieldAddrNoCreate(context->field);
            void *head = slot != 0 ? *(void **)slot : nullptr;
            uintptr_t stackLow = (uintptr_t)thread->GetCachedStackLimit();
            uintptr_t stackHigh = (uintptr_t)thread->GetCachedStackBase();
            uint32_t dispatcherCount = sample->dispatcherCount;
            uint32_t frameCount = sample->frameCount;
            while (head != nullptr || stateMachineHead != nullptr)
            {
                // Match SyncPoint.ResumeAsyncCallstacks: merge innermost-first, reverse when publishing.
                // Next pointers are only read from validated dispatchers.
                if (stateMachineHead == nullptr || (head != nullptr && (uintptr_t)head < (uintptr_t)stateMachineHead))
                {
                    if (!sample->SampleRuntimeAsyncDispatcher(thread->GetOSThreadId64(), head, stackLow, stackHigh))
                    {
                        sample->RollbackThread(dispatcherCount, frameCount);
                        break;
                    }
                    head = *(void **)((uint8_t *)head + sample->layout.dispatcherNextOffset);
                }
                else
                {
                    StateMachineAsyncStackSampler sampler = { sample, context->stateMachineCache };
                    if (!sampler.Sample(thread->GetOSThreadId64(), stateMachineHead, stackLow, stackHigh))
                    {
                        sample->RollbackThread(dispatcherCount, frameCount);
                        break;
                    }
                    stateMachineHead = *(void **)((uint8_t *)stateMachineHead + context->stateMachineCache->layout->nextOffset);
                }
            }
        }
    }
#endif // FEATURE_MULTITHREADING
}

extern "C" INT32 QCALLTYPE EventPipeInternal_SampleAsyncCallstacks(
    AsyncCallstackSamplingContext *sample,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;
    INT32 success = 0;

    BEGIN_QCALL;
#ifdef FEATURE_MULTITHREADING
    // Metadata pointers are valid only for this suspension, including cached lookup misses.
    StateMachineAsyncLayout stateMachineLayout = GetStateMachineAsyncLayout();
    NewArrayHolder<StateMachineAsyncSamplingCache::Entry> entries(new StateMachineAsyncSamplingCache::Entry[StateMachineAsyncSamplingCache::Capacity]());
    StateMachineAsyncSamplingCache stateMachineCache = { entries.GetValue(), &stateMachineLayout };
    AsyncCallstackSamplingRuntimeContext context = {
        sample,
        CoreLibBinder::GetField(FIELD__ASYNC_DISPATCHER_INFO__CURRENT),
        CoreLibBinder::GetField(FIELD__ASYNC_STATE_MACHINE_DISPATCHER_INFO__CURRENT),
        &stateMachineCache };

    ep_rt_coreclr_sample_profiler_sample_threads(SampleAsyncCallstacks, &context);
    success = 1;
#endif // FEATURE_MULTITHREADING
    END_QCALL;

    return success;
}

extern "C" UINT64 QCALLTYPE EventPipeInternal_Enable(
    _In_z_ LPCWSTR outputFile,
    EventPipeSerializationFormat format,
    UINT32 circularBufferSizeInMB,
    /* COR_PRF_EVENTPIPE_PROVIDER_CONFIG */ LPCVOID pProviders,
    UINT32 numProviders,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    UINT64 sessionID = 0;

    // Invalid input!
    if (circularBufferSizeInMB == 0 ||
        format >= EP_SERIALIZATION_FORMAT_COUNT ||
        numProviders == 0 ||
        pProviders == nullptr)
    {
        *qcallError = 0;
        return 0;
    }

    BEGIN_QCALL;
    {
        EventPipeProviderConfigurationAdapter configAdapter(reinterpret_cast<const COR_PRF_EVENTPIPE_PROVIDER_CONFIG *>(pProviders), numProviders);
        sessionID = EventPipeAdapter::Enable(
            outputFile,
            circularBufferSizeInMB,
            configAdapter,
            outputFile != NULL ? EP_SESSION_TYPE_FILE : EP_SESSION_TYPE_LISTENER,
            format,
            true,
            nullptr,
            nullptr,
            nullptr);
        if (sessionID != 0)
        {
            EventPipeAdapter::StartStreaming(sessionID);
        }
    }
    END_QCALL;

    return sessionID;
}

extern "C" void QCALLTYPE EventPipeInternal_Disable(UINT64 sessionID, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    BEGIN_QCALL;
    EventPipeAdapter::Disable(sessionID);
    END_QCALL;
}

extern "C" BOOL QCALLTYPE EventPipeInternal_GetSessionInfo(UINT64 sessionID, EventPipeSessionInfo *pSessionInfo, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    bool retVal = false;

    BEGIN_QCALL;

    if (pSessionInfo != NULL)
    {
        EventPipeSession *pSession = EventPipeAdapter::GetSession(sessionID);
        if (pSession != NULL)
        {
            pSessionInfo->StartTimeAsUTCFileTime = EventPipeAdapter::GetSessionStartTime(pSession);
            pSessionInfo->StartTimeStamp.QuadPart = EventPipeAdapter::GetSessionStartTimestamp(pSession);
            pSessionInfo->TimeStampFrequency.QuadPart = minipal_hires_tick_frequency();
            retVal = true;
        }
    }

    END_QCALL;
    return retVal;
}

extern "C" INT_PTR QCALLTYPE EventPipeInternal_CreateProvider(
    _In_z_ LPCWSTR providerName,
    EventPipeCallback pCallbackFunc,
    void* pCallbackContext,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    EventPipeProvider *pProvider = NULL;

    BEGIN_QCALL;

    pProvider = EventPipeAdapter::CreateProvider(providerName, pCallbackFunc, pCallbackContext);

    END_QCALL;

    return reinterpret_cast<INT_PTR>(pProvider);
}

extern "C" INT_PTR QCALLTYPE EventPipeInternal_DefineEvent(
    INT_PTR provHandle,
    UINT32 eventID,
    int64_t keywords,
    UINT32 eventVersion,
    UINT32 level,
    void *pMetadata,
    UINT32 metadataLength,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    EventPipeEvent *pEvent = NULL;

    BEGIN_QCALL;

    _ASSERTE(provHandle != (INT_PTR)NULL);
    EventPipeProvider *pProvider = reinterpret_cast<EventPipeProvider *>(provHandle);
    pEvent = EventPipeAdapter::AddEvent(pProvider, eventID, keywords, eventVersion, (EventPipeEventLevel)level, /* needStack = */ true, (BYTE *)pMetadata, metadataLength);
    _ASSERTE(pEvent != NULL);

    END_QCALL;

    return reinterpret_cast<INT_PTR>(pEvent);
}

extern "C" INT_PTR QCALLTYPE EventPipeInternal_GetProvider(_In_z_ LPCWSTR providerName, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    EventPipeProvider *pProvider = NULL;

    BEGIN_QCALL;

    pProvider = EventPipeAdapter::GetProvider(providerName);

    END_QCALL;

    return reinterpret_cast<INT_PTR>(pProvider);
}

extern "C" void QCALLTYPE EventPipeInternal_DeleteProvider(INT_PTR provHandle, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;
    BEGIN_QCALL;

    if (provHandle != 0)
    {
        EventPipeProvider *pProvider = reinterpret_cast<EventPipeProvider *>(provHandle);
        EventPipeAdapter::DeleteProvider(pProvider);
    }

    END_QCALL;
}

extern "C" int QCALLTYPE EventPipeInternal_EventActivityIdControl(uint32_t controlCode, GUID *pActivityId, QCallExceptionStatus* qcallError)
{

    QCALL_CONTRACT;

    int retVal = 0;

    BEGIN_QCALL;

    Thread *pThread = GetThreadNULLOk();
    if (pThread == NULL || pActivityId == NULL)
    {
        retVal = 1;
    }
    else
    {
        ActivityControlCode activityControlCode = (ActivityControlCode)controlCode;
        GUID currentActivityId;
        switch (activityControlCode)
        {
        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_GET_ID:

            *pActivityId = *pThread->GetActivityId();
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_SET_ID:

            pThread->SetActivityId(pActivityId);
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_CREATE_ID:

            minipal_guid_v4_create(pActivityId);
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_GET_SET_ID:

            currentActivityId = *pThread->GetActivityId();
            pThread->SetActivityId(pActivityId);
            *pActivityId = currentActivityId;
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_CREATE_SET_ID:

            *pActivityId = *pThread->GetActivityId();
            minipal_guid_v4_create(&currentActivityId);
            pThread->SetActivityId(&currentActivityId);
            break;

        default:
            retVal = 1;
        }
    }

    END_QCALL;
    return retVal;
}

extern "C" void QCALLTYPE EventPipeInternal_WriteEventData(
    INT_PTR eventHandle,
    EventData *pEventData,
    UINT32 eventDataCount,
    LPCGUID pActivityId,
    LPCGUID pRelatedActivityId,
    QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;
    BEGIN_QCALL;

    _ASSERTE(eventHandle != (INT_PTR)NULL);
    EventPipeEvent *pEvent = reinterpret_cast<EventPipeEvent *>(eventHandle);
    EventPipeAdapter::WriteEvent(pEvent, pEventData, eventDataCount, pActivityId, pRelatedActivityId);

    END_QCALL;
}

extern "C" BOOL QCALLTYPE EventPipeInternal_GetNextEvent(UINT64 sessionID, EventPipeEventInstanceData *pInstance, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    EventPipeEventInstance *pNextInstance = NULL;
    BEGIN_QCALL;

    _ASSERTE(pInstance != NULL);

    pNextInstance = EventPipeAdapter::GetNextEvent(sessionID);
    if (pNextInstance)
    {
        pInstance->ProviderID = EventPipeAdapter::GetEventProvider(pNextInstance);
        pInstance->EventID = EventPipeAdapter::GetEventID(pNextInstance);
        pInstance->ThreadID = static_cast<uint32_t>(EventPipeAdapter::GetEventThreadID(pNextInstance));
        pInstance->TimeStamp.QuadPart = EventPipeAdapter::GetEventTimestamp(pNextInstance);
        pInstance->ActivityId = *EventPipeAdapter::GetEventActivityID(pNextInstance);
        pInstance->RelatedActivityId = *EventPipeAdapter::GetEventRelativeActivityID(pNextInstance);
        pInstance->Payload = EventPipeAdapter::GetEventData(pNextInstance);
        pInstance->PayloadLength = EventPipeAdapter::GetEventDataLen(pNextInstance);
    }

    END_QCALL;
    return pNextInstance != NULL;
}

extern "C" BOOL QCALLTYPE EventPipeInternal_SignalSession(UINT64 sessionID, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    bool result = false;

    BEGIN_QCALL;

    result = EventPipeAdapter::SignalSession(sessionID);

    END_QCALL;
    return result;
}

extern "C" BOOL QCALLTYPE EventPipeInternal_WaitForSessionSignal(UINT64 sessionID, INT32 timeoutMs, QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    bool result = false;

    BEGIN_QCALL;

    result = EventPipeAdapter::WaitForSessionSignal(sessionID, timeoutMs);

    END_QCALL;
    return result;
}

#if defined(TARGET_WASI) && defined(PERFTRACING_DISABLE_THREADS)
// Runs the queued EventPipe jobs and returns whether any are still queued, so the caller knows to run again.
extern "C" CLR_BOOL QCALLTYPE EventPipeInternal_WasiRunJobs(QCallExceptionStatus* qcallError)
{
    QCALL_CONTRACT;

    bool pending = false;

    BEGIN_QCALL;

    pending = EventPipeAdapter::RunWasiJobs();

    END_QCALL;
    return pending ? TRUE : FALSE;
}
#endif // TARGET_WASI && PERFTRACING_DISABLE_THREADS

#endif // FEATURE_PERFTRACING
