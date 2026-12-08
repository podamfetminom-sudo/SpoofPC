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
    _In_ WDFCONTEXT Context);

VOID DiskFltGlobalStats(
    _Out_ ULONG *StorageQuery,
    _Out_ ULONG *AtaPassThrough,
    _Out_ ULONG *Other)
{
    if (StorageQuery != NULL) {
        *StorageQuery = (ULONG)InterlockedCompareExchange(&DiskFltStorageQueryTotal, 0, 0);
    }
    if (AtaPassThrough != NULL) {
        *AtaPassThrough = (ULONG)InterlockedCompareExchange(&DiskFltAtaPassThroughTotal, 0, 0);
    }
    if (Other != NULL) {
        *Other = (ULONG)InterlockedCompareExchange(&DiskFltOtherDeviceControlTotal, 0, 0);
    }
}

// В ATA каждый байт слова лежит старшим вперёд, поэтому пары байт меняются
// местами: иначе серийник распечатается "перекрученным" по два символа.
static VOID DiskFltAtaCopyString(
    _In_reads_(WordCount * 2) const UCHAR *Data,
    _In_ ULONG WordCount,
    _Out_writes_z_(OutCapacity + 1) PCHAR Out,
    _In_ ULONG OutCapacity)
{
    ULONG index = 0;
    ULONG i;

    if (Out == NULL || OutCapacity == 0) {
        return;
    }
    Out[0] = '\0';
    if (Data == NULL) {
        return;
    }

    for (i = 0; i < WordCount; i++) {
        if ((index + 2) > OutCapacity) {
            break;
        }
        Out[index++] = (CHAR)Data[i * 2 + 1];
        Out[index++] = (CHAR)Data[i * 2];
    }
    Out[index] = '\0';

    while (index > 0 && (Out[index - 1] == ' ' || Out[index - 1] == '\0')) {
        Out[--index] = '\0';
    }
    for (i = 0; i < index; i++) {
        if ((UCHAR)Out[i] < 0x20 || (UCHAR)Out[i] > 0x7E) {
            Out[i] = '.';
        }
    }
}

// METHOD_BUFFERED: вход и выход живут в одном системном буфере, длина которого
// равна максимуму из InputBufferLength и OutputBufferLength.
static size_t DiskFltRequestBufferSpan(
    _In_ WDFREQUEST Request)
{
    PVOID buffer = NULL;
    size_t inputUsed = 0;
    size_t outputUsed = 0;

    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, 0, &buffer, &inputUsed))) {
        inputUsed = 0;
    }
    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, 0, &buffer, &outputUsed))) {
        outputUsed = 0;
    }
    return (outputUsed > inputUsed) ? outputUsed : inputUsed;
}

// ---------------------------------------------------------------------------
// IOCTL_STORAGE_QUERY_PROPERTY
// ---------------------------------------------------------------------------

static VOID DiskFltLogStorageQueryRequest(
    _In_ ULONG IoControlCode,
    _In_ size_t InputBufferLength,
    _In_ size_t OutputBufferLength,
    _In_ WDFREQUEST Request)
{
    PVOID inputBuffer = NULL;
    size_t inputUsed = 0;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request,
                                           sizeof(STORAGE_PROPERTY_QUERY),
                                           &inputBuffer,
                                           &inputUsed);
    if (!NT_SUCCESS(status) || inputBuffer == NULL) {
        DbgPrint(DISKFLT_TAG "query property: ioctl=0x%08lX in=%llu out=%llu "
                 "(входной буфер мал, 0x%08lX)\n",
                 IoControlCode,
                 (unsigned long long)InputBufferLength,
                 (unsigned long long)OutputBufferLength,
                 status);
        return;
    }

    {
        const STORAGE_PROPERTY_QUERY *query =
            (const STORAGE_PROPERTY_QUERY *)inputBuffer;

        DbgPrint(DISKFLT_TAG "query property: ioctl=0x%08lX in=%llu out=%llu "
                 "propertyId=%lu queryType=%lu\n",
                 IoControlCode,
                 (unsigned long long)InputBufferLength,
                 (unsigned long long)OutputBufferLength,
                 (ULONG)query->PropertyId,
                 (ULONG)query->QueryType);
    }
}

