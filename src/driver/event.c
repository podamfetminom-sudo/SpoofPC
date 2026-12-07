#include <ntddk.h>
#include "identity.h"

#define SPOOF_EVENT_TAG 'vEpS'

static KSPIN_LOCK SpoofEventLock;
static SPOOF_EVENT SpoofEventRing[SPOOF_RING_CAPACITY];
static LONGLONG SpoofNextSequence;
static ULONG SpoofDropped;
static ULONG SpoofOverrides;
static ULONG SpoofObservers;

VOID SpoofEventPublish(ULONG Source, ULONG IoControlCode, ULONG DeviceNumber)
{
    KIRQL irql;
    SPOOF_EVENT *event;
    PCHAR image;

    KeAcquireSpinLock(&SpoofEventLock, &irql);
    if (SpoofNextSequence >= SPOOF_RING_CAPACITY) {
        SpoofDropped++;
    }
    event = &SpoofEventRing[(ULONG)(SpoofNextSequence % SPOOF_RING_CAPACITY)];
    RtlZeroMemory(event, sizeof(*event));
    event->Sequence = ++SpoofNextSequence;
    KeQuerySystemTime(&event->Timestamp);
    event->ProcessId = HandleToULong(PsGetCurrentProcessId());
    event->ThreadId = HandleToULong(PsGetCurrentThreadId());
    event->IoControlCode = IoControlCode;
    event->DeviceNumber = DeviceNumber;
    event->Source = (UCHAR)Source;
    event->Action = SpoofActionObserved;
    image = (PCHAR)PsGetProcessImageFileName(PsGetCurrentProcess());
    if (image != NULL) {
        RtlStringCchCopyNA((NTSTRSAFE_PSTR)event->Image, SPOOF_IMAGE_MAX,
                           image, SPOOF_IMAGE_MAX - 1);
        event->ImageChars = (UCHAR)strlen(image);
        if (event->ImageChars >= SPOOF_IMAGE_MAX) {
            event->ImageChars = SPOOF_IMAGE_MAX - 1;
        }
    }
    KeReleaseSpinLock(&SpoofEventLock, irql);
}

NTSTATUS SpoofEventQuery(
    PSPOOF_EVENT Events,
    ULONG Capacity,
    LONGLONG SinceSequence,
    ULONG *Count,
    LONGLONG *NextSequence)
{
    KIRQL irql;
    LONGLONG first;
    LONGLONG sequence;

    if (Events == NULL || Count == NULL || NextSequence == NULL || Capacity == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    KeAcquireSpinLock(&SpoofEventLock, &irql);
    *Count = 0;
    *NextSequence = SpoofNextSequence;
    first = SpoofNextSequence - SPOOF_RING_CAPACITY + 1;
    if (first < 1) first = 1;
    for (sequence = first; sequence <= SpoofNextSequence && *Count < Capacity; sequence++) {
        if (sequence <= SinceSequence) continue;
        Events[*Count] = SpoofEventRing[(ULONG)((sequence - 1) % SPOOF_RING_CAPACITY)];
        (*Count)++;
    }
    KeReleaseSpinLock(&SpoofEventLock, irql);
    return STATUS_SUCCESS;
}

VOID SpoofEventStats(PSPOOF_STATS Stats)
{
    KIRQL irql;
    if (Stats == NULL) return;
    KeAcquireSpinLock(&SpoofEventLock, &irql);
    RtlZeroMemory(Stats, sizeof(*Stats));
    Stats->Pushed = (ULONG)SpoofNextSequence;
    Stats->Dropped = SpoofDropped;
    Stats->Overrides = SpoofOverrides;
    Stats->Observers = SpoofObservers;
    KeReleaseSpinLock(&SpoofEventLock, irql);
}
