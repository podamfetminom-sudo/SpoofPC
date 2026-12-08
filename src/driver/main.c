// ---------------------------------------------------------------------------
// main.c - точка входа драйвера (KMDF 1.33, Windows 11 x64).
//
// DriverEntry создаёт фильтр класса DiskDrive (через EvtDriverDeviceAdd в
// diskflt.c) и отдельный control device с device interface: это единственный
// канал наружу, юзермод-клиент появится отдельной итерацией.
//
// Глобального состояния с выделением памяти нет, всё живёт в объектах
// фреймворка и статических счётчиках, поэтому повторные загрузка/выгрузка
// не оставляют мусора.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include <wdf.h>
#include "event.h"


#define DISKFLT_TAG "[SpoofPC:DiskFlt] "

#define SPOOF_BUILD_DATE "2026-12-07"
#define SPOOF_BUILD_TIME "00:00"

// IOCTL канала управления. Код держим рядом с обработчиком: общий заголовок
// появится вместе с юзермод-клиентом.
#define IOCTL_DISKFLT_QUERY_STATS \
    CTL_CODE(FILE_DEVICE_DISK, 0x0801, METHOD_BUFFERED, FILE_READ_DATA)

typedef struct _DISKFLT_STATS {
    ULONG StorageQuery;
    ULONG AtaPassThrough;
    ULONG Other;
} DISKFLT_STATS, *PDISKFLT_STATS;

// Реализация в diskflt.c.
NTSTATUS DiskFltEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit);

VOID DiskFltGlobalStats(
    _Out_ ULONG *StorageQuery,
    _Out_ ULONG *AtaPassThrough,
    _Out_ ULONG *Other);

static const GUID DiskFltInterfaceGuid = {
    0x6C1F4A82, 0x3D77, 0x4E1B, { 0x9C, 0x5A, 0x2E, 0x8B, 0x7F, 0x0D, 0x4A, 0x13 }
};

// ---------------------------------------------------------------------------
// Канал управления
// ---------------------------------------------------------------------------

static VOID DiskFltEvtControlDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    PVOID buffer = NULL;
    size_t used = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t information = 0;

    UNREFERENCED_PARAMETER(Queue);

    switch (IoControlCode) {
    case SPOOF_IOCTL_QUERY_EVENTS: {
        PSPOOF_EVENT_QUERY query = NULL;
        PSPOOF_EVENT_RESPONSE response = NULL;
        ULONG capacity, count = 0, historyLost = 0;
        LONGLONG nextSequence = 0, firstSequence = 0;
        size_t headerSize = FIELD_OFFSET(SPOOF_EVENT_RESPONSE, Events);

        if (InputBufferLength < sizeof(*query) ||
            OutputBufferLength < headerSize + sizeof(SPOOF_EVENT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*query),
                                               &buffer, &used);
        if (!NT_SUCCESS(status)) break;
        query = (PSPOOF_EVENT_QUERY)buffer;
        if (query->Version != SPOOF_PROTOCOL_VERSION) {
            status = STATUS_REVISION_MISMATCH;
            break;
        }
        capacity = (ULONG)((OutputBufferLength - headerSize) / sizeof(SPOOF_EVENT));
        if (query->Capacity != 0 && query->Capacity < capacity) capacity = query->Capacity;
        status = WdfRequestRetrieveOutputBuffer(Request, headerSize + capacity * sizeof(SPOOF_EVENT),
                                                &buffer, &used);
        if (!NT_SUCCESS(status)) break;
        response = (PSPOOF_EVENT_RESPONSE)buffer;
        status = SpoofEventQuery(response->Events, capacity, query->SinceSequence,
                                 &count, &nextSequence, &firstSequence, &historyLost);
        if (NT_SUCCESS(status)) {
            response->Version = SPOOF_PROTOCOL_VERSION;
            response->Count = count;
            response->FirstSequence = firstSequence;
            response->LastSequence = nextSequence;
            response->HistoryLost = historyLost;
            response->ReaderLost = 0;
            information = headerSize + count * sizeof(SPOOF_EVENT);
        }
        break;
    }
    case SPOOF_IOCTL_GET_STATS:
        if (OutputBufferLength < sizeof(SPOOF_STATS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SPOOF_STATS),
                                                &buffer, &used);
        if (NT_SUCCESS(status)) {
            SpoofEventStats((PSPOOF_STATS)buffer);
            information = sizeof(SPOOF_STATS);
        }
        break;
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, information);
}

static NTSTATUS DiskFltCreateControlDevice(
    _In_ WDFDRIVER Driver)
{
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    PWDFDEVICE_INIT deviceInit;
    WDFDEVICE controlDevice = NULL;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    NTSTATUS status;

    // Только SYSTEM и Administrators: канал не должен быть доступен всем.
    deviceInit = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (deviceInit == NULL) {
        DbgPrint(DISKFLT_TAG "WdfControlDeviceInitAllocate failed\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(deviceInit, FILE_DEVICE_DISK);
    WdfDeviceInitSetCharacteristics(deviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
    WdfDeviceInitSetIoType(deviceInit, WdfDeviceIoBuffered);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    status = WdfDeviceCreate(&deviceInit, &attributes, &controlDevice);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "control WdfDeviceCreate failed: 0x%08lX\n", status);
        WdfDeviceInitFree(deviceInit);
        return status;
    }

    {
        UNICODE_STRING controlLink;
        RtlInitUnicodeString(&controlLink, L"\\DosDevices\\SpoofCoreCtl");
        status = WdfDeviceCreateSymbolicLink(controlDevice, &controlLink);
    }
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(controlDevice);
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(controlDevice, &DiskFltInterfaceGuid, NULL);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "WdfDeviceCreateDeviceInterface failed: 0x%08lX\n", status);
        WdfObjectDelete(controlDevice);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = DiskFltEvtControlDeviceControl;

    status = WdfIoQueueCreate(controlDevice,
                              &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "control WdfIoQueueCreate failed: 0x%08lX\n", status);
        WdfObjectDelete(controlDevice);
        return status;
    }

    WdfControlFinishInitializing(controlDevice);
    DbgPrint(DISKFLT_TAG "control device ready\n");
    return STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// Точка входа
// ---------------------------------------------------------------------------

DRIVER_INITIALIZE DriverEntry;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#endif

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    SpoofEventInitialize();
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    DbgPrint(DISKFLT_TAG "DriverEntry: KMDF-фильтр DiskDrive, сборка %s %s\n",
             SPOOF_BUILD_DATE, SPOOF_BUILD_TIME);

    WDF_DRIVER_CONFIG_INIT(&config, DiskFltEvtDeviceAdd);

    status = WdfDriverCreate(DriverObject,
                             RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES,
                             &config,
                             &driver);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "WdfDriverCreate failed: 0x%08lX\n", status);
        return status;
    }

    status = DiskFltCreateControlDevice(driver);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "control device creation failed: 0x%08lX\n", status);
        return status;
    }

    return STATUS_SUCCESS;
}
