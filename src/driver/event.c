#include <ntddk.h>
#include "identity.h"

#define SPOOF_EVENT_TAG 'vEpS'

static KSPIN_LOCK SpoofEventLock;
static SPOOF_EVENT SpoofEventRing[SPOOF_RING_CAPACITY];
static LONGLONG SpoofNextSequence;
static ULONG SpoofDropped;
static ULONG SpoofOverrides;
static ULONG SpoofObservers;

VOID SpoofEventInitialize(VOID)
{
    KeInitializeSpinLock(&SpoofEventLock);
}

VOID SpoofEventPublishCompleted(ULONG Source, ULONG IoControlCode, ULONG ProcessId,
                                   ULONG ThreadId, ULONG DeviceNumber, LONG Status,
                                   ULONGLONG Information, const CHAR *Serial)
{
    KIRQL irql;
    SPOOF_EVENT *event;
    ULONG i;

    KeAcquireSpinLock(&SpoofEventLock, &irql);
    if (SpoofNextSequence >= SPOOF_RING_CAPACITY) {
        SpoofDropped++;
    }
    event = &SpoofEventRing[(ULONG)(SpoofNextSequence % SPOOF_RING_CAPACITY)];
    RtlZeroMemory(event, sizeof(*event));
    event->Sequence = ++SpoofNextSequence;
    KeQuerySystemTime(&event->Timestamp);
    event->ProcessId = ProcessId;
    event->ThreadId = ThreadId;
    event->RequestorKnown = (ProcessId != 0) ? 1 : 0;
    event->IoControlCode = IoControlCode;
    event->DeviceNumber = DeviceNumber;
    event->Source = (UCHAR)Source;
    event->Action = SpoofActionObserved;
    event->Status = Status;
    event->Information = Information;
    if (Serial != NULL) {
        for (i = 0; i < SPOOF_SERIAL_MAX - 1 && Serial[i] != '\0'; i++) {
            event->Original[i] = Serial[i];
        }
        event->Original[i] = '\0';
    }
    KeReleaseSpinLock(&SpoofEventLock, irql);
}
NTSTATUS SpoofEventQuery(
    PSPOOF_EVENT Events,
    ULONG Capacity,
    LONGLONG SinceSequence,
    ULONG *Count,
    LONGLONG *NextSequence,
    LONGLONG *FirstSequence,
    ULONG *HistoryLost)
{
    KIRQL irql;
    LONGLONG first;
    LONGLONG sequence;

    if (Events == NULL || Count == NULL || NextSequence == NULL || FirstSequence == NULL || HistoryLost == NULL || Capacity == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    KeAcquireSpinLock(&SpoofEventLock, &irql);
    *Count = 0;
    *NextSequence = SpoofNextSequence;
    first = SpoofNextSequence - SPOOF_RING_CAPACITY + 1;
    if (first < 1) first = 1;
    *FirstSequence = first;
    *HistoryLost = (SinceSequence > 0 && SinceSequence < first - 1) ? 1 : 0;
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