static VOID DiskFltLogStorageDescriptor(
    _In_ WDFREQUEST Request,
    _In_ ULONG_PTR Information)
{
    PVOID outputBuffer = NULL;
    size_t outputLength = 0;
    const STORAGE_DEVICE_DESCRIPTOR *descriptor;
    ULONG serialOffset;
    ULONG validLength;
    ULONG copyLength;
    ULONG i;
    CHAR serial[DISKFLT_SERIAL_PRINT_MAX + 1];

    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request,
                                                   sizeof(STORAGE_DEVICE_DESCRIPTOR),
                                                   &outputBuffer,
                                                   &outputLength)) ||
        outputBuffer == NULL) {
        DbgPrint(DISKFLT_TAG "query property: ответный буфер меньше дескриптора\n");
        return;
    }
    if (Information < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        DbgPrint(DISKFLT_TAG "query property: драйвер вернул %llu байт\n",
                 (unsigned long long)Information);
        return;
    }

    descriptor = (const STORAGE_DEVICE_DESCRIPTOR *)outputBuffer;
    serialOffset = descriptor->SerialNumberOffset;

    // Валидная часть ответа: не больше Information, не больше буфера и не
    // больше поля Size, если оно правдоподобно.
    validLength = (Information > outputLength) ? (ULONG)outputLength : (ULONG)Information;
    if (descriptor->Size >= sizeof(STORAGE_DEVICE_DESCRIPTOR) &&
        descriptor->Size <= validLength) {
        validLength = descriptor->Size;
    }

    DbgPrint(DISKFLT_TAG "query property: version=%lu size=%lu returned=%llu "
             "serialOffset=0x%lX\n",
             (ULONG)descriptor->Version,
             (ULONG)descriptor->Size,
             (unsigned long long)Information,
             serialOffset);

    if (serialOffset < sizeof(STORAGE_DEVICE_DESCRIPTOR) || serialOffset >= validLength) {
        return;
    }

    copyLength = validLength - serialOffset;
    if (copyLength > (ULONG)DISKFLT_SERIAL_PRINT_MAX) {
        copyLength = (ULONG)DISKFLT_SERIAL_PRINT_MAX;
    }

    RtlZeroMemory(serial, sizeof(serial));
    RtlCopyMemory(serial, (const UCHAR *)outputBuffer + serialOffset, copyLength);
    for (i = 0; i < copyLength; i++) {
        if ((UCHAR)serial[i] < 0x20 || (UCHAR)serial[i] > 0x7E) {
            serial[i] = '\0';
            break;
        }
    }

    DbgPrint(DISKFLT_TAG "query property: serial=\"%s\" (offset 0x%lX)\n",
             serial, serialOffset);
}


static ULONG DiskFltRequestorPid(_In_ WDFREQUEST Request)
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    if (irp == NULL || irp->Tail.Overlay.Thread == NULL) {
        return 0;
    }
    return HandleToULong(PsGetThreadProcessId(irp->Tail.Overlay.Thread));
}
static VOID DiskFltStorageQueryComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Target);
    UNREFERENCED_PARAMETER(Context);

    if (NT_SUCCESS(Params->IoStatus.Status)) {
        PVOID inputBuffer = NULL;
        size_t inputUsed = 0;

        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                     sizeof(STORAGE_PROPERTY_QUERY),
                                                     &inputBuffer,
                                                     &inputUsed)) &&
            inputBuffer != NULL &&
            ((const STORAGE_PROPERTY_QUERY *)inputBuffer)->PropertyId ==
                StorageDeviceProperty) {
            DiskFltLogStorageDescriptor(Request, Params->IoStatus.Information);
        }
    }

    SpoofEventPublishCompleted(SpoofSourceProperty,
                               IOCTL_STORAGE_QUERY_PROPERTY,
                               DiskFltRequestorPid(Request), 0, 0,
                               (LONG)Params->IoStatus.Status,
                               (ULONGLONG)Params->IoStatus.Information,
                               NULL);

    WdfRequestCompleteWithInformation(Request,
                                      Params->IoStatus.Status,
                                      Params->IoStatus.Information);
}

