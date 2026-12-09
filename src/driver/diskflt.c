// ---------------------------------------------------------------------------
// diskflt.c - верхний фильтр класса DiskDrive (KMDF 1.33, Windows 11 x64).
//
// Распознаёт IOCTL_STORAGE_QUERY_PROPERTY и IOCTL_ATA_PASS_THROUGH(_DIRECT):
// пишет в DbgPrint код IOCTL, длины буферов и серийник, после чего прозрачно
// пробрасывает запрос вниз по стеку. Если профиль активен, в completion-рутине
// серийник в ответе заменяется синтетическим - одним и тем же для всех путей
// доступа к диску (см. identity.c). Выключенный профиль ничего не меняет.
//
// Подмена живёт только в completion-рутине и только после успешного статуса.
// Не удалось (нет профиля, мало места, неожиданный формат) - ответ уходит как
// есть: правка ответа никогда не ломает запрос. План подмены готовится в
// dispatch-рутине до WdfRequestSend, поэтому в completion нет выделений памяти.
//
// Основной путь — METHOD_BUFFERED: буферы уже системные, ProbeForRead здесь
// неприменим. Для _DIRECT блок данных приходит через MDL запроса, его
// отображение делается MmGetSystemAddressForMdlSafe.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include <wdf.h>
#include <ntddstor.h>
#include <ntddscsi.h>
#include <storduid.h>

#include "identity.h"
#include "events.h"

#define DISKFLT_TAG "[SpoofPC:DiskFlt] "

#define DISKFLT_ATA_TASKFILE_COMMAND 6     // индекс Command в CurrentTaskFile[]
#define DISKFLT_ATA_CMD_IDENTIFY     0xEC  // IDENTIFY DEVICE
#define DISKFLT_ATA_FLAG_DATA_IN     0x02  // ATA_FLAGS_DATA_IN
// Размер блока IDENTIFY, смещение и длина серийника живут в identity_format.h:
// там же функции, которые их используют и которые собирают тесты.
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

    // Постоянный ключ устройства (хэш instance id): по нему выводится
    // синтетический серийник, а не по наблюдаемой строке ответа.
    ULONG DeviceKey;

    // Счётчики по конкретному устройству: печатаются при отключении фильтра.
    LONG StorageQueryCount;
    LONG AtaPassThroughCount;
    LONG OtherDeviceControlCount;

    // Готовый синтетический серийник. Строится один раз: в D0Entry по ответу
    // StorageDeviceProperty, а если тот недоступен - лениво от первой
    // увиденной строки. Все пути (дескриптор, ATA, VPD 0x80 и 0x83) только
    // применяют его, поэтому результат не зависит от порядка запросов.
    // Длина публикуется через InterlockedExchange: читатель видит либо 0,
    // либо готовое значение.
    UCHAR Serial[DISKFLT_IDENTITY_SERIAL_MAX];
    LONG SerialLength;
    ULONG SerialSeed;   // соль, с которой значение построено
    // Настоящая строка, из которой выводится синтетика. Хранится отдельно и
    // всегда до результата: перестройка с новой солью идёт только от неё,
    // никогда от уже подменённого значения.
    UCHAR RealSerial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG RealLength;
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
// Подмена серийника
// ---------------------------------------------------------------------------

#define DISKFLT_POOL_TAG 'pSDF'   // SpoofPC: Disk Filter

// План подмены готовится в dispatch-рутине и живёт child-object'ом запроса:
// completion-рутина получает его через контекст и ничего не выделяет. В плане
// снимок того, что нужно ответу, - ключ устройства и соль профиля: сам профиль
// между dispatch и completion может измениться, а один ответ должен остаться
// согласованным.
typedef struct _DISKFLT_SPOOF_PLAN {
    // Ключ и соль нужны только для ленивого построения, если в контексте
    // значения ещё нет (профиль включили после загрузки).
    ULONG DeviceKey;
    ULONG Seed;
    // Готовое значение: снимок контекста на момент запроса.
    UCHAR Serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG SerialLength;
    PDISKFLT_DEVICE_CONTEXT Device;
} DISKFLT_SPOOF_PLAN, *PDISKFLT_SPOOF_PLAN;

// Строит синтетику из настоящей строки и фиксирует на устройстве все три
// величины: настоящую строку, соль и результат. Настоящая сохраняется до
// результата, поэтому перестройка с новой солью выводится из неё, а не из
// предыдущей синтетики: hash(hash(real)) не появляется.
static BOOLEAN DiskFltStoreSerial(
    _In_ PDISKFLT_DEVICE_CONTEXT Context,
    _In_reads_(ObservedLength) const UCHAR *Observed,
    _In_ ULONG ObservedLength,
    _In_ ULONG Seed)
{
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG length = 0;

    if (Context == NULL || Observed == NULL || ObservedLength == 0) {
        return FALSE;
    }
    if (!DiskFltIdentityBuildSerial(Context->DeviceKey, Seed,
                                    Observed, ObservedLength,
                                    serial, &length)) {
        return FALSE;
    }

    if (ObservedLength > DISKFLT_IDENTITY_SERIAL_MAX) {
        ObservedLength = DISKFLT_IDENTITY_SERIAL_MAX;
    }
    RtlCopyMemory(Context->RealSerial, Observed, ObservedLength);
    Context->RealLength = ObservedLength;
    RtlCopyMemory(Context->Serial, serial, length);
    Context->SerialSeed = Seed;
    InterlockedExchange(&Context->SerialLength, (LONG)length);
    return TRUE;
}

