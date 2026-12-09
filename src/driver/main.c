// ---------------------------------------------------------------------------
// main.c - точка входа драйвера (KMDF 1.33, Windows 11 x64).
//
// DriverEntry создаёт фильтр класса DiskDrive (через EvtDriverDeviceAdd в
// diskflt.c) и отдельный control device с device interface: это единственный
// канал наружу, им пользуются SpoofPC.exe profile и будущий клиент.
//
// Глобальное состояние - только профиль подмены (identity.c) и статические
// счётчики. Повторные загрузка/выгрузка не оставляют мусора.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include <wdf.h>

#include "identity.h"
#include "events.h"

#define DISKFLT_TAG "[SpoofPC:DiskFlt] "

// __DATE__/__TIME__ ломают детерминированную сборку: версия задаётся в
// identity.h (DISKFLT_BUILD_*), оттуда же её читает SpoofPC.exe status.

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
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Queue);

    switch (IoControlCode) {
    case IOCTL_DISKFLT_QUERY_STATS: {
        PDISKFLT_STATS stats;

        if (OutputBufferLength < sizeof(DISKFLT_STATS)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(Request,
                                               sizeof(DISKFLT_STATS),
                                               &buffer,
                                               &used);
        if (!NT_SUCCESS(status) || buffer == NULL) {
            WdfRequestComplete(Request, status);
            return;
        }

        stats = (PDISKFLT_STATS)buffer;
        stats->StorageQuery = 0;
        stats->AtaPassThrough = 0;
        stats->Other = 0;
        DiskFltGlobalStats(&stats->StorageQuery, &stats->AtaPassThrough, &stats->Other);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(DISKFLT_STATS));
        return;
    }

    case IOCTL_DISKFLT_SET_PROFILE: {
        const DISKFLT_PROFILE *profile;

        if (InputBufferLength < sizeof(DISKFLT_PROFILE)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveInputBuffer(Request,
                                              sizeof(DISKFLT_PROFILE),
                                              &buffer,
                                              &used);
        if (!NT_SUCCESS(status) || buffer == NULL) {
            WdfRequestComplete(Request, status);
            return;
        }

        profile = (const DISKFLT_PROFILE *)buffer;
        status = DiskFltIdentitySetProfile(profile);
        if (NT_SUCCESS(status)) {
            // Seed и признак активности переживают перезагрузку, иначе
            // детерминированность держалась бы только на памяти процесса.
            DiskFltIdentityPersist();
            DbgPrint(DISKFLT_TAG "profile: active, seed=0x%08lX\n", profile->Seed);
        } else {
            DbgPrint(DISKFLT_TAG "profile: отклонён, status=0x%08lX\n", status);
        }
        WdfRequestComplete(Request, status);
        return;
    }

    case IOCTL_DISKFLT_CLEAR_PROFILE:
        DiskFltIdentityClearProfile();
        DiskFltIdentityPersist();
        DbgPrint(DISKFLT_TAG "profile: выключен, ответы не меняются\n");
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;

    case IOCTL_DISKFLT_QUERY_PROFILE: {
        PDISKFLT_PROFILE profile;

        if (OutputBufferLength < sizeof(DISKFLT_PROFILE)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(Request,
                                               sizeof(DISKFLT_PROFILE),
                                               &buffer,
                                               &used);
        if (!NT_SUCCESS(status) || buffer == NULL) {
            WdfRequestComplete(Request, status);
            return;
        }

        profile = (PDISKFLT_PROFILE)buffer;
        DiskFltIdentitySnapshot(profile);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(DISKFLT_PROFILE));
        return;
    }

    case IOCTL_DISKFLT_QUERY_EVENTS: {
        size_t available = 0;
        ULONG bytesUsed = 0;

        if (OutputBufferLength < sizeof(DISKFLT_EVENTS_HEADER)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(Request,
                                                sizeof(DISKFLT_EVENTS_HEADER),
                                                &buffer,
                                                &available);
        if (!NT_SUCCESS(status) || buffer == NULL ||
            available < sizeof(DISKFLT_EVENTS_HEADER)) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
            return;
        }

        // Влезает столько записей, сколько позволяет буфер клиента; остаток
        // виден по Recorded и Dropped в заголовке.
        DiskFltEventsQuery(buffer, OutputBufferLength, &bytesUsed);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesUsed);
        return;
    }

    case IOCTL_DISKFLT_CLEAR_EVENTS:
        DiskFltEventsClear();
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;

    case IOCTL_DISKFLT_QUERY_VERSION: {
        PDISKFLT_VERSION version;

        if (OutputBufferLength < sizeof(DISKFLT_VERSION)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(Request,
                                               sizeof(DISKFLT_VERSION),
                                               &buffer,
                                               &used);
        if (!NT_SUCCESS(status) || buffer == NULL) {
            WdfRequestComplete(Request, status);
            return;
        }

        // Строка - литерал времени компиляции: форматировать нечего.
        version = (PDISKFLT_VERSION)buffer;
        RtlZeroMemory(version, sizeof(*version));
        version->Size = (ULONG)sizeof(*version);
        version->BuildLength = (ULONG)(sizeof(DISKFLT_BUILD_STRING) - 1);
        RtlCopyMemory(version->Build, DISKFLT_BUILD_STRING, version->BuildLength);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                          sizeof(DISKFLT_VERSION));
        return;
    }

    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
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
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    DbgPrint(DISKFLT_TAG "DriverEntry: KMDF-фильтр DiskDrive, сборка %s\n",
             DISKFLT_BUILD_STRING);

    // Спинлок и путь к реестру обязаны быть готовы до первого диска: их
    // читают dispatch-рутины, а профиль ещё и поднимается из Parameters.
    DiskFltIdentityInitialize(RegistryPath);
    DiskFltIdentityLoad();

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
    }

    return STATUS_SUCCESS;
}