// ---------------------------------------------------------------------------
// IOCTL_ATA_PASS_THROUGH / IOCTL_ATA_PASS_THROUGH_DIRECT
// ---------------------------------------------------------------------------

static VOID DiskFltLogAtaRequest(
    _In_ ULONG IoControlCode,
    _In_ size_t InputBufferLength,
    _In_ size_t OutputBufferLength,
    _In_ WDFREQUEST Request)
{
    PVOID inputBuffer = NULL;
    size_t inputUsed = 0;

    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                  sizeof(ATA_PASS_THROUGH_EX),
                                                  &inputBuffer,
                                                  &inputUsed)) ||
        inputBuffer == NULL) {
        DbgPrint(DISKFLT_TAG "ata pass-through: ioctl=0x%08lX in=%llu out=%llu "
                 "(входной буфер мал)\n",
                 IoControlCode,
                 (unsigned long long)InputBufferLength,
                 (unsigned long long)OutputBufferLength);
        return;
    }

    {
        const ATA_PASS_THROUGH_EX *ata = (const ATA_PASS_THROUGH_EX *)inputBuffer;

        DbgPrint(DISKFLT_TAG "ata pass-through: ioctl=0x%08lX in=%llu out=%llu "
                 "len=%lu flags=0x%04lX cmd=0x%02X dataLen=%lu dataOffset=%llu\n",
                 IoControlCode,
                 (unsigned long long)InputBufferLength,
                 (unsigned long long)OutputBufferLength,
                 (ULONG)ata->Length,
                 (ULONG)ata->AtaFlags,
                 (ULONG)ata->CurrentTaskFile[DISKFLT_ATA_TASKFILE_COMMAND],
                 (ULONG)ata->DataTransferLength,
                 (unsigned long long)ata->DataBufferOffset);
    }
}

// _DIRECT: блок IDENTIFY лежит в пользовательском буфере, который стек отдаёт
// через MDL запроса. Completion-рутина может выполняться в контексте другого
// процесса, поэтому адрес юзермода здесь не разыменовывается — берётся MDL и
// отображается. Сам MDL WDFMEMORY не отдаёт, поэтому он берётся из IRP.
static VOID DiskFltLogAtaDirectSerial(
    _In_ WDFREQUEST Request,
    _In_ ULONG IoControlCode)
{
    WDFMEMORY outputMemory = NULL;
    PMDL mdl;
    PVOID block;
    ULONG blockBytes;
    CHAR serial[DISKFLT_ATA_SERIAL_MAX + 1];
    NTSTATUS status;

    status = WdfRequestRetrieveOutputMemory(Request, &outputMemory);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX direct, "
                 "output memory недоступна (0x%08lX)\n",
                 IoControlCode, status);
        return;
    }

    mdl = WdfRequestWdmGetIrp(Request)->MdlAddress;
    if (mdl == NULL) {
        // METHOD_BUFFERED-запрос без MDL: DataBufferOffset остаётся адресом
        // юзермода, из ядра его не читаем.
        DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX IDENTIFY direct, "
                 "MDL не передан, серийник не читаем\n",
                 IoControlCode);
        return;
    }

    blockBytes = MmGetMdlByteCount(mdl);
    if (blockBytes < DISKFLT_ATA_DIRECT_MIN_BYTES) {
        DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX IDENTIFY direct, "
                 "MDL мал: %lu < %lu байт\n",
                 IoControlCode, blockBytes, DISKFLT_ATA_DIRECT_MIN_BYTES);
        return;
    }

    block = MmGetSystemAddressForMdlSafe(mdl, LowPagePriority | MdlMappingNoExecute);
    if (block == NULL) {
        DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX IDENTIFY direct, "
                 "MmGetSystemAddressForMdlSafe вернул NULL\n",
                 IoControlCode);
        return;
    }

    DiskFltAtaCopyString((const UCHAR *)block + DISKFLT_ATA_SERIAL_OFFSET,
                         DISKFLT_ATA_SERIAL_WORDS,
                         serial,
                         DISKFLT_ATA_SERIAL_MAX);

    DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX IDENTIFY direct "
             "serial=\"%s\" (offset 0x%lX от начала MDL, %lu байт)\n",
             IoControlCode, serial, (ULONG)DISKFLT_ATA_SERIAL_OFFSET, blockBytes);
}

