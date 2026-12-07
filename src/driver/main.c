// ---------------------------------------------------------------------------
// main.c - точка входа драйвера (KMDF 1.33, Windows 11 x64).
//
// Итерация 1: только регистрация фильтра класса DiskDrive. Глобального
// состояния нет, вся память принадлежит объектам фреймворка, поэтому
// повторные загрузка/выгрузка не оставляют мусора.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include <wdf.h>

// Реализация в diskflt.c.
NTSTATUS DiskFltEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit);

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

    DbgPrint("[SpoofPC:DiskFlt] DriverEntry: KMDF-фильтр DiskDrive, сборка %s %s\n",
             __DATE__, __TIME__);

    WDF_DRIVER_CONFIG_INIT(&config, DiskFltEvtDeviceAdd);

    status = WdfDriverCreate(DriverObject,
                             RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES,
                             &config,
                             &driver);
    if (!NT_SUCCESS(status)) {
        DbgPrint("[SpoofPC:DiskFlt] WdfDriverCreate failed: 0x%08lX\n", status);
        return status;
    }

    return STATUS_SUCCESS;
}
