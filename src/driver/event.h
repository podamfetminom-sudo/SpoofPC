#pragma once
#include "identity.h"

VOID SpoofEventInitialize(VOID);

VOID SpoofEventPublish(ULONG Source, ULONG IoControlCode, ULONG DeviceNumber);
NTSTATUS SpoofEventQuery(
    _Out_writes_to_(Capacity, *Count) PSPOOF_EVENT Events,
    _In_ ULONG Capacity,
    _In_ LONGLONG SinceSequence,
    _Out_ ULONG *Count,
    _Out_ LONGLONG *NextSequence);
VOID SpoofEventStats(_Out_ PSPOOF_STATS Stats);
