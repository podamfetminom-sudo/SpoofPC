// ---------------------------------------------------------------------------
// identity.h - контракт виртуализации идентификаторов накопителя.
//
// Заголовок нейтрален к режиму: драйвер включает его после ntddk.h и wdf.h,
// консольный клиент - после windows.h и winioctl.h. Здесь IOCTL-коды, GUID
// интерфейса и раскладка профиля; чистые функции формата вынесены в
// identity_format.h и собираются ещё и тестами.
// ---------------------------------------------------------------------------

#pragma once

#include "identity_format.h"

// Флаги профиля.
#define DISKFLT_PROFILE_FLAG_ACTIVE   0x00000001
#define DISKFLT_PROFILE_FLAGS_ALL     DISKFLT_PROFILE_FLAG_ACTIVE

// Профиль один на машину и передаётся целиком одним буфером. Size - это
// версия раскладки: клиент и драйвер обязаны видеть одно и то же значение,
// иначе запрос отклоняется, а не читается наугад.
typedef struct _DISKFLT_PROFILE {
    ULONG Size;
    ULONG Flags;
    ULONG Seed;   // соль: с ней тот же диск даёт другой синтетический серийник
} DISKFLT_PROFILE, *PDISKFLT_PROFILE;

// Счётчики обработанных запросов по всем дискам.
typedef struct _DISKFLT_STATS {
    ULONG StorageQuery;
    ULONG AtaPassThrough;
    ULONG Other;
} DISKFLT_STATS, *PDISKFLT_STATS;

// Кольцевой буфер событий (events.c): 512 записей в статической памяти, без
// выделений. На живой машине это единственный способ увидеть, что именно
// читают потребители выше по стеку и что драйвер подменил: без него стадии
// 4-5 отлаживаются вслепую. Запись перезаписывает самую старую.
#define DISKFLT_EVENT_CAPACITY    512
// Жёсткий максимум записей в одном ответе: один запрос не должен вытягивать
// все 512 даже если буфер клиента большой.
#define DISKFLT_EVENT_BATCH_MAX   64
#define DISKFLT_EVENT_SERIAL_MAX  20

#define DISKFLT_EVENT_FLAG_PROFILE   0x00000001  // профиль был активен
#define DISKFLT_EVENT_FLAG_SPOOFED   0x00000002  // ответ изменён

// PropertyId для ATA-пути и прочих не-свойств: 0xFFFFFFFF.
typedef struct _DISKFLT_EVENT {
    ULONG Sequence;                             // 1, 2, 3... порядок записи
    ULONG IoControlCode;
    ULONG PropertyId;                           // Storage_* или 0xFFFFFFFF
    ULONG Flags;                                // DISKFLT_EVENT_FLAG_*
    UCHAR Serial[DISKFLT_EVENT_SERIAL_MAX];     // наблюдаемая строка (ASCII)
} DISKFLT_EVENT, *PDISKFLT_EVENT;

// Заголовок ответа QUERY_EVENTS; за ним идут Returned записей подряд (от
// старых к новым), но не больше, чем влезло в буфер вызывающего.
typedef struct _DISKFLT_EVENTS_HEADER {
    ULONG Capacity;
    ULONG Recorded;   // всего записано с момента загрузки или очистки
    ULONG Dropped;    // сколько записей вытеснено переполнением
    ULONG Returned;
} DISKFLT_EVENTS_HEADER, *PDISKFLT_EVENTS_HEADER;

// Версия сборки драйвера. Нужна, чтобы после pnputil и перезагрузки отличить
// загруженный билд от предыдущего: файл .sys в системе могут заменить, а старый
// образ до перезагрузки остаётся в памяти.
// Время ставится вручную при каждом коммите, который меняет драйвер: две
// сборки за день иначе неразличимы. __DATE__/__TIME__ не используются, чтобы
// сборка оставалась воспроизводимой.
#define DISKFLT_BUILD_DATE   "2026-12-09"
#define DISKFLT_BUILD_TIME   "13:03"
#define DISKFLT_BUILD_STRING DISKFLT_BUILD_DATE " " DISKFLT_BUILD_TIME
#define DISKFLT_VERSION_MAX  32

typedef struct _DISKFLT_VERSION {
    ULONG Size;
    ULONG BuildLength;
    char Build[DISKFLT_VERSION_MAX];   // "2026-12-09 00:00", без завершающего 0
} DISKFLT_VERSION, *PDISKFLT_VERSION;

#define DISKFLT_EVENT_PROPERTY_NONE 0xFFFFFFFF

// Канал управления: единственный control-device драйвера.
#define IOCTL_DISKFLT_QUERY_STATS \
    CTL_CODE(FILE_DEVICE_DISK, 0x0801, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_DISKFLT_SET_PROFILE \
    CTL_CODE(FILE_DEVICE_DISK, 0x0802, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_DISKFLT_CLEAR_PROFILE \
    CTL_CODE(FILE_DEVICE_DISK, 0x0803, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_DISKFLT_QUERY_PROFILE \
    CTL_CODE(FILE_DEVICE_DISK, 0x0804, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_DISKFLT_QUERY_EVENTS \
    CTL_CODE(FILE_DEVICE_DISK, 0x0805, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_DISKFLT_CLEAR_EVENTS \
    CTL_CODE(FILE_DEVICE_DISK, 0x0806, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_DISKFLT_QUERY_VERSION \
    CTL_CODE(FILE_DEVICE_DISK, 0x0807, METHOD_BUFFERED, FILE_READ_DATA)

// GUID интерфейса канала: {6C1F4A82-3D77-4E1B-9C5A-2E8B7F0D4A13}. Значение
// задано макросом, чтобы драйвер и клиент не разошлись при правке.
#define DISKFLT_INTERFACE_GUID \
    { 0x6C1F4A82, 0x3D77, 0x4E1B, { 0x9C, 0x5A, 0x2E, 0x8B, 0x7F, 0x0D, 0x4A, 0x13 } }

// identity.c: состояние профиля и его хранение в реестре.
//
// Прототипы нужны только драйверу: в user mode нет ни NTSTATUS, ни
// UNICODE_STRING, а клиенту (profile.c) из этого заголовка нужны лишь коды
// IOCTL и раскладка профиля.
#if defined(_KERNEL_MODE) || defined(DISKFLT_KERNEL)

// Initialize и Load вызываются только из DriverEntry на PASSIVE_LEVEL.
// RegistryPath - ключ сервиса; параметры лежат в подразделе Parameters.
VOID DiskFltIdentityInitialize(
    _In_opt_ PUNICODE_STRING RegistryPath);

VOID DiskFltIdentityLoad(VOID);

// Сохраняет профиль в реестр. На IRQL выше PASSIVE_LEVEL ничего не делает:
// Zw*-вызовы требуют пассивного уровня, а подмена важнее сохранения.
VOID DiskFltIdentityPersist(VOID);

VOID DiskFltIdentitySnapshot(
    _Out_ PDISKFLT_PROFILE Profile);

NTSTATUS DiskFltIdentitySetProfile(
    _In_ const DISKFLT_PROFILE *Profile);

VOID DiskFltIdentityClearProfile(VOID);

#endif  // _KERNEL_MODE || DISKFLT_KERNEL