// Возвращает NULL, если профиль выключен (запрос идёт ровно как раньше) или
// если план не удалось выделить: подмена - необязательная часть, запрос важнее.
static PDISKFLT_SPOOF_PLAN DiskFltPrepareSpoofPlan(
    _In_ WDFREQUEST Request,
    _In_ const PDISKFLT_DEVICE_CONTEXT Context)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFMEMORY memory;
    PDISKFLT_SPOOF_PLAN plan = NULL;
    DISKFLT_PROFILE profile;
    NTSTATUS status;

    DiskFltIdentitySnapshot(&profile);
    if ((profile.Flags & DISKFLT_PROFILE_FLAG_ACTIVE) == 0) {
        return NULL;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = (WDFOBJECT)Request;
    status = WdfMemoryCreate(&attributes,
                             NonPagedPoolNx,
                             DISKFLT_POOL_TAG,
                             sizeof(DISKFLT_SPOOF_PLAN),
                             &memory,
                             (PVOID *)&plan);
    if (!NT_SUCCESS(status) || plan == NULL) {
        DbgPrint(DISKFLT_TAG "spoof plan: WdfMemoryCreate failed 0x%08lX, "
                 "запрос идёт без подмены\n", status);
        return NULL;
    }

    plan->DeviceKey = Context->DeviceKey;
    plan->Seed = profile.Seed;
    plan->Device = Context;

    // Новая соль - новое значение. Перестраивается сразу от настоящей строки,
    // если она уже известна; иначе значение будет построено лениво от первой
    // увиденной. Из прежней синтетики ничего не выводится.
    if (Context->SerialLength != 0 && Context->SerialSeed != profile.Seed) {
        if (Context->RealLength == 0 ||
            !DiskFltStoreSerial(Context, Context->RealSerial,
                                Context->RealLength, profile.Seed)) {
            InterlockedExchange(&Context->SerialLength, 0);
            Context->SerialSeed = profile.Seed;
            DbgPrint(DISKFLT_TAG "serial: соль сменилась, настоящей строки "
                     "нет - значение построится лениво\n");
        }
    }

    plan->SerialLength = (ULONG)InterlockedCompareExchange(&Context->SerialLength, 0, 0);
    if (plan->SerialLength > DISKFLT_IDENTITY_SERIAL_MAX) {
        plan->SerialLength = 0;
    }
    if (plan->SerialLength != 0) {
        RtlCopyMemory(plan->Serial, Context->Serial, plan->SerialLength);
    }
    return plan;
}

// Готовое значение для ответа: если в контексте его ещё нет (профиль включён
// после загрузки, запрос в D0Entry не удался), оно строится один раз
// здесь и сразу фиксируется на устройстве. Дальше значение неизменно, сколько
// бы разных строк ни увидели разные пути.
static BOOLEAN DiskFltEnsureSerial(
    _In_opt_ PDISKFLT_SPOOF_PLAN Plan,
    _In_reads_(ObservedLength) const UCHAR *Observed,
    _In_ ULONG ObservedLength)
{
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG length = 0;

    if (Plan == NULL) {
        return FALSE;
    }
    if (Plan->SerialLength != 0) {
        return TRUE;
    }
    if (Observed == NULL || ObservedLength == 0) {
        return FALSE;
    }
    if (Plan->Device != NULL) {
        // Настоящая строка сохраняется вместе с результатом: без неё
        // перестройка с новой солью была бы невозможна.
        if (!DiskFltStoreSerial(Plan->Device, Observed, ObservedLength,
                                Plan->Seed)) {
            return FALSE;
        }
        Plan->SerialLength =
            (ULONG)InterlockedCompareExchange(&Plan->Device->SerialLength, 0, 0);
        if (Plan->SerialLength == 0 ||
            Plan->SerialLength > DISKFLT_IDENTITY_SERIAL_MAX) {
            Plan->SerialLength = 0;
            return FALSE;
        }
        RtlCopyMemory(Plan->Serial, Plan->Device->Serial, Plan->SerialLength);
    } else {
        if (!DiskFltIdentityBuildSerial(Plan->DeviceKey, Plan->Seed,
                                        Observed, ObservedLength,
                                        serial, &length)) {
            return FALSE;
        }
        RtlCopyMemory(Plan->Serial, serial, length);
        Plan->SerialLength = length;
    }
    DbgPrint(DISKFLT_TAG "serial: построен лениво от наблюдаемой строки, "
             "длина %lu; значение зафиксировано\n", Plan->SerialLength);
    return TRUE;
}

// Код IOCTL, с которым запрос пришёл: completion-рутина его не получает, а в
// журнале событий без него не понять, какой путь читал диск.
static ULONG DiskFltRequestIoControl(
    _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS parameters;

    WDF_REQUEST_PARAMETERS_INIT(&parameters);
    WdfRequestGetParameters(Request, &parameters);
    if (parameters.Type != WdfRequestTypeDeviceControl) {
        return 0;
    }
    return parameters.Parameters.DeviceIoControl.IoControlCode;
}

// Длина ASCII-строки без учёта завершающего нуля; буфер не обязан быть
// строкой - тогда вернётся Max.
static ULONG DiskFltAsciiLength(
    _In_reads_(Max) const UCHAR *Text,
    _In_ ULONG Max)
{
    ULONG length = 0;

    while (length < Max && Text[length] != 0) {
        length++;
    }
    return length;
}

