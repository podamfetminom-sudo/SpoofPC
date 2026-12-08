// ---------------------------------------------------------------------------
// diskflt.c - верхний фильтр класса DiskDrive (KMDF 1.33, Windows 11 x64).
//
// Только телеметрия: ни один байт запроса или ответа не меняется. Фильтр
// распознаёт IOCTL_STORAGE_QUERY_PROPERTY и IOCTL_ATA_PASS_THROUGH(_DIRECT),
// печатает в DbgPrint код IOCTL, длины буферов и смещение строки серийника,
// после чего прозрачно пробрасывает запрос вниз по стеку.
//
// Основной путь — METHOD_BUFFERED: буферы уже системные, ProbeForRead здесь
// неприменим. Для _DIRECT блок данных приходит через MDL запроса, его
// отображение делается MmGetSystemAddressForMdlSafe.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include <wdf.h>
#include <ntddstor.h>
#include <ntddscsi.h>
#include "identity.h"

VOID SpoofEventPublishCompleted(ULONG Source, ULONG IoControlCode, ULONG ProcessId, ULONG ThreadId, ULONG DeviceNumber, LONG Status, ULONGLONG Information, const CHAR *Serial);

#define DISKFLT_TAG "[SpoofPC:DiskFlt] "

#define DISKFLT_ATA_TASKFILE_COMMAND 6     // индекс Command в CurrentTaskFile[]
#define DISKFLT_ATA_CMD_IDENTIFY     0xEC  // IDENTIFY DEVICE
#define DISKFLT_ATA_FLAG_DATA_IN     0x02  // ATA_FLAGS_DATA_IN
#define DISKFLT_ATA_IDENTIFY_SIZE    512   // размер блока IDENTIFY
#define DISKFLT_ATA_SERIAL_OFFSET    0x14  // слово 10 = байт 0x14
#define DISKFLT_ATA_SERIAL_WORDS     10    // слова 10..19
#define DISKFLT_ATA_SERIAL_MAX       20    // символов в серийнике ATA
// _DIRECT: серийник читается по 0x14 от начала MDL, значит MDL должен
// покрывать смещение плюс сами 20 байт серийника.
#define DISKFLT_ATA_DIRECT_MIN_BYTES \
    ((ULONG)(DISKFLT_ATA_SERIAL_OFFSET + DISKFLT_ATA_SERIAL_MAX))
#define DISKFLT_SERIAL_PRINT_MAX     32    // предел печати строки дескриптора

// Счётчики для IOCTL_DISKFLT_QUERY_STATS: суммарно по всем дискам.
static LONG DiskFltStorageQueryTotal;
static LONG DiskFltAtaPassThroughTotal;
static LONG DiskFltOtherDeviceControlTotal;

typedef struct _DISKFLT_DEVICE_CONTEXT {
    WDFDEVICE Device;

    // Счётчики по конкретному устройству: печатаются при отключении фильтра.
    LONG StorageQueryCount;
    LONG AtaPassThroughCount;
    LONG OtherDeviceControlCount;
} DISKFLT_DEVICE_CONTEXT, *PDISKFLT_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DISKFLT_DEVICE_CONTEXT, DiskFltGetDeviceContext)

static VOID DiskFltForwardRequest(
    _In_ PDISKFLT_DEVICE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_opt_ PFN_WDF_REQUEST_COMPLETION_ROUTINE CompletionRoutine,
    _In_opt_ WDFCONTEXT CompletionContext);

static VOID DiskFltStorageQueryComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context);

static VOID DiskFltAtaPassThroughComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    WDF_REQUEST_PARAMETERS parameters;
    ULONG ataIoctl = IOCTL_ATA_PASS_THROUGH;
    ULONG requestorPid;

    UNREFERENCED_PARAMETER(Target);
    UNREFERENCED_PARAMETER(Context);
    WDF_REQUEST_PARAMETERS_INIT(&parameters);
    WdfRequestGetParameters(Request, &parameters);
    if (parameters.Type == WdfRequestTypeDeviceControl) {
        ataIoctl = parameters.Parameters.DeviceIoControl.IoControlCode;
    }

    if (NT_SUCCESS(Params->IoStatus.Status)) {
        DiskFltLogAtaResponse(Request);
    }

    requestorPid = IoGetRequestorProcessId(WdfRequestWdmGetIrp(Request));
    SpoofEventPublishCompleted(SpoofSourceAta, ataIoctl, requestorPid, 0, 0,
                               (LONG)Params->IoStatus.Status,
                               (ULONGLONG)Params->IoStatus.Information,
                               NULL);

    WdfRequestCompleteWithInformation(Request,
                                      Params->IoStatus.Status,
                                      Params->IoStatus.Information);
}

// ---------------------------------------------------------------------------
// Проброс запросов: запрос всегда уходит вниз ровно один раз.
// ---------------------------------------------------------------------------

