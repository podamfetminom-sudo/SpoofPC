#pragma once
#if defined(_KERNEL_MODE)
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

// Общий заголовок: ядро и юзермод. Только объявления.

#define SPOOF_CTL_DEVICE          L"\\Device\\SpoofCoreCtl"
#define SPOOF_CTL_LINK            L"\\DosDevices\\SpoofCoreCtl"
#define SPOOF_CTL_WIN32           L"\\\\.\\SpoofCoreCtl"
#define SPOOF_PROTOCOL_VERSION    1
#define SPOOF_PROFILE_VERSION     1
#define SPOOF_IMAGE_MAX           48
#define SPOOF_SERIAL_MAX          40
#define SPOOF_RING_CAPACITY       512
#define SPOOF_FLAG_DISK_SERIAL    0x00000001UL

#define SPOOF_IOCTL_GET_PROFILE   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define SPOOF_IOCTL_SET_PROFILE   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define SPOOF_IOCTL_QUERY_EVENTS  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define SPOOF_IOCTL_CLEAR_EVENTS  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define SPOOF_IOCTL_GET_STATS     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _SPOOF_EVENT_QUERY {
    ULONG Version;
    LONGLONG SinceSequence;
    ULONG Capacity;
    ULONG Reserved;
} SPOOF_EVENT_QUERY, *PSPOOF_EVENT_QUERY;

typedef struct _SPOOF_EVENT_RESPONSE {
    ULONG Version;
    ULONG Count;
    LONGLONG FirstSequence;
    LONGLONG LastSequence;
    ULONG HistoryLost;
    ULONG ReaderLost;
    SPOOF_EVENT Events[1];
} SPOOF_EVENT_RESPONSE, *PSPOOF_EVENT_RESPONSE;

typedef enum _SPOOF_SOURCE {
    SpoofSourceProperty = 1,
    SpoofSourceAta,
    SpoofSourceOther
} SPOOF_SOURCE;

typedef enum _SPOOF_ACTION {
    SpoofActionObserved = 0,
    SpoofActionOverridden,
    SpoofActionSkipped
} SPOOF_ACTION;

typedef struct _SPOOF_PROFILE {
    ULONG Version;
    ULONG Flags;
    ULONG ApplyToProcessId;
    ULONG Reserved;
    WCHAR DiskSerial[SPOOF_SERIAL_MAX];
} SPOOF_PROFILE, *PSPOOF_PROFILE;

typedef struct _SPOOF_EVENT {
    LONGLONG Sequence;
    LARGE_INTEGER Timestamp;
    ULONG ProcessId;
    ULONG SessionId;
    ULONG ThreadId;
    ULONG IoControlCode;
    ULONG DeviceNumber;
    UCHAR BusType;
    UCHAR Source;
    UCHAR Action;
    UCHAR ImageChars;
    UCHAR RequestorKnown;
    USHORT Reserved;
    WCHAR Image[SPOOF_IMAGE_MAX];
    CHAR Original[SPOOF_SERIAL_MAX];
    CHAR Applied[SPOOF_SERIAL_MAX];
    LONG Status;
    ULONGLONG Information;
} SPOOF_EVENT, *PSPOOF_EVENT;

typedef struct _SPOOF_STATS {
    ULONG Pushed;
    ULONG Dropped;
    ULONG Overrides;
    ULONG Observers;
} SPOOF_STATS, *PSPOOF_STATS;