// Подменяет серийник в STORAGE_DEVICE_DESCRIPTOR, лежащем по адресу Buffer.
// Место под строку уже занято настоящим серийником, поэтому синтетический
// берётся той же длины: ничего не сдвигается, а Size ответа остаётся верным.
// Пустая строка, отсутствие нуля или не печатные символы - это не серийник,
// ответ уходит без изменений.
//
// Функция вызывается из двух мест: из StorageDeviceProperty и из вложенного
// дескриптора внутри StorageDeviceUniqueIdProperty. Одна точка значит, что
// оба пути всегда дают одно и то же значение.
static BOOLEAN DiskFltSpoofDeviceDescriptor(
    _Inout_updates_(ValidLength) PUCHAR Buffer,
    _In_ ULONG ValidLength,
    _In_ PDISKFLT_SPOOF_PLAN Plan,
    _Out_writes_opt_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *SerialOut,
    _Out_opt_ PULONG SerialLengthOut)
{
    STORAGE_DEVICE_DESCRIPTOR *descriptor;
    PUCHAR serialField;
    ULONG serialOffset;
    ULONG available;
    ULONG realLength = 0;
    ULONG serialLength = 0;
    ULONG i;
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    UCHAR observed[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG observedLength;
    CHAR realPrint[DISKFLT_SERIAL_PRINT_MAX + 1];
    CHAR serialPrint[DISKFLT_IDENTITY_SERIAL_MAX + 1];

    if (Buffer == NULL || ValidLength < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        return FALSE;
    }

    descriptor = (STORAGE_DEVICE_DESCRIPTOR *)Buffer;
    // Size самого дескриптора может быть меньше того, что отдал драйвер:
    // дальше его границ ничего своего нет.
    if (descriptor->Size >= sizeof(STORAGE_DEVICE_DESCRIPTOR) &&
        descriptor->Size <= ValidLength) {
        ValidLength = descriptor->Size;
    }

    serialOffset = descriptor->SerialNumberOffset;
    if (serialOffset < sizeof(STORAGE_DEVICE_DESCRIPTOR) || serialOffset >= ValidLength) {
        return FALSE;
    }

    serialField = Buffer + serialOffset;
    available = ValidLength - serialOffset;

    // Копия настоящего значения для журнала: ApplySerialField пишет поверх.
    while (realLength < available &&
           realLength < (ULONG)DISKFLT_SERIAL_PRINT_MAX &&
           serialField[realLength] != 0) {
        UCHAR value = serialField[realLength];

        realPrint[realLength] = (value >= 0x20 && value <= 0x7E) ? (CHAR)value : '.';
        realLength++;
    }
    realPrint[realLength] = '\0';

    // Копия настоящей строки до подмены: она нужна, только если значения в
    // контексте ещё нет (тогда оно строится один раз здесь).
    observedLength = (realLength > DISKFLT_IDENTITY_SERIAL_MAX)
                         ? DISKFLT_IDENTITY_SERIAL_MAX : realLength;
    RtlCopyMemory(observed, serialField, observedLength);

    if (!DiskFltEnsureSerial(Plan, observed, observedLength)) {
        DbgPrint(DISKFLT_TAG "query spoof: серийник не распознан, "
                 "ответ не меняем\n");
        return FALSE;
    }

    // Применение готового значения: ни ключ, ни соль здесь больше не нужны.
    serialLength = Plan->SerialLength;
    if (serialLength + 1 > available) {
        return FALSE;
    }
    RtlCopyMemory(serialField, Plan->Serial, serialLength);
    serialField[serialLength] = 0;
    RtlCopyMemory(serial, Plan->Serial, serialLength);

    RtlZeroMemory(serialPrint, sizeof(serialPrint));
    for (i = 0; i < serialLength; i++) {
        serialPrint[i] = (CHAR)serial[i];
    }

    DbgPrint(DISKFLT_TAG "query spoof: serial \"%s\" -> \"%s\" (offset 0x%lX)\n",
             realPrint, serialPrint, serialOffset);

    // Тот же самый серийник уходит в цепочку идентификаторов DUID: значение
    // строится здесь один раз, наружу отдаётся копия.
    if (SerialOut != NULL) {
        RtlCopyMemory(SerialOut, serial, serialLength);
    }
    if (SerialLengthOut != NULL) {
        *SerialLengthOut = serialLength;
    }
    return TRUE;
}

// Response на StorageDeviceProperty: буфер ответа забирается у запроса,
// граница берётся по Information.
static BOOLEAN DiskFltSpoofStorageDescriptor(
    _In_ WDFREQUEST Request,
    _In_ ULONG_PTR Information,
    _In_ PDISKFLT_SPOOF_PLAN Plan)
{
    PVOID outputBuffer = NULL;
    size_t outputLength = 0;
    ULONG validLength;

    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request,
                                                   sizeof(STORAGE_DEVICE_DESCRIPTOR),
                                                   &outputBuffer,
                                                   &outputLength)) ||
        outputBuffer == NULL) {
        return FALSE;
    }
    // PropertyExistsQuery отвечает Information == 0, дальше он не пройдёт:
    // правка отсекается по размеру, а не по статусу запроса.
    if (Information < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        return FALSE;
    }

    validLength = (Information > outputLength) ? (ULONG)outputLength : (ULONG)Information;
    return DiskFltSpoofDeviceDescriptor((PUCHAR)outputBuffer, validLength, Plan, NULL, NULL);
}

