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

// Цепочка STORAGE_IDENTIFIER внутри STORAGE_DEVICE_ID_DESCRIPTOR (ntddstor.h).
// Раскладка продублирована числами, чтобы правила обхода проверялись тестами
// без WDK: CodeSet(4), Type(4), IdentifierSize(2), NextOffset(2),
// Association(4), затем Identifier[IdentifierSize]. NextOffset считается от
// начала текущей структуры, 0 - конец цепочки.
#define DISKFLT_IDS_DESC_HEADER   12   // Version, Size, NumberIdentifiers
#define DISKFLT_IDS_IDENT_HEADER  16
#define DISKFLT_IDS_MAX_STEPS     32

// CodeSet = ASCII, DesignatorType = T10 vendor ID (StorageIdTypeVendorId).
// Имён из ntddstor.h здесь нет намеренно: StorageIdTypeNAA - это #define на
// StorageIdTypeFCPHName, и в одном switch они дают duplicate case.
#define DISKFLT_IDS_CODE_SET_ASCII   1
#define DISKFLT_IDS_TYPE_VENDOR_ID   1

// T10 vendor ID: 8 байт вендора, добитые пробелами, и 16 байт
// идентификатора. Первые 8 не меняются никогда.
#define DISKFLT_T10_VENDOR_BYTES     8
// Симметричный порог к T10_VENDOR_BYTES: хвост короче 4 байт не патчится,
// иначе на коротком идентификаторе замены почти не осталось бы.
#define DISKFLT_T10_TAIL_MIN         4

// TRUE, если цепочка, начатая по Offset от начала ответа Length, целиком
// лежит в границах дескриптора, не зациклена и ни у одного идентификатора
// IdentifierSize не равен нулю. FALSE - ответ DUID не трогаем.
BOOLEAN DiskFltIdentityValidateIdChain(
    _In_reads_(Length) const UCHAR *Buffer,
    _In_ ULONG Length,
    _In_ ULONG Offset);

// Заменяет хвост ASCII T10 vendor id (StorageIdTypeVendorId) в цепочке,
// начатой по Offset: 8 байт вендора остаются, остаток идентификатора
// заполняется Value (длиннее - усекается по месту, короче - добивается
// пробелами, длина IdentifierSize не меняется). Двоичные EUI64/NAA не
// трогаются: случайные байты в NAA без совпадения с OUI хуже родных.
// Возвращает число изменённых идентификаторов; 0 - цепочка битая или
// подходящего идентификатора нет, буфер в этом случае не тронут.
ULONG DiskFltIdentityApplyVendorIdTail(
    _Inout_updates_(Length) UCHAR *Buffer,
    _In_ ULONG Length,
    _In_ ULONG Offset,
    _In_reads_(ValueLength) const UCHAR *Value,
    _In_ ULONG ValueLength);

// Выводит синтетический серийник из ключа устройства и соли профиля.
// Наблюдаемая строка задаёт длину, алфавит и сохраняемое начало: один и тот
// же диск даёт одно значение на всех путях доступа, даже если стек отдаёт на
// них разные варианты настоящего серийника.
//
// Сохраняемое начало (fixed):
//   - все символы 0-9A-F  - первые 6 (OUI: Kingston 50026B...) и алфавит hex;
//   - только цифры        - алфавит 0-9, начало не фиксируется;
//   - только буквы        - алфавит A-Z;
//   - смешанный не-hex    - алфавит 0-9A-Z;
//   - буквенный прогон 1-2 в начале (Seagate W9AKLYK8) сохраняется, если
//     после него остаётся не меньше DISKFLT_IDENTITY_SERIAL_MIN символов.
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

// VPD-страницы SCSI INQUIRY (page 0x80 и 0x83). Заголовок страницы - 4 байта:
// peripheral type, page code, reserved, page length. На SATA страницы
// приходят через ATA-трансляцию storahci, раскладка та же, что у настоящего
// SCSI-накопителя.
#define DISKFLT_VPD_HEADER          4
#define DISKFLT_VPD_CODE_SET_ASCII  1   // Code Set: 1 = ASCII, 2 = binary
#define DISKFLT_VPD_TYPE_T10_ID     1   // Designator type: T10 vendor ID

// Пишет в VPD 0x80 уже готовое значение: строка после заголовка заменяется
// серийником (хвост добивается пробелами, длинное значение режется по месту),
// байт page length не меняется. FALSE - это не 0x80, страница короче
// заголовка или готового значения нет. Генерации здесь нет: значение строится
// один раз на устройство.
BOOLEAN DiskFltIdentityWriteVpdPage80(
    _Inout_updates_(Length) UCHAR *Page,
    _In_ ULONG Length,
    _In_reads_(SerialLength) const UCHAR *Serial,
    _In_ ULONG SerialLength);

// Патчит T10 vendor id в VPD 0x83. Дескрипторы: CodeSet(1), Type(1),
// Reserved(1), DesignatorSize(1), payload. Вендор (8 байт) остаётся, хвост
// от DISKFLT_T10_TAIL_MIN байт заменяется Value; бинарные EUI64/NAA не
// трогаются. Битая цепочка - 0 и ни одного изменённого байта.
// Возвращает число исправленных дескрипторов.
ULONG DiskFltIdentitySpoofVpdPage83(
    _Inout_updates_(Length) UCHAR *Page,
    _In_ ULONG Length,
    _In_reads_(ValueLength) const UCHAR *Value,
    _In_ ULONG ValueLength);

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

// Длина строки внутри ответа: до первого NUL в границах Available.
// В дескрипторе за NUL сразу идут VendorId и ProductId, поэтому остаток
// дескриптора брать как строку нельзя: получится длина во весь дескриптор.
ULONG DiskFltIdentitySerialLength(
    _In_reads_(Available) const UCHAR *Data,
    _In_ ULONG Available);
