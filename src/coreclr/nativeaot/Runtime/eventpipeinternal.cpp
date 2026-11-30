// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"

#ifdef FEATURE_PERFTRACING

#include "gcenv.h"
#include "Pal.h"
#include "thread.h"
#include "threadstore.h"
#include "thread.inl"
#include "threadstore.inl"

#include "minipal/time.h"

#include <eventpipe/ep.h>
#include <eventpipe/ep-provider.h>
#include <eventpipe/ep-config.h>
#include <eventpipe/ep-event.h>
#include <eventpipe/ep-event-instance.h>
#include <eventpipe/ep-session.h>
#include <eventpipe/ep-session-provider.h>
#include <eventpipe/ep-metadata-generator.h>
#include <eventpipe/ep-event-payload.h>
#include <eventpipe/ep-buffer-manager.h>
#include <eventpipe/ep-rt.h>
#include "AsyncCallstackSampler.h"

class AsyncDispatcherTlsLocation
{
    TypeManager *m_typeManager;
    uint32_t m_moduleIndex;
    uint32_t m_typeIndex;
    uintptr_t m_offset;

    static bool Contains(Object *storage, void *slot, uintptr_t *offset)
    {
        if (storage == nullptr || (uintptr_t)slot < (uintptr_t)storage)
        {
            return false;
        }

        uintptr_t relative = (uintptr_t)slot - (uintptr_t)storage;
        if (relative > storage->GetSize() - sizeof(ObjHeader) - sizeof(void *))
        {
            return false;
        }

        *offset = relative;
        return true;
    }

public:

    bool Initialize(Thread *thread, void *slot)
    {
        m_typeManager = nullptr;
        for (InlinedThreadStaticRoot *root = thread->GetInlinedThreadStaticList(); root != nullptr; root = root->m_next)
        {
            if (Contains(root->m_threadStaticsBase, slot, &m_offset))
            {
                m_typeManager = root->m_typeManager;
                return true;
            }
        }

        Array *modules = (Array *)*thread->GetThreadStaticStorage();
        if (modules != nullptr)
        {
            for (m_moduleIndex = 0; m_moduleIndex < modules->GetArrayLength(); ++m_moduleIndex)
            {
                Array *types = ((Array **)modules->GetArrayData())[m_moduleIndex];
                if (types == nullptr)
                {
                    continue;
                }

                for (m_typeIndex = 0; m_typeIndex < types->GetArrayLength(); ++m_typeIndex)
                {
                    if (Contains(((Object **)types->GetArrayData())[m_typeIndex], slot, &m_offset))
                    {
                        return true;
                    }
                }
            }
        }

        return false;
    }

    void **Resolve(Thread *thread)
    {
        Object *storage = nullptr;
        if (m_typeManager != nullptr)
        {
            for (InlinedThreadStaticRoot *root = thread->GetInlinedThreadStaticList(); root != nullptr; root = root->m_next)
            {
                if (root->m_typeManager == m_typeManager)
                {
                    storage = root->m_threadStaticsBase;
                    break;
                }
            }
        }
        else
        {
            Array *modules = (Array *)*thread->GetThreadStaticStorage();
            if (modules != nullptr && m_moduleIndex < modules->GetArrayLength())
            {
                Array *types = ((Array **)modules->GetArrayData())[m_moduleIndex];
                if (types != nullptr && m_typeIndex < types->GetArrayLength())
                {
                    storage = ((Object **)types->GetArrayData())[m_typeIndex];
                }
            }
        }

        return storage != nullptr ? (void **)((uint8_t *)storage + m_offset) : nullptr;
    }
};

static void SampleAsyncCallstacks(void *data)
{
    AsyncCallstackSamplingContext *sample = (AsyncCallstackSamplingContext *)data;
    Thread *requestingThread = ThreadStore::GetCurrentThread();
    AsyncDispatcherTlsLocation location;

    sample->timestamp = minipal_hires_ticks();

    // Threads are suspended; reads of other threads' objects must not trigger a GC.
    ASSERT(!requestingThread->IsDoNotTriggerGcSet());
    requestingThread->SetDoNotTriggerGc();

    if (location.Initialize(requestingThread, sample->tlsSlot))
    {
        FOREACH_THREAD(thread)
        {
            void **slot = location.Resolve(thread);
            PTR_VOID stackLow, stackHigh;
            thread->GetStackBounds(&stackLow, &stackHigh);
            sample->SampleRuntimeAsyncThread(thread->GetOSThreadId(), slot != nullptr ? *slot : nullptr, (uintptr_t)stackLow, (uintptr_t)stackHigh);
        }
        END_FOREACH_THREAD
    }

    requestingThread->ClearDoNotTriggerGc();
}