// Response на StorageDeviceUniqueIdProperty (DUID, storduid.h).
//
// DUID - пять ULONG заголовка и смещения на три вложенные структуры.
// Серийник диска есть только во вложенном STORAGE_DEVICE_DESCRIPTOR
// (StorageDeviceOffset). В цепочке идентификаторов (StorageDeviceIdOffset)
// серийного типа нет (STORAGE_IDENTIFIER_TYPE кончается на
// StorageIdTypeScsiNameString), но заводские EUI64/NAA и T10 vendor id там
// есть, и потребитель, который хэширует разобранные поля, увидит родное
// значение. Поэтому в ASCII T10 vendor id (CodeSet = ASCII,
// Type = StorageIdTypeVendorId) заменяется хвост - 16 байт после 8 байт
// вендора, - тем же синтетическим значением, что ушло в дескриптор.
// Двоичные EUI64/NAA/NCPHName не трогаются: случайные байты в NAA без
// совпадения с OUI выглядят подозрительнее родных. Битая цепочка - ответ не
// трогаем целиком. Подпись разметки (DriveLayoutSignatureOffset) - стадия 5.
static BOOLEAN DiskFltSpoofUniqueIdentifier(
    _In_ WDFREQUEST Request,
    _In_ ULONG_PTR Information,
    _In_ PDISKFLT_SPOOF_PLAN Plan)
{
    PVOID outputBuffer = NULL;
    size_t outputLength = 0;
    PSTORAGE_DEVICE_UNIQUE_IDENTIFIER duid;
    ULONG validLength;
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG serialLength = 0;
    ULONG patched;

    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
            Request, sizeof(STORAGE_DEVICE_UNIQUE_IDENTIFIER),
            &outputBuffer, &outputLength)) ||
        outputBuffer == NULL) {
        return FALSE;
    }
    if (Information < sizeof(STORAGE_DEVICE_UNIQUE_IDENTIFIER)) {
        return FALSE;
    }

    duid = (PSTORAGE_DEVICE_UNIQUE_IDENTIFIER)outputBuffer;
    validLength = (Information > outputLength) ? (ULONG)outputLength : (ULONG)Information;
    if (duid->Version != DUID_VERSION_1 ||
        duid->Size < sizeof(*duid) ||
        duid->Size > validLength) {
        return FALSE;
    }
    validLength = duid->Size;

    if (duid->StorageDeviceIdOffset != 0 &&
        !DiskFltIdentityValidateIdChain((const UCHAR *)outputBuffer,
                                        validLength,
                                        duid->StorageDeviceIdOffset)) {
        DbgPrint(DISKFLT_TAG "duid spoof: цепочка идентификаторов не сходится, "
                 "ответ не меняем\n");
        return FALSE;
    }

    if (duid->StorageDeviceOffset < sizeof(*duid) ||
        duid->StorageDeviceOffset >= validLength) {
        return FALSE;
    }

    if (!DiskFltSpoofDeviceDescriptor(
            (PUCHAR)outputBuffer + duid->StorageDeviceOffset,
            validLength - duid->StorageDeviceOffset,
            Plan,
            serial,
            &serialLength)) {
        return FALSE;
    }

    if (duid->StorageDeviceIdOffset != 0 && serialLength != 0) {
        patched = DiskFltIdentityApplyVendorIdTail((PUCHAR)outputBuffer,
                                                   validLength,
                                                   duid->StorageDeviceIdOffset,
                                                   serial,
                                                   serialLength);
        if (patched == 0) {
            DbgPrint(DISKFLT_TAG "duid spoof: T10 vendor id в цепочке не "
                     "найден, цепочка не менялась\n");
        } else {
            DbgPrint(DISKFLT_TAG "duid spoof: T10 vendor id обновлён "
                     "(%lu вхождений)\n", patched);
        }
    }
    return TRUE;
}

// Подменяет серийник в готовом блоке IDENTIFY DEVICE (512 байт).
static BOOLEAN DiskFltSpoofIdentifyBlock(
    _Inout_updates_(DISKFLT_ATA_IDENTIFY_SIZE) PUCHAR Block,
    _In_ PDISKFLT_SPOOF_PLAN Plan)
{
    UCHAR real[DISKFLT_ATA_SERIAL_MAX];
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG serialLength = 0;
    ULONG i;
    CHAR realPrint[DISKFLT_ATA_SERIAL_MAX + 1];
    CHAR serialPrint[DISKFLT_IDENTITY_SERIAL_MAX + 1];

    DiskFltIdentityAtaReadSerial(Block, real);
    if (!DiskFltEnsureSerial(Plan, real, DISKFLT_ATA_SERIAL_MAX)) {
        DbgPrint(DISKFLT_TAG "ata spoof: серийник не распознан, "
                 "блок не меняем\n");
        return FALSE;
    }
    serialLength = Plan->SerialLength;
    RtlCopyMemory(serial, Plan->Serial, serialLength);

    // Значение уже в обычном порядке байт: печатаем как есть, без повторной
    // перестановки, которую делает DiskFltAtaCopyString.
    for (i = 0; i < DISKFLT_ATA_SERIAL_MAX; i++) {
        realPrint[i] = (CHAR)real[i];
    }
    realPrint[DISKFLT_ATA_SERIAL_MAX] = '\0';
    while (i > 0 && (realPrint[i - 1] == ' ' || realPrint[i - 1] == '\0')) {
        realPrint[--i] = '\0';
    }
    RtlZeroMemory(serialPrint, sizeof(serialPrint));
    for (i = 0; i < serialLength; i++) {
        serialPrint[i] = (CHAR)serial[i];
    }

    DiskFltIdentityAtaWriteSerial(Block, serial, serialLength);
    DiskFltIdentityAtaUpdateChecksum(Block);

    DbgPrint(DISKFLT_TAG "ata spoof: IDENTIFY serial \"%s\" -> \"%s\", "
             "слово 255 пересчитано\n", realPrint, serialPrint);
    return TRUE;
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

static VOID DiskFltStorageDescriptorResponse(
    _In_ WDFREQUEST Request,
    _In_ ULONG_PTR Information,
    _In_opt_ PDISKFLT_SPOOF_PLAN Plan)
{
    PVOID outputBuffer = NULL;
    size_t outputLength = 0;
    const STORAGE_DEVICE_DESCRIPTOR *descriptor;
    ULONG serialOffset;
    ULONG validLength;
    ULONG copyLength;
    ULONG printLength;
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
    printLength = i;

    DbgPrint(DISKFLT_TAG "query property: serial=\"%s\" (offset 0x%lX)\n",
             serial, serialOffset);

    {
        ULONG flags = 0;

        if (Plan != NULL) {
            flags |= DISKFLT_EVENT_FLAG_PROFILE;
            if (DiskFltSpoofStorageDescriptor(Request, Information, Plan)) {
                flags |= DISKFLT_EVENT_FLAG_SPOOFED;
            }
        }
        DiskFltEventsRecord(DiskFltRequestIoControl(Request),
                            StorageDeviceProperty,
                            flags,
                            (const UCHAR *)serial,
                            printLength);
    }
}

static VOID DiskFltStorageQueryComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Target);

    if (NT_SUCCESS(Params->IoStatus.Status)) {
        PVOID inputBuffer = NULL;
        size_t inputUsed = 0;

        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                     sizeof(STORAGE_PROPERTY_QUERY),
                                                     &inputBuffer,
                                                     &inputUsed)) &&
            inputBuffer != NULL) {
            const STORAGE_PROPERTY_QUERY *query =
                (const STORAGE_PROPERTY_QUERY *)inputBuffer;

            if (query->PropertyId == StorageDeviceProperty) {
                DiskFltStorageDescriptorResponse(Request,
                                                 Params->IoStatus.Information,
                                                 (PDISKFLT_SPOOF_PLAN)Context);
            } else if (query->PropertyId == StorageDeviceUniqueIdProperty &&
                       Context != NULL) {
                ULONG flags = DISKFLT_EVENT_FLAG_PROFILE;

                if (DiskFltSpoofUniqueIdentifier(Request,
                                                 Params->IoStatus.Information,
                                                 (PDISKFLT_SPOOF_PLAN)Context)) {
                    flags |= DISKFLT_EVENT_FLAG_SPOOFED;
                }
                DiskFltEventsRecord(DiskFltRequestIoControl(Request),
                                    StorageDeviceUniqueIdProperty,
                                    flags,
                                    NULL,
                                    0);
            }
        }
    }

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
static VOID DiskFltAtaDirectSerial(
    _In_ WDFREQUEST Request,
    _In_ ULONG IoControlCode,
    _In_opt_ PDISKFLT_SPOOF_PLAN Plan)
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

    {
        ULONG flags = 0;

        if (Plan != NULL) {
            flags |= DISKFLT_EVENT_FLAG_PROFILE;
            // Для подмены нужен весь блок: серийник 20 байт, но контрольная
            // сумма считается по всем словам, а не по его куску.
            if (blockBytes >= DISKFLT_ATA_IDENTIFY_SIZE) {
                if (DiskFltSpoofIdentifyBlock((PUCHAR)block, Plan)) {
                    flags |= DISKFLT_EVENT_FLAG_SPOOFED;
                }
            } else {
                DbgPrint(DISKFLT_TAG "ata spoof: ioctl=0x%08lX direct, MDL мал "
                         "для блока IDENTIFY: %lu < %lu байт\n",
                         IoControlCode, blockBytes, (ULONG)DISKFLT_ATA_IDENTIFY_SIZE);
            }
        }
        DiskFltEventsRecord(IoControlCode,
                            DISKFLT_ATA_CMD_IDENTIFY,
                            flags,
                            (const UCHAR *)serial,
                            DiskFltAsciiLength((const UCHAR *)serial, DISKFLT_ATA_SERIAL_MAX));
    }
}

