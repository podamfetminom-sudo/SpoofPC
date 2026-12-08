// ---------------------------------------------------------------------------
// identity_format.h - чистая часть виртуализации серийника.
//
// Модуль не знает ни о WDF, ни об IRQL: только числа и операции над буфером.
// Поэтому его собирает и драйвер, и SpoofCoreTests, и весь риск (хэш, выбор
// алфавита, байтовый порядок ATA, контрольная сумма) проверяется без загрузки
// драйвера и без реального диска.
//
// Типы UCHAR/ULONG/BOOLEAN должны быть уже определены: в драйвере это
// ntddk.h, в тестах - windows.h.
// ---------------------------------------------------------------------------

#pragma once

// Длина синтетического серийника равна длине тримленного настоящего: подмена
// всегда влезает в то место, которое настоящая строка уже занимает.
#define DISKFLT_IDENTITY_SERIAL_MAX   20
#define DISKFLT_IDENTITY_SERIAL_MIN   4

// Блок IDENTIFY DEVICE: серийник - слова 10..19, слово 255 - integrity word.
#define DISKFLT_ATA_IDENTIFY_SIZE       512
#define DISKFLT_ATA_SERIAL_OFFSET       0x14
#define DISKFLT_ATA_SERIAL_WORDS        10
#define DISKFLT_ATA_SERIAL_MAX          20
#define DISKFLT_ATA_CHECKSUM_OFFSET     510

// Выводит синтетический серийник из ключа устройства и соли профиля.
// Наблюдаемая строка задаёт только длину и алфавит: один и тот же диск даёт
// одно значение на всех путях доступа, даже если стек отдаёт на них разные
// варианты настоящего серийника.
//
// DeviceKey == 0 означает, что ключ устройства получить не удалось: тогда в
// хэш идёт наблюдаемая строка (согласованность путей при этом не гарантируется).
BOOLEAN DiskFltIdentityBuildSerial(
    _In_ ULONG DeviceKey,
    _In_ ULONG Seed,
    _In_reads_(ObservedLength) const UCHAR *Observed,
    _In_ ULONG ObservedLength,
    _Out_writes_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *Serial,
    _Out_ PULONG SerialLength);

// Заменяет строку серийника в поле дескриптора. Serial - буфер не меньше
// DISKFLT_IDENTITY_SERIAL_MAX для копии записанного значения.
// FALSE: нет завершающего нуля, строка пуста или не похожа на серийник.
BOOLEAN DiskFltIdentityApplySerialField(
    _Inout_updates_(FieldSpace) UCHAR *Field,
    _In_ ULONG FieldSpace,
    _In_ ULONG DeviceKey,
    _In_ ULONG Seed,
    _Out_writes_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *Serial,
    _Out_ PULONG SerialLength);

VOID DiskFltIdentityAtaReadSerial(
    _In_reads_(DISKFLT_ATA_IDENTIFY_SIZE) const UCHAR *Block,
    _Out_writes_(DISKFLT_ATA_SERIAL_MAX) UCHAR *Serial);

VOID DiskFltIdentityAtaWriteSerial(
    _Inout_updates_(DISKFLT_ATA_IDENTIFY_SIZE) UCHAR *Block,
    _In_reads_(Length) const UCHAR *Serial,
    _In_ ULONG Length);

// Пересчитывает integrity word блока IDENTIFY (см. identity_format.c).
VOID DiskFltIdentityAtaUpdateChecksum(
    _Inout_updates_(DISKFLT_ATA_IDENTIFY_SIZE) UCHAR *Block);