EXTERN_C int32_t QCALLTYPE EventPipeInternal_SampleAsyncCallstacks(
    AsyncCallstackSamplingContext *context)
{
    ep_rt_aot_sample_profiler_sample_threads(SampleAsyncCallstacks, context);
    return 1;
}

struct EventPipeEventInstanceData
{
    void *ProviderID;
    unsigned int EventID;
    unsigned int ThreadID;
    int64_t TimeStamp;
    GUID ActivityId;
    GUID RelatedActivityId;
    const uint8_t *Payload;
    unsigned int PayloadLength;
};

struct EventPipeSessionInfo
{
    int64_t StartTimeAsUTCFileTime;
    int64_t StartTimeStamp;
    uint64_t TimeStampFrequency;
};

struct EventPipeProviderConfigurationNative
{
    WCHAR *pProviderName;
    uint64_t keywords;
    uint32_t loggingLevel;
    WCHAR *pFilterData;
};

EXTERN_C uint64_t QCALLTYPE EventPipeInternal_Enable(
    const WCHAR* outputFile,
    EventPipeSerializationFormat format,
    uint32_t circularBufferSizeInMB,
    /* COR_PRF_EVENTPIPE_PROVIDER_CONFIG */ const void * pProviders,
    uint32_t numProviders)
{
    uint64_t sessionID = 0;
    // Invalid input!
    if (circularBufferSizeInMB == 0 ||
        format >= EP_SERIALIZATION_FORMAT_COUNT ||
        numProviders == 0 ||
        pProviders == nullptr)
    {
        return 0;
    }

    const EventPipeProviderConfigurationNative *nativeProviders = reinterpret_cast<const EventPipeProviderConfigurationNative *>(pProviders);

    EventPipeProviderConfiguration * configProviders = reinterpret_cast<EventPipeProviderConfiguration *>(malloc ((numProviders) * sizeof (EventPipeProviderConfiguration)));

    if (configProviders) {
        for (uint32_t i = 0; i < numProviders; ++i) {
            ep_char8_t *providerName = ep_rt_utf16_to_utf8_string (reinterpret_cast<const ep_char16_t *>(nativeProviders[i].pProviderName));
            ep_char8_t *filterData = ep_rt_utf16_to_utf8_string (reinterpret_cast<const ep_char16_t *>(nativeProviders[i].pFilterData));
            ep_provider_config_init (
                &configProviders[i],
                providerName,
                nativeProviders[i].keywords,
                static_cast<EventPipeEventLevel>(nativeProviders[i].loggingLevel),
                filterData);
            ep_rt_utf8_string_free (providerName);
            ep_rt_utf8_string_free (filterData);
        }
    }

    ep_char8_t *outputPathUTF8 = NULL;
    if (outputFile)
        outputPathUTF8 = ep_rt_utf16_to_utf8_string (reinterpret_cast<const ep_char16_t *>(outputFile));
    EventPipeSessionID result = ep_init_session (
        outputPathUTF8,
        circularBufferSizeInMB,
        configProviders,
        numProviders,
        outputFile != NULL ? EP_SESSION_TYPE_FILE : EP_SESSION_TYPE_LISTENER,
        format,
        false,
        nullptr,
        nullptr,
        nullptr);
    ep_rt_utf8_string_free (outputPathUTF8);

    ep_start_session(result);

    if (configProviders) {
        for (uint32_t i = 0; i < numProviders; ++i)
            ep_provider_config_fini (&configProviders[i]);
        free(configProviders);
    }

    return result;
}

EXTERN_C void QCALLTYPE EventPipeInternal_Disable(uint64_t sessionID)
{
    ep_disable(sessionID);
}

