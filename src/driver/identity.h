// ---------------------------------------------------------------------------
// identity.h - контракт виртуализации идентификаторов накопителя.
//
// Заголовок нейтрален к режиму: драйвер включает его после ntddk.h и wdf.h,
// консольный клиент - после windows.h и winioctl.h. Поэтому здесь только
// числа, IOCTL-коды, GUID интерфейса и раскладка профиля: ни одного типа
// фреймворка, чтобы структуру можно было без пересборки отдать по
// METHOD_BUFFERED в обе стороны.
// ---------------------------------------------------------------------------

#pragma once

// Серийник ATA живёт в словах 10..19 блока IDENTIFY, то есть ровно 20 байт.
// Тот же предел держим и для синтетического значения: строка в
// STORAGE_DEVICE_DESCRIPTOR длиннее 20 символов всё равно выглядела бы
// подозрительно для потребителя.
#define DISKFLT_IDENTITY_SERIAL_MAX   20

// Короче четырёх символов - это уже не серийник: такой ответ не трогаем,
// иначе можно испортить служебную строку, которая серийником не является.
#define DISKFLT_IDENTITY_SERIAL_MIN   4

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

// Канал управления: единственный control-device драйвера.
#define IOCTL_DISKFLT_QUERY_STATS \
    CTL_CODE(FILE_DEVICE_DISK, 0x0801, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_DISKFLT_SET_PROFILE \
    CTL_CODE(FILE_DEVICE_DISK, 0x0802, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_DISKFLT_CLEAR_PROFILE \
    CTL_CODE(FILE_DEVICE_DISK, 0x0803, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_DISKFLT_QUERY_PROFILE \
    CTL_CODE(FILE_DEVICE_DISK, 0x0804, METHOD_BUFFERED, FILE_READ_DATA)

// GUID интерфейса канала: {6C1F4A82-3D77-4E1B-9C5A-2E8B7F0D4A13}. Значение
// задано макросом, чтобы драйвер и клиент не разошлись при правке.
#define DISKFLT_INTERFACE_GUID \
    { 0x6C1F4A82, 0x3D77, 0x4E1B, { 0x9C, 0x5A, 0x2E, 0x8B, 0x7F, 0x0D, 0x4A, 0x13 } }

// identity.c: профиль и вывод синтетического серийника.
VOID DiskFltIdentityInitialize(VOID);

VOID DiskFltIdentitySnapshot(
    _Out_ PDISKFLT_PROFILE Profile);

NTSTATUS DiskFltIdentitySetProfile(
    _In_ const DISKFLT_PROFILE *Profile);

VOID DiskFltIdentityClearProfile(VOID);

BOOLEAN DiskFltIdentityBuildSerial(
    _In_reads_(RealLength) const UCHAR *Real,
    _In_ ULONG RealLength,
    _In_ ULONG Seed,
    _Out_writes_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *Serial,
    _Out_ PULONG SerialLength);