static VOID DiskFltLogAtaResponse(
    _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS parameters;
    PVOID inputBuffer = NULL;
    size_t inputUsed = 0;
    size_t available;
    const ATA_PASS_THROUGH_EX *ata;
    const UCHAR *identify;
    CHAR serial[DISKFLT_ATA_SERIAL_MAX + 1];
    size_t dataOffset;
    ULONG ioControlCode;

    WDF_REQUEST_PARAMETERS_INIT(&parameters);
    WdfRequestGetParameters(Request, &parameters);
    if (parameters.Type != WdfRequestTypeDeviceControl) {
        return;
    }
    ioControlCode = parameters.Parameters.DeviceIoControl.IoControlCode;

    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                  sizeof(ATA_PASS_THROUGH_EX),
                                                  &inputBuffer,
                                                  &inputUsed)) ||
        inputBuffer == NULL) {
        return;
    }
    ata = (const ATA_PASS_THROUGH_EX *)inputBuffer;

    if (ata->CurrentTaskFile[DISKFLT_ATA_TASKFILE_COMMAND] != DISKFLT_ATA_CMD_IDENTIFY) {
        DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX cmd=0x%02X (не IDENTIFY)\n",
                 ioControlCode,
                 (ULONG)ata->CurrentTaskFile[DISKFLT_ATA_TASKFILE_COMMAND]);
        return;
    }

    if ((ata->AtaFlags & DISKFLT_ATA_FLAG_DATA_IN) == 0 ||
        ata->DataTransferLength < DISKFLT_ATA_IDENTIFY_SIZE) {
        DbgPrint(DISKFLT_TAG "ata response: ioctl=0x%08lX IDENTIFY без данных\n",
                 ioControlCode);
        return;
    }

    if (ioControlCode == IOCTL_ATA_PASS_THROUGH_DIRECT) {
        DiskFltLogAtaDirectSerial(Request, ioControlCode);
        return;
    }

    // DataBufferOffset в buffered-запросе отсчитывается от начала
    // ATA_PASS_THROUGH_EX, а не от начала буфера.
    dataOffset = (size_t)ata->DataBufferOffset;
    available = DiskFltRequestBufferSpan(Request);

    if (dataOffset + DISKFLT_ATA_IDENTIFY_SIZE > available) {
        DbgPrint(DISKFLT_TAG "ata response: блок IDENTIFY вне буфера "
                 "(offset=%llu available=%llu)\n",
                 (unsigned long long)dataOffset,
                 (unsigned long long)available);
        return;
    }

    identify = (const UCHAR *)ata + dataOffset;
    DiskFltAtaCopyString(identify + DISKFLT_ATA_SERIAL_OFFSET,
                         DISKFLT_ATA_SERIAL_WORDS,
                         serial,
                         DISKFLT_ATA_SERIAL_MAX);

    DbgPrint(DISKFLT_TAG "ata response: IDENTIFY serial=\"%s\" (offset 0x%lX, слово 10)\n",
             serial, (ULONG)DISKFLT_ATA_SERIAL_OFFSET);
}

static VOID DiskFltAtaPassThroughComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Target);
    UNREFERENCED_PARAMETER(Context);

    if (NT_SUCCESS(Params->IoStatus.Status)) {
        DiskFltLogAtaResponse(Request);
    }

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
}static VOID DiskFltAtaPassThroughComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    WDF_REQUEST_PARAMETERS parameters;
    ULONG ataIoctl = IOCTL_ATA_PASS_THROUGH;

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

    SpoofEventPublishCompleted(SpoofSourceAta, ataIoctl,
                               DiskFltRequestorPid(Request), 0, 0,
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
