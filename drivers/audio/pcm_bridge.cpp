#include "definitions.h"
#include "endpoints.h"
#include "minwavert.h"
#include "pcm_bridge.h"
LhdcPcmBridge::LhdcPcmBridge() {
    KeInitializeSpinLock(&lock_);
    state_.Size=sizeof(state_); state_.Version=LHDC_PCM_ABI_VERSION;
}
void LhdcPcmBridge::Configure(const WAVEFORMATEXTENSIBLE* format) {
    KIRQL previous;
    KeAcquireSpinLock(&lock_,&previous);
    state_.SampleRate=format->Format.nSamplesPerSec;
    state_.Bits=format->Format.wBitsPerSample;
    state_.Channels=format->Format.nChannels;
    state_.BlockAlign=format->Format.nBlockAlign;
    state_.FloatingPoint=(format->Format.wFormatTag==WAVE_FORMAT_IEEE_FLOAT ||
        (format->Format.wFormatTag==WAVE_FORMAT_EXTENSIBLE && IsEqualGUIDAligned(format->SubFormat,KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)));
    limit_=min(capacity,format->Format.nAvgBytesPerSec/5);
    limit_-=limit_%state_.BlockAlign;
    read_=used_=0;
    state_.ProducedBytes=state_.DroppedBytes=0;
    ++state_.Epoch;
    KeReleaseSpinLock(&lock_,previous);
}
void LhdcPcmBridge::SetRunning(bool running) {
    KIRQL previous;
    KeAcquireSpinLock(&lock_,&previous);
    state_.Running=running;
    if (running) {
        read_=used_=0; state_.ProducedBytes=state_.DroppedBytes=0; ++state_.Epoch;
    }
    KeReleaseSpinLock(&lock_,previous);
}
void LhdcPcmBridge::Push(const BYTE* data,ULONG bytes) {
    KIRQL previous;
    KeAcquireSpinLock(&lock_,&previous);
    if (state_.Running && !protected_ && limit_ && bytes) {
        state_.ProducedBytes+=bytes;
        if (bytes>limit_) {
            state_.DroppedBytes+=used_+bytes-limit_;
            data+=bytes-limit_; bytes=limit_; read_=used_=0;
        }
        const ULONG discard=(used_+bytes>limit_)?used_+bytes-limit_:0;
        read_+=discard;
        if (read_>=limit_) read_-=limit_;
        used_-=discard; state_.DroppedBytes+=discard;
        ULONG offset=read_+used_;
        if (offset>=limit_) offset-=limit_;
        const ULONG first=min(bytes,limit_-offset);
        RtlCopyMemory(data_+offset,data,first);
        if (first<bytes) RtlCopyMemory(data_,data+first,bytes-first);
        used_+=bytes;
    }
    KeReleaseSpinLock(&lock_,previous);
}
void LhdcPcmBridge::SetProtected(bool protected_content) {
    KIRQL previous;
    KeAcquireSpinLock(&lock_,&previous);
    protected_=protected_content;
    if (protected_) read_=used_=0;
    KeReleaseSpinLock(&lock_,previous);
}
NTSTATUS LhdcPcmBridge::Property(PPCPROPERTY_REQUEST request) {
    const ULONG id=request->PropertyItem->Id;
    if (id==LHDC_PCM_RESET) {
        if (!(request->Verb&KSPROPERTY_TYPE_SET) || request->ValueSize!=sizeof(ULONG) || !request->Value || *static_cast<ULONG*>(request->Value)!=LHDC_PCM_ABI_VERSION)
            return STATUS_INVALID_PARAMETER;
        KIRQL previous;
        KeAcquireSpinLock(&lock_,&previous);
        read_=used_=0; state_.ProducedBytes=state_.DroppedBytes=0;
        KeReleaseSpinLock(&lock_,previous);
        return STATUS_SUCCESS;
    }
    if (!(request->Verb&KSPROPERTY_TYPE_GET)) return STATUS_INVALID_DEVICE_REQUEST;
    if (request->ValueSize<sizeof(state_)) { request->ValueSize=sizeof(state_); return STATUS_BUFFER_TOO_SMALL; }
    if (!request->Value) return STATUS_INVALID_PARAMETER;
    const ULONG capacity_bytes=min(request->ValueSize-sizeof(state_),max_read_bytes);
    BYTE* payload=nullptr;
    if (id==LHDC_PCM_READ && capacity_bytes) {
        // Keep the staging buffer exclusive until the copy to the KS buffer completes.
        if (InterlockedCompareExchange(&read_buffer_in_use_,1,0)==0)
            payload=read_buffer_;
        else
            payload=static_cast<BYTE*>(ExAllocatePool2(POOL_FLAG_NON_PAGED,capacity_bytes,'PchL'));
        if (!payload) return STATUS_INSUFFICIENT_RESOURCES;
    }
    const auto release_payload=[&]() {
        if (payload==read_buffer_) InterlockedExchange(&read_buffer_in_use_,0);
        else if (payload) ExFreePoolWithTag(payload,'PchL');
    };
    LHDC_PCM_STATE snapshot{};
    KIRQL previous;
    KeAcquireSpinLock(&lock_,&previous);
    if (protected_) {
        KeReleaseSpinLock(&lock_,previous);
        release_payload();
        return STATUS_ACCESS_DENIED;
    }
    ULONG bytes=0;
    if (payload && state_.BlockAlign && limit_) {
        bytes=min(used_,capacity_bytes);
        bytes-=bytes%state_.BlockAlign;
        if (bytes) {
            const ULONG first=min(bytes,limit_-read_);
            RtlCopyMemory(payload,data_+read_,first);
            if (first<bytes) RtlCopyMemory(payload+first,data_,bytes-first);
            read_+=bytes;
            if (read_>=limit_) read_-=limit_;
            used_-=bytes;
        }
    }
    state_.BufferedBytes=used_; state_.PayloadBytes=bytes;
    snapshot=state_;
    KeReleaseSpinLock(&lock_,previous);
    // KS property buffers can be pageable. Copy to them after lowering IRQL.
    RtlCopyMemory(request->Value,&snapshot,sizeof(snapshot));
    if (bytes)
        RtlCopyMemory(static_cast<BYTE*>(request->Value)+sizeof(snapshot),payload,bytes);
    release_payload();
    request->ValueSize=sizeof(state_)+bytes;
    return STATUS_SUCCESS;
}
NTSTATUS PropertyHandler_LhdcPcm(PPCPROPERTY_REQUEST request) {
    auto* miniport=reinterpret_cast<CMiniportWaveRT*>(request->MajorTarget);
    return miniport->m_LhdcPcm.Property(request);
}