EXTERN_C intptr_t QCALLTYPE EventPipeInternal_CreateProvider(
    const WCHAR* providerName,
    EventPipeCallback pCallbackFunc,
    void* pCallbackContext)
{
    ep_char8_t *providerNameUTF8 = ep_rt_utf16_to_utf8_string(reinterpret_cast<const ep_char16_t *>(providerName));
    EventPipeProvider * pProvider = ep_create_provider (providerNameUTF8, pCallbackFunc, pCallbackContext);
    ep_rt_utf8_string_free (providerNameUTF8);
    return reinterpret_cast<intptr_t>(pProvider);
}

EXTERN_C intptr_t QCALLTYPE EventPipeInternal_DefineEvent(
    intptr_t provHandle,
    uint32_t eventID,
    int64_t keywords,
    uint32_t eventVersion,
    uint32_t level,
    void *pMetadata,
    uint32_t metadataLength)
{
    EventPipeEvent *pEvent = NULL;

    _ASSERTE(provHandle != 0);
    EventPipeProvider *pProvider = reinterpret_cast<EventPipeProvider *>(provHandle);
    pEvent = ep_provider_add_event(pProvider, eventID, keywords, eventVersion, (EventPipeEventLevel)level, /* needStack = */ true, (uint8_t *)pMetadata, metadataLength);
    _ASSERTE(pEvent != NULL);

    return reinterpret_cast<intptr_t>(pEvent);
}

EXTERN_C intptr_t QCALLTYPE EventPipeInternal_GetProvider(const WCHAR* providerName)
{
    EventPipeProvider * provider = NULL;
    if (providerName)
    {
        ep_char8_t *providerNameUTF8 = ep_rt_utf16_to_utf8_string(reinterpret_cast<const ep_char16_t *>(providerName));
        provider = ep_get_provider (providerNameUTF8);
        ep_rt_utf8_string_free(providerNameUTF8);
    }

    return reinterpret_cast<intptr_t>(provider);
}

EXTERN_C void QCALLTYPE EventPipeInternal_DeleteProvider(intptr_t provHandle)
{
    if (provHandle != 0)
    {
        EventPipeProvider *pProvider = reinterpret_cast<EventPipeProvider *>(provHandle);
        ep_delete_provider(pProvider);
    }
}

// All the runtime redefine this enum, should move to common code.
// https://github.com/dotnet/runtime/issues/87069
enum class ActivityControlCode
{
    EVENT_ACTIVITY_CONTROL_GET_ID = 1,
    EVENT_ACTIVITY_CONTROL_SET_ID = 2,
    EVENT_ACTIVITY_CONTROL_CREATE_ID = 3,
    EVENT_ACTIVITY_CONTROL_GET_SET_ID = 4,
    EVENT_ACTIVITY_CONTROL_CREATE_SET_ID = 5
};

EXTERN_C int QCALLTYPE EventPipeInternal_EventActivityIdControl(uint32_t controlCode, GUID *pActivityId)
{
    int retVal = 0;
    ep_rt_thread_activity_id_handle_t activityIdHandle = ep_thread_get_activity_id_handle ();
    if (activityIdHandle == NULL || pActivityId == NULL)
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

            ep_rt_thread_get_activity_id (activityIdHandle, reinterpret_cast<uint8_t *>(pActivityId), EP_ACTIVITY_ID_SIZE);
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_SET_ID:

            ep_rt_thread_set_activity_id (activityIdHandle, reinterpret_cast<uint8_t *>(pActivityId), EP_ACTIVITY_ID_SIZE);
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_CREATE_ID:

            ep_thread_create_activity_id(reinterpret_cast<uint8_t *>(pActivityId), EP_ACTIVITY_ID_SIZE);
            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_GET_SET_ID:

            ep_rt_thread_get_activity_id (activityIdHandle, reinterpret_cast<uint8_t *>(&currentActivityId), EP_ACTIVITY_ID_SIZE);
            ep_rt_thread_set_activity_id (activityIdHandle, reinterpret_cast<uint8_t *>(pActivityId), EP_ACTIVITY_ID_SIZE);
            *pActivityId = currentActivityId;

            break;

        case ActivityControlCode::EVENT_ACTIVITY_CONTROL_CREATE_SET_ID:

            ep_rt_thread_get_activity_id (activityIdHandle, reinterpret_cast<uint8_t *>(pActivityId), EP_ACTIVITY_ID_SIZE);
            ep_thread_create_activity_id(reinterpret_cast<uint8_t *>(&currentActivityId), EP_ACTIVITY_ID_SIZE);
            ep_rt_thread_set_activity_id (activityIdHandle, reinterpret_cast<uint8_t *>(&currentActivityId), EP_ACTIVITY_ID_SIZE);
            break;

        default:
            retVal = 1;
        }
    }

    return retVal;
}