static VOID DiskFltAtaPassThroughResponse(
    _In_ WDFREQUEST Request,
    _In_opt_ PDISKFLT_SPOOF_PLAN Plan)
{
    WDF_REQUEST_PARAMETERS parameters;
    PVOID inputBuffer = NULL;
    size_t inputUsed = 0;
    size_t available;
    const ATA_PASS_THROUGH_EX *ata;
    PUCHAR identify;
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
        DiskFltAtaDirectSerial(Request, ioControlCode, Plan);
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

    identify = (PUCHAR)ata + dataOffset;
    DiskFltAtaCopyString(identify + DISKFLT_ATA_SERIAL_OFFSET,
                         DISKFLT_ATA_SERIAL_WORDS,
                         serial,
                         DISKFLT_ATA_SERIAL_MAX);

    DbgPrint(DISKFLT_TAG "ata response: IDENTIFY serial=\"%s\" (offset 0x%lX, слово 10)\n",
             serial, (ULONG)DISKFLT_ATA_SERIAL_OFFSET);

    {
        ULONG flags = 0;

        if (Plan != NULL) {
            flags |= DISKFLT_EVENT_FLAG_PROFILE;
            if (DiskFltSpoofIdentifyBlock(identify, Plan)) {
                flags |= DISKFLT_EVENT_FLAG_SPOOFED;
            }
        }
        DiskFltEventsRecord(ioControlCode,
                            DISKFLT_ATA_CMD_IDENTIFY,
                            flags,
                            (const UCHAR *)serial,
                            DiskFltAsciiLength((const UCHAR *)serial, DISKFLT_ATA_SERIAL_MAX));
    }
}

static VOID DiskFltAtaPassThroughComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Target);

    if (NT_SUCCESS(Params->IoStatus.Status)) {
        DiskFltAtaPassThroughResponse(Request, (PDISKFLT_SPOOF_PLAN)Context);
    }

    WdfRequestCompleteWithInformation(Request,
                                      Params->IoStatus.Status,
                                      Params->IoStatus.Information);
}

// ---------------------------------------------------------------------------
// SCSI INQUIRY: VPD 0x80 (серийник) и 0x83 (дескрипторы)
//
// На SATA нет NVMe-протокола: storahci транслирует INQUIRY в ATA, но ответ
// приходит в SCSI-раскладке. Обрабатываются оба варианта запроса:
// _BUFFERED (данные в том же системном буфере) и _DIRECT (через MDL).
// ---------------------------------------------------------------------------

#define DISKFLT_SCSI_OP_INQUIRY   0x12
#define DISKFLT_SCSI_EVPD         0x01
#define DISKFLT_SCSI_PAGE_SERIAL  0x80
#define DISKFLT_SCSI_PAGE_IDS     0x83

typedef struct _DISKFLT_SCSI_DATA {
    PUCHAR Buffer;
    ULONG Length;
    UCHAR Page;
} DISKFLT_SCSI_DATA, *PDISKFLT_SCSI_DATA;

