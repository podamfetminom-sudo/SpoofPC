#pragma once
#include "identity.h"

VOID SpoofEventInitialize(VOID);

VOID SpoofEventPublishCompleted(ULONG Source, ULONG IoControlCode, ULONG ProcessId, ULONG ThreadId, ULONG DeviceNumber, LONG Status, ULONGLONG Information, const CHAR *Serial);
NTSTATUS SpoofEventQuery(
    _Out_writes_to_(Capacity, *Count) PSPOOF_EVENT Events,
    _In_ ULONG Capacity,
    _In_ LONGLONG SinceSequence,
    _Out_ ULONG *Count,
    _Out_ LONGLONG *NextSequence,
    _Out_ LONGLONG *FirstSequence,
    _Out_ ULONG *HistoryLost);
VOID SpoofEventStats(_Out_ PSPOOF_STATS Stats);