EXTERN_C void QCALLTYPE EventPipeInternal_WriteEventData(
    intptr_t eventHandle,
    EventData *pEventData,
    uint32_t eventDataCount,
    const GUID * pActivityId,
    const GUID * pRelatedActivityId)
{
    _ASSERTE(eventHandle != 0);
    EventPipeEvent *pEvent = reinterpret_cast<EventPipeEvent *>(eventHandle);
    ep_write_event_2(pEvent, pEventData, eventDataCount, reinterpret_cast<const uint8_t*>(pActivityId), reinterpret_cast<const uint8_t*>(pRelatedActivityId));
}

EXTERN_C UInt32_BOOL QCALLTYPE EventPipeInternal_GetSessionInfo(uint64_t sessionID, EventPipeSessionInfo *pSessionInfo)
{
    bool retVal = false;
    if (pSessionInfo != NULL)
    {
        EventPipeSession *pSession = ep_get_session(sessionID);
        if (pSession != NULL)
        {
            pSessionInfo->StartTimeAsUTCFileTime = ep_session_get_session_start_time (pSession);
            pSessionInfo->StartTimeStamp = ep_session_get_session_start_timestamp(pSession);
            pSessionInfo->TimeStampFrequency = minipal_hires_tick_frequency();
            retVal = true;
        }
    }
    return retVal;
}

EXTERN_C UInt32_BOOL QCALLTYPE EventPipeInternal_GetNextEvent(uint64_t sessionID, EventPipeEventInstanceData *pInstance)
{
    EventPipeEventInstance *pNextInstance = NULL;
    _ASSERTE(pInstance != NULL);

    pNextInstance = ep_get_next_event(sessionID);
    if (pNextInstance)
    {
        pInstance->ProviderID = ep_event_get_provider(ep_event_instance_get_ep_event(pNextInstance));
        pInstance->EventID = ep_event_get_event_id(ep_event_instance_get_ep_event(pNextInstance));
        pInstance->ThreadID = static_cast<uint32_t>(ep_event_get_event_id(ep_event_instance_get_ep_event(pNextInstance)));
        pInstance->TimeStamp = ep_event_instance_get_timestamp(pNextInstance);
        pInstance->ActivityId = *reinterpret_cast<const GUID *>(ep_event_instance_get_activity_id_cref(pNextInstance));
        pInstance->RelatedActivityId = *reinterpret_cast<const GUID *>(ep_event_instance_get_related_activity_id_cref(pNextInstance));
        pInstance->Payload = ep_event_instance_get_data(pNextInstance);
        pInstance->PayloadLength = ep_event_instance_get_data_len(pNextInstance);
    }

    return pNextInstance != NULL;
}

EXTERN_C UInt32_BOOL QCALLTYPE EventPipeInternal_SignalSession(uint64_t sessionID)
{
    EventPipeSession *const session = ep_get_session (sessionID);
    if (!session)
        return false;

    return ep_rt_wait_event_set (ep_session_get_wait_event (session));
}

EXTERN_C UInt32_BOOL QCALLTYPE EventPipeInternal_WaitForSessionSignal(uint64_t sessionID, int32_t timeoutMs)
{
    EventPipeSession *const session = ep_get_session (sessionID);
    if (!session)
        return false;

    return !ep_rt_wait_event_wait (ep_session_get_wait_event (session), (uint32_t)timeoutMs, false) ? true : false;
}

#endif // FEATURE_PERFTRACING