// Достаёт данные INQUIRY из запроса, если это EVPD-страница 0x80 или 0x83.
// Длина ограничена тремя пределами: page length из заголовка (в чистой
// функции), DataTransferLength и фактическим размером буфера/MDL. Для
// _BUFFERED дополнительно учитывается SenseInfoOffset: sense-область идёт
// после данных, и записать в неё нельзя.
// FALSE - запрос не наш или буфер недоступен: ответ уходит без изменений.
static BOOLEAN DiskFltScsiInquiryData(
    _In_ WDFREQUEST Request,
    _Out_ PULONG IoControlCode,
    _Out_ PDISKFLT_SCSI_DATA Data)
{
    WDF_REQUEST_PARAMETERS parameters;
    PVOID inputBuffer = NULL;
    size_t inputUsed = 0;
    ULONG code;
    const UCHAR *cdb;

    WDF_REQUEST_PARAMETERS_INIT(&parameters);
    WdfRequestGetParameters(Request, &parameters);
    if (parameters.Type != WdfRequestTypeDeviceControl) {
        return FALSE;
    }
    code = parameters.Parameters.DeviceIoControl.IoControlCode;

    if (code == IOCTL_SCSI_PASS_THROUGH) {
        const SCSI_PASS_THROUGH *spt;
        size_t span;
        size_t offset;
        ULONG available;

        if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                      sizeof(SCSI_PASS_THROUGH),
                                                      &inputBuffer,
                                                      &inputUsed)) ||
            inputBuffer == NULL) {
            return FALSE;
        }
        spt = (const SCSI_PASS_THROUGH *)inputBuffer;
        cdb = spt->Cdb;
        if (cdb[0] != DISKFLT_SCSI_OP_INQUIRY ||
            (cdb[1] & DISKFLT_SCSI_EVPD) == 0 ||
            (cdb[2] != DISKFLT_SCSI_PAGE_SERIAL && cdb[2] != DISKFLT_SCSI_PAGE_IDS)) {
            return FALSE;
        }

        // Данные не обязаны лежать сразу за структурой: смещение берётся из
        // DataBufferOffset, как и в ATA-пути.
        span = DiskFltRequestBufferSpan(Request);
        offset = (size_t)spt->DataBufferOffset;
        if (offset >= span) {
            return FALSE;
        }
        available = (ULONG)(span - offset);
        // Sense-область идёт после данных: верхняя граница - её начало.
        if (spt->SenseInfoLength != 0 && spt->SenseInfoOffset > offset) {
            ULONG senseLimit = (ULONG)(spt->SenseInfoOffset - offset);

            if (available > senseLimit) {
                available = senseLimit;
            }
        }
        if (available > spt->DataTransferLength) {
            available = spt->DataTransferLength;
        }
        if (available == 0) {
            return FALSE;
        }

        Data->Buffer = (PUCHAR)inputBuffer + offset;
        Data->Length = available;
        Data->Page = cdb[2];
    } else if (code == IOCTL_SCSI_PASS_THROUGH_DIRECT) {
        const SCSI_PASS_THROUGH_DIRECT *sptd;
        PMDL mdl;
        PVOID block;
        ULONG blockBytes;

        if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                      sizeof(SCSI_PASS_THROUGH_DIRECT),
                                                      &inputBuffer,
                                                      &inputUsed)) ||
            inputBuffer == NULL) {
            return FALSE;
        }
        sptd = (const SCSI_PASS_THROUGH_DIRECT *)inputBuffer;
        cdb = sptd->Cdb;
        if (cdb[0] != DISKFLT_SCSI_OP_INQUIRY ||
            (cdb[1] & DISKFLT_SCSI_EVPD) == 0 ||
            (cdb[2] != DISKFLT_SCSI_PAGE_SERIAL && cdb[2] != DISKFLT_SCSI_PAGE_IDS)) {
            return FALSE;
        }

        mdl = WdfRequestWdmGetIrp(Request)->MdlAddress;
        if (mdl == NULL) {
            return FALSE;
        }
        blockBytes = MmGetMdlByteCount(mdl);
        if (blockBytes == 0) {
            return FALSE;
        }
        block = MmGetSystemAddressForMdlSafe(mdl, LowPagePriority | MdlMappingNoExecute);
        if (block == NULL) {
            return FALSE;
        }
        if (blockBytes > sptd->DataTransferLength) {
            blockBytes = sptd->DataTransferLength;
        }
        // У _DIRECT SenseInfoOffset отсчитывается от DataBuffer: sense тоже
        // лежит в этом отображении, и писать поверх него нельзя.
        if (sptd->SenseInfoLength != 0 && sptd->SenseInfoOffset != 0 &&
            sptd->SenseInfoOffset < blockBytes) {
            blockBytes = sptd->SenseInfoOffset;
        }
        if (blockBytes == 0) {
            return FALSE;
        }

        Data->Buffer = (PUCHAR)block;
        Data->Length = blockBytes;
        Data->Page = cdb[2];
    } else {
        return FALSE;
    }

    *IoControlCode = code;
    return TRUE;
}