static VOID DiskFltForwardRequest(
    _In_ PDISKFLT_DEVICE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_opt_ PFN_WDF_REQUEST_COMPLETION_ROUTINE CompletionRoutine,
    _In_opt_ WDFCONTEXT CompletionContext)
{
    NTSTATUS status;

    WdfRequestFormatRequestUsingCurrentType(Request);
    if (CompletionRoutine != NULL) {
        WdfRequestSetCompletionRoutine(Request, CompletionRoutine, CompletionContext);
    }

    if (!WdfRequestSend(Request, WdfDeviceGetIoTarget(Context->Device), WDF_NO_SEND_OPTIONS)) {
        // При неудачном WdfRequestSend фреймворк запрос не завершает.
        status = WdfRequestGetStatus(Request);
        if (NT_SUCCESS(status)) {
            status = STATUS_UNSUCCESSFUL;
        }
        DbgPrint(DISKFLT_TAG "send failed: 0x%08lX\n", status);
        WdfRequestComplete(Request, status);
    }
}

// ---------------------------------------------------------------------------
// Обработчики очереди
// ---------------------------------------------------------------------------

static VOID DiskFltEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    PDISKFLT_DEVICE_CONTEXT context =
        DiskFltGetDeviceContext(WdfIoQueueGetDevice(Queue));

    switch (IoControlCode) {
    case IOCTL_STORAGE_QUERY_PROPERTY:
        InterlockedIncrement(&context->StorageQueryCount);
        InterlockedIncrement(&DiskFltStorageQueryTotal);
        DiskFltLogStorageQueryRequest(IoControlCode,
                                      InputBufferLength,
                                      OutputBufferLength,
                                      Request);
        DiskFltForwardRequest(context,
                              Request,
                              DiskFltStorageQueryComplete,
                              context);
        break;

    case IOCTL_ATA_PASS_THROUGH:
    case IOCTL_ATA_PASS_THROUGH_DIRECT:
        InterlockedIncrement(&context->AtaPassThroughCount);
        InterlockedIncrement(&DiskFltAtaPassThroughTotal);
        DiskFltLogAtaRequest(IoControlCode,
                             InputBufferLength,
                             OutputBufferLength,
                             Request);
        DiskFltForwardRequest(context,
                              Request,
                              DiskFltAtaPassThroughComplete,
                              context);
        break;

    default:
        InterlockedIncrement(&context->OtherDeviceControlCount);
        InterlockedIncrement(&DiskFltOtherDeviceControlTotal);
        DiskFltForwardRequest(context, Request, NULL, NULL);
        break;
    }
}

static VOID DiskFltEvtIoInternalDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    PDISKFLT_DEVICE_CONTEXT context =
        DiskFltGetDeviceContext(WdfIoQueueGetDevice(Queue));
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(IoControlCode);

    DiskFltForwardRequest(context, Request, NULL, NULL);
}

static VOID DiskFltEvtIoRead(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t Length)
{
    PDISKFLT_DEVICE_CONTEXT context =
        DiskFltGetDeviceContext(WdfIoQueueGetDevice(Queue));

    UNREFERENCED_PARAMETER(Length);

    DiskFltForwardRequest(context, Request, NULL, NULL);
}

static VOID DiskFltEvtIoWrite(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t Length)
{
    PDISKFLT_DEVICE_CONTEXT context =
        DiskFltGetDeviceContext(WdfIoQueueGetDevice(Queue));

    UNREFERENCED_PARAMETER(Length);

    DiskFltForwardRequest(context, Request, NULL, NULL);
}

// ---------------------------------------------------------------------------
// Жизненный цикл устройства
// ---------------------------------------------------------------------------

static VOID DiskFltEvtDeviceCleanup(
    _In_ WDFOBJECT Object)
{
    PDISKFLT_DEVICE_CONTEXT context =
        DiskFltGetDeviceContext((WDFDEVICE)Object);

    DbgPrint(DISKFLT_TAG "detach: storageQuery=%ld ataPassThrough=%ld other=%ld\n",
             context->StorageQueryCount,
             context->AtaPassThroughCount,
             context->OtherDeviceControlCount);
}

NTSTATUS DiskFltEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDFDEVICE device = NULL;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    PDISKFLT_DEVICE_CONTEXT context;

    UNREFERENCED_PARAMETER(Driver);

    // Фильтру нельзя создавать своё имя устройства: он живёт в чужом стеке.
    WdfFdoInitSetFilter(DeviceInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DISKFLT_DEVICE_CONTEXT);
    attributes.EvtCleanupCallback = DiskFltEvtDeviceCleanup;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "WdfDeviceCreate failed: 0x%08lX\n", status);
        return status;
    }

    context = DiskFltGetDeviceContext(device);
    context->Device = device;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    // Фильтр не управляет питанием: очередь должна разбирать запросы в любом D-state.
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = DiskFltEvtIoDeviceControl;
    queueConfig.EvtIoInternalDeviceControl = DiskFltEvtIoInternalDeviceControl;
    queueConfig.EvtIoRead = DiskFltEvtIoRead;
    queueConfig.EvtIoWrite = DiskFltEvtIoWrite;

    status = WdfIoQueueCreate(device,
                              &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "WdfIoQueueCreate failed: 0x%08lX\n", status);
        return status;
    }

    DbgPrint(DISKFLT_TAG "attached as DiskDrive upper filter\n");
    return STATUS_SUCCESS;
}