// 0x80 - серийник: применяется то же готовое значение, что и в остальных
// путях. 0x83 - только ASCII T10 vendor id, значение берётся оттуда же; в
// самой странице серийника нет, но и генерации здесь нет.
static VOID DiskFltScsiInquiryResponse(
    _In_ WDFREQUEST Request,
    _In_opt_ PDISKFLT_SPOOF_PLAN Plan)
{
    DISKFLT_SCSI_DATA data;
    ULONG ioControlCode = 0;
    ULONG flags = 0;
    UCHAR observed[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG observedLength = 0;

    if (!DiskFltScsiInquiryData(Request, &ioControlCode, &data)) {
        return;
    }

    if (Plan != NULL) {
        flags |= DISKFLT_EVENT_FLAG_PROFILE;

        if (data.Page == DISKFLT_SCSI_PAGE_SERIAL) {
            // Наблюдаемая строка нужна только для ленивого построения.
            if (data.Length > DISKFLT_VPD_HEADER) {
                observedLength = data.Length - DISKFLT_VPD_HEADER;
                if (observedLength > DISKFLT_IDENTITY_SERIAL_MAX) {
                    observedLength = DISKFLT_IDENTITY_SERIAL_MAX;
                }
                RtlCopyMemory(observed,
                              data.Buffer + DISKFLT_VPD_HEADER,
                              observedLength);
            }
            if (DiskFltEnsureSerial(Plan, observed, observedLength) &&
                DiskFltIdentityWriteVpdPage80(data.Buffer, data.Length,
                                              Plan->Serial,
                                              Plan->SerialLength)) {
                flags |= DISKFLT_EVENT_FLAG_SPOOFED;
            }
        } else if (Plan->SerialLength != 0) {
            if (DiskFltIdentitySpoofVpdPage83(data.Buffer, data.Length,
                                              Plan->Serial,
                                              Plan->SerialLength) != 0) {
                flags |= DISKFLT_EVENT_FLAG_SPOOFED;
            }
        } else {
            // Значения нет и построить его не из чего: страница уходит родной,
            // подставлять туда что попало нельзя.
            DbgPrint(DISKFLT_TAG "scsi 0x83: готового серийника нет, "
                     "T10 vendor id не меняем\n");
        }
    }

    DiskFltEventsRecord(ioControlCode, data.Page, flags, NULL, 0);
}

static VOID DiskFltScsiPassThroughComplete(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Target);

    if (NT_SUCCESS(Params->IoStatus.Status)) {
        DiskFltScsiInquiryResponse(Request, (PDISKFLT_SPOOF_PLAN)Context);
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
                              DiskFltPrepareSpoofPlan(Request, context));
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
                              DiskFltPrepareSpoofPlan(Request, context));
        break;

    case IOCTL_SCSI_PASS_THROUGH:
    case IOCTL_SCSI_PASS_THROUGH_DIRECT:
        // INQUIRY VPD 0x80/0x83: на SATA их приносит ATA-трансляция storahci.
        // Не-INQUIRY запросы completion-рутина сразу отсекает.
        DiskFltForwardRequest(context,
                              Request,
                              DiskFltScsiPassThroughComplete,
                              DiskFltPrepareSpoofPlan(Request, context));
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

// Ключ устройства - хэш PnP instance id. Номер из \Device\HarddiskN для него
// не годится: PnP нумерует диски в порядке перечисления, и одна флешка в
// порту сдвигает номера у остальных дисков - у системного диска меняется
// синтетический серийник между загрузками. У SCSI-диска instance id
// содержит путь порта: перенос накопителя в другой порт ключ меняет, а
// соседняя флешка - нет.
//
// DEVPKEY_Device_InstanceId. devpkey.h даёт только объявление (extern), в
// kernel-сборке это LNK2001, поэтому ключ определён здесь целиком; значения
// списаны из devpkey.h один в один (GUID и PID 256).
static const DEVPROPKEY DiskFltDeviceInstanceIdKey = {
    { 0x78c34fc8, 0x104a, 0x4aca,
      { 0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57 } },
    256
};

static ULONG DiskFltHashInstanceId(
    _In_ const UNICODE_STRING *InstanceId)
{
    const UCHAR *bytes = (const UCHAR *)InstanceId->Buffer;
    ULONG key = 2166136261u;   // FNV-1a: ключ сразу уходит в хэш серийника
    ULONG length = InstanceId->Length;
    ULONG i;

    for (i = 0; i < length; i++) {
        key ^= bytes[i];
        key *= 16777619u;
    }
    if (key == 0) {
        key = 1;   // 0 зарезервирован за "ключа нет"
    }
    return key;
}

// Один синхронный запрос вниз: серийник из StorageDeviceProperty. Нужен, чтобы
// все четыре пути (дескриптор, ATA, VPD 0x80 и 0x83) применяли одно готовое
// значение и ни один не зависел от порядка запросов.
// Вызывается из EvtDeviceD0Entry, а не из PrepareHardware: PrepareHardware
// идёт раньше IRP_MN_START_DEVICE нижнего FDO, стек ещё не принимает запросы,
// и запрос вниз там возвращает STATUS_INVALID_DEVICE_STATE или таймаут.
// Таймаут короткий: неудача не мешает старту, тогда значение построится
// лениво от первой увиденной строки и зафиксируется.
static VOID DiskFltLoadDeviceSerial(
    _In_ PDISKFLT_DEVICE_CONTEXT Context)
{
    STORAGE_PROPERTY_QUERY query;
    UCHAR buffer[512];
    WDF_MEMORY_DESCRIPTOR input;
    WDF_MEMORY_DESCRIPTOR output;
    WDF_REQUEST_SEND_OPTIONS options;
    size_t bytesReturned = 0;
    const STORAGE_DEVICE_DESCRIPTOR *descriptor;
    DISKFLT_PROFILE profile;
    ULONG serialOffset;
    ULONG available;
    ULONG serialLength;
    NTSTATUS status;

    DiskFltIdentitySnapshot(&profile);
    // Профиль может быть выключен: значение всё равно строится сразу.
    // Иначе первый же случайный запрос после profile on задал бы длину и
    // алфавит, и результат зависел бы от порядка. Один IOCTL на диск при
    // старте почти ничего не стоит.
    if (Context->Device == NULL) {
        return;
    }

    RtlZeroMemory(&query, sizeof(query));
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    RtlZeroMemory(buffer, sizeof(buffer));

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &query, sizeof(query));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&output, buffer, sizeof(buffer));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    // Секунда, а не пять: вызов идёт на пути загрузки устройства, и неудача
    // всё равно не блокирует старт.
    options.Timeout = WDF_REL_TIMEOUT_IN_MS(1000);

    status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Context->Device),
                                               WDF_NO_HANDLE,
                                               IOCTL_STORAGE_QUERY_PROPERTY,
                                               &input,
                                               &output,
                                               &options,
                                               &bytesReturned);
    if (!NT_SUCCESS(status) || bytesReturned < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        DbgPrint(DISKFLT_TAG "serial: StorageDeviceProperty при старте "
                 "недоступен (0x%08lX, %llu байт); построится лениво\n",
                 status, (unsigned long long)bytesReturned);
        return;
    }

    descriptor = (const STORAGE_DEVICE_DESCRIPTOR *)buffer;
    if (descriptor->Size < sizeof(*descriptor) ||
        descriptor->Size > bytesReturned) {
        DbgPrint(DISKFLT_TAG "serial: дескриптор при старте неполный "
                 "(size=%lu, %llu байт)\n",
                 (ULONG)descriptor->Size, (unsigned long long)bytesReturned);
        return;
    }
    serialOffset = descriptor->SerialNumberOffset;
    if (serialOffset < sizeof(*descriptor) || serialOffset >= descriptor->Size) {
        DbgPrint(DISKFLT_TAG "serial: SerialNumberOffset 0x%lX вне дескриптора\n",
                 serialOffset);
        return;
    }
    // Не весь остаток дескриптора, а именно строка: за NUL идут VendorId и
    // ProductId, и с длиной во весь остаток синтетика вышла бы длиннее
    // настоящей, а пути разошлись бы в обрезке.
    available = descriptor->Size - serialOffset;
    serialLength = DiskFltIdentitySerialLength(buffer + serialOffset, available);
    if (serialLength == 0) {
        DbgPrint(DISKFLT_TAG "serial: строка при старте пуста, "
                 "построится лениво\n");
        return;
    }

    if (!DiskFltStoreSerial(Context, buffer + serialOffset, serialLength,
                            profile.Seed)) {
        DbgPrint(DISKFLT_TAG "serial: строка при старте не распознана, "
                 "построится лениво\n");
        return;
    }
    DbgPrint(DISKFLT_TAG "serial: построен при старте, длина %lu\n",
             (ULONG)Context->SerialLength);
}

static NTSTATUS DiskFltEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PDISKFLT_DEVICE_CONTEXT context = DiskFltGetDeviceContext(Device);
    WDF_DEVICE_PROPERTY_DATA property;
    WDFMEMORY memory = NULL;
    DEVPROPTYPE type = 0;
    UNICODE_STRING instance;
    PVOID buffer;
    size_t bufferLength = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    // Один вызов вместо двух: размер и данные отдаёт сама WDF, а ключ
    // свойства берётся из devpkey.h. Устройство, а не PDO: для фильтра это
    // тот же devnode, но без ручного WdfDeviceWdmGetPhysicalDevice.
    WDF_DEVICE_PROPERTY_DATA_INIT(&property, &DiskFltDeviceInstanceIdKey);
    status = WdfDeviceAllocAndQueryPropertyEx(Device,
                                              &property,
                                              NonPagedPoolNx,
                                              WDF_NO_OBJECT_ATTRIBUTES,
                                              &memory,
                                              &type);
    if (NT_SUCCESS(status) && memory != NULL && type == DEVPROP_TYPE_STRING) {
        buffer = WdfMemoryGetBuffer(memory, &bufferLength);
        if (buffer != NULL &&
            bufferLength > sizeof(WCHAR) &&
            bufferLength <= 0xFFFF &&
            (bufferLength % sizeof(WCHAR)) == 0) {
            // Строка приходит с завершающим нулём: в хэш идёт только текст.
            instance.Buffer = buffer;
            instance.Length = (USHORT)(bufferLength - sizeof(WCHAR));
            instance.MaximumLength = (USHORT)bufferLength;
            context->DeviceKey = DiskFltHashInstanceId(&instance);
            DbgPrint(DISKFLT_TAG "device key: %wZ -> 0x%08lX\n",
                     &instance, context->DeviceKey);
            WdfObjectDelete(memory);
            return STATUS_SUCCESS;
        }
    }

    // Ключа нет: синтетический серийник будет выведен из наблюдаемой строки,
    // и согласованность путей уже не гарантируется.
    context->DeviceKey = 0;
    DbgPrint(DISKFLT_TAG "device key: instance id недоступен "
             "(0x%08lX), ключом станет наблюдаемая строка\n", status);
    if (memory != NULL) {
        WdfObjectDelete(memory);
    }
    return STATUS_SUCCESS;
}

// EvtDeviceD0Entry - первый момент, когда стек диска уже поднят: нижний FDO
// получил IRP_MN_START_DEVICE, и синхронный запрос вниз не упадёт с
// STATUS_INVALID_DEVICE_STATE. IRQL здесь PASSIVE_LEVEL.
// Запрос best-effort: неудача не мешает старту, значение построится лениво.
static NTSTATUS DiskFltEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PDISKFLT_DEVICE_CONTEXT context = DiskFltGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    // Уже построенное значение не трогаем: D0Entry приходит на каждый возврат
    // из сна, а запрос вниз там не нужен ни разу после первого.
    if (InterlockedCompareExchange(&context->SerialLength, 0, 0) == 0) {
        DiskFltLoadDeviceSerial(context);
    }
    return STATUS_SUCCESS;
}

NTSTATUS DiskFltEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDFDEVICE device = NULL;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    PDISKFLT_DEVICE_CONTEXT context;

    UNREFERENCED_PARAMETER(Driver);

    // Фильтру нельзя создавать своё имя устройства: он живёт в чужом стеке.
    WdfFdoInitSetFilter(DeviceInit);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = DiskFltEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceD0Entry = DiskFltEvtDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DISKFLT_DEVICE_CONTEXT);
    attributes.EvtCleanupCallback = DiskFltEvtDeviceCleanup;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_TAG "WdfDeviceCreate failed: 0x%08lX\n", status);
        return status;
    }

    context = DiskFltGetDeviceContext(device);
    context->Device = device;
    // До PrepareHardware ключа нет: серийник считается по наблюдаемой строке.
    context->DeviceKey = 0;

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
