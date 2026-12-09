// ---------------------------------------------------------------------------
// main.c - проверки чистого модуля identity_format.c (проект SpoofCoreTests).
//
// Проект собирает тот же identity_format.c, что и драйвер, поэтому всё, что
// здесь проверено, работает и в .sys: правило байтовой контрольной суммы,
// сохранение сигнатуры старшего байта, алфавит из настоящей строки, ключ
// устройства и согласованность ATA/дескриптор.
//
// Запуск: SpoofCoreTests.exe, код возврата 0 - все проверки прошли.
// ---------------------------------------------------------------------------

#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "../driver/identity_format.h"

static int Failures;

static void Check(BOOLEAN Condition, const char *What)
{
    if (Condition) {
        printf("ok:   %s\n", What);
    } else {
        printf("FAIL: %s\n", What);
        Failures++;
    }
}

// 8-битная сумма байт 0..Count-1: blockchain integrity word требует, чтобы
// сумма байт 0..510 блока была равна нулю по модулю 256.
static UCHAR ByteSum(const UCHAR *Block, ULONG Count)
{
    UCHAR sum = 0;
    ULONG i;

    for (i = 0; i < Count; i++) {
        sum = (UCHAR)(sum + Block[i]);
    }
    return sum;
}

static void FillBlock(UCHAR *Block, const char *Serial, UCHAR Signature)
{
    ULONG i;

    for (i = 0; i < DISKFLT_ATA_IDENTIFY_SIZE; i++) {
        Block[i] = (UCHAR)(i * 37 + 11);
    }
    Block[0] = 0x40;   // ATA-8 IDENTIFY DEVICE
    Block[1] = 0x00;

    DiskFltIdentityAtaWriteSerial(Block, (const UCHAR *)Serial, (ULONG)strlen(Serial));

    // Слово 255 до пересчёта: младший байт заведомо неверный, старший -
    // сигнатура, которую драйвер не имеет права менять.
    Block[DISKFLT_ATA_CHECKSUM_OFFSET] = 0x5A;
    Block[DISKFLT_ATA_CHECKSUM_OFFSET + 1] = Signature;
}

// Ответ дескриптора: серийник, NUL, затем VendorId и ProductId. Длина «до конца
// дескриптора» дала бы 20 вместо 8, и пути разошлись бы в обрезке.
static void TestSerialLength(void)
{
    static const UCHAR descriptor[] = "W9AKLYK8\0" "ATA     ST1000DM010-2EP102\0";
    UCHAR fromDescriptor[DISKFLT_IDENTITY_SERIAL_MAX];
    UCHAR fromString[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG descriptorLength = 0;
    ULONG stringLength = 0;
    ULONG measured;

    printf("\n== длина строки в ответе ==\n");

    measured = DiskFltIdentitySerialLength(descriptor,
                                           (ULONG)sizeof(descriptor) - 1);
    Check(measured == 8,
          "серийник режется до первого NUL, а не до конца дескриптора");

    Check(DiskFltIdentityBuildSerial(0x2222, 0, descriptor, measured,
                                     fromDescriptor, &descriptorLength) &&
          DiskFltIdentityBuildSerial(0x2222, 0, (const UCHAR *)"W9AKLYK8", 8,
                                     fromString, &stringLength) &&
          descriptorLength == 8 && stringLength == 8 &&
          memcmp(fromDescriptor, fromString, 8) == 0,
          "хвост дескриптора не попадает в значение");

    Check(DiskFltIdentitySerialLength((const UCHAR *)"ABC", 3) == 3,
          "без NUL длина ограничена доступным");
    Check(DiskFltIdentitySerialLength((const UCHAR *)"A\0B", 3) == 1,
          "NUL посреди буфера обрывает строку");

    // Ответ без NUL на длину больше максимума: длина упирается в потолок, а
    // не отдаёт весь буфер. Иначе синтетика вышла бы длиннее, чем влезает в
    // буфер значения, и пути разошлись бы в обрезке.
    {
        UCHAR longText[40];

        memset(longText, 'A', sizeof(longText));
        Check(DiskFltIdentitySerialLength(longText, sizeof(longText)) ==
              DISKFLT_IDENTITY_SERIAL_MAX,
              "длинный буфер без NUL обрезан по максимуму");

        memset(longText, 'A', sizeof(longText));
        longText[30] = 0;
        Check(DiskFltIdentitySerialLength(longText, sizeof(longText)) ==
              DISKFLT_IDENTITY_SERIAL_MAX,
              "NUL дальше максимума не растягивает длину");
    }
}

static void TestChecksum(void)
{
    UCHAR block[DISKFLT_ATA_IDENTIFY_SIZE];

    printf("\n== integrity word ==\n");

    FillBlock(block, "WD-WCC4E1234567", 0xA5);
    DiskFltIdentityAtaUpdateChecksum(block);
    Check(ByteSum(block, DISKFLT_ATA_CHECKSUM_OFFSET + 1) == 0,
          "сумма байт 0..510 равна нулю");
    Check(block[DISKFLT_ATA_CHECKSUM_OFFSET + 1] == 0xA5,
          "старший байт сигнатуры 0xA5 сохранён");

    FillBlock(block, "WD-WCC4E1234567", 0x00);
    DiskFltIdentityAtaUpdateChecksum(block);
    Check(ByteSum(block, DISKFLT_ATA_CHECKSUM_OFFSET + 1) == 0,
          "сумма равна нулю при сигнатуре 0x00");
    Check(block[DISKFLT_ATA_CHECKSUM_OFFSET + 1] == 0x00,
          "старший байт 0x00 сохранён");

    FillBlock(block, "WD-WCC4E1234567", 0x00);
    block[DISKFLT_ATA_CHECKSUM_OFFSET] = 0;
    block[DISKFLT_ATA_CHECKSUM_OFFSET + 1] = 0;
    DiskFltIdentityAtaUpdateChecksum(block);
    Check(block[DISKFLT_ATA_CHECKSUM_OFFSET] == 0 &&
          block[DISKFLT_ATA_CHECKSUM_OFFSET + 1] == 0,
          "нулевое слово 255 не выдумывает контрольную сумму");
}

// Смешанный серийник: каждый символ из 0-9A-Z и хотя бы одна цифра. Второе -
// не статистика, а фиксированный вектор: при этих ключе и соли результат
// детерминирован, и чисто буквенная строка означала бы, что цифры из алфавита
// выпали (ровно дефект правила "есть буквы - только A-Z").
static void CheckMixedAlphabet(ULONG Key, ULONG Seed, const char *Observed,
                               const char *Name)
{
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG length = 0;
    ULONG i;
    BOOLEAN alnum = TRUE;
    BOOLEAN hasDigit = FALSE;
    char what[160];

    if (!DiskFltIdentityBuildSerial(Key, Seed, (const UCHAR *)Observed,
                                    (ULONG)strlen(Observed), serial, &length)) {
        (void)snprintf(what, sizeof(what), "%s: серийник не построен", Name);
        Check(FALSE, what);
        return;
    }
    for (i = 0; i < length; i++) {
        if (!((serial[i] >= '0' && serial[i] <= '9') ||
              (serial[i] >= 'A' && serial[i] <= 'Z'))) {
            alnum = FALSE;
        }
        if (serial[i] >= '0' && serial[i] <= '9') {
            hasDigit = TRUE;
        }
    }
    (void)snprintf(what, sizeof(what), "%s: символы из 0-9A-Z", Name);
    Check(alnum && length == strlen(Observed), what);
    (void)snprintf(what, sizeof(what), "%s: в алфавите есть цифры", Name);
    Check(hasDigit, what);
}

static void TestSerial(void)
{
    UCHAR serialA[DISKFLT_IDENTITY_SERIAL_MAX];
    UCHAR serialB[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG lengthA = 0;
    ULONG lengthB = 0;
    const char *wd = "WD-WCC4E1234567";
    const char *digits = "123456789012345";
    const char *letters = "WDAABBCCXDDEE";
    UCHAR padded[DISKFLT_ATA_SERIAL_MAX];
    ULONG i;
    BOOLEAN allDigits = TRUE;
    BOOLEAN allLetters = TRUE;

    printf("\n== синтетический серийник ==\n");

    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)wd,
                                     (ULONG)strlen(wd), serialA, &lengthA),
          "серийник строится");
    Check(lengthA == strlen(wd), "длина равна длине настоящего");

    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)wd,
                                     (ULONG)strlen(wd), serialB, &lengthB) &&
          lengthB == lengthA && memcmp(serialA, serialB, lengthA) == 0,
          "ключ и соль дают то же значение");

    Check(DiskFltIdentityBuildSerial(0x1111, 0x2000, (const UCHAR *)wd,
                                     (ULONG)strlen(wd), serialB, &lengthB) &&
          lengthB == lengthA && memcmp(serialA, serialB, lengthA) != 0,
          "другая соль - другой серийник");

    // Клоны с одинаковым настоящим серийником, но разными ключами устройства.
    Check(DiskFltIdentityBuildSerial(0x2222, 0, (const UCHAR *)wd,
                                     (ULONG)strlen(wd), serialB, &lengthB) &&
          lengthB == lengthA && memcmp(serialA, serialB, lengthA) != 0,
          "одна строка и разные ключи дают разные серийники");

    // Алфавит собирается из классов, присутствующих в настоящей строке:
    // цифровой остаётся цифровым, буквенный - буквенным, смешанный - смешанным.
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)digits,
                                     (ULONG)strlen(digits), serialA, &lengthA),
          "цифровой серийник строится");
    for (i = 0; i < lengthA; i++) {
        if (serialA[i] < '0' || serialA[i] > '9') {
            allDigits = FALSE;
        }
    }
    Check(allDigits, "цифровой серийник остался цифровым");

    // Только буквы, без цифр: алфавит A-Z целиком, включая I, L, O, U.
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)letters,
                                     (ULONG)strlen(letters), serialA, &lengthA),
          "буквенный серийник строится");
    for (i = 0; i < lengthA; i++) {
        if (serialA[i] < 'A' || serialA[i] > 'Z') {
            allLetters = FALSE;
        }
    }
    Check(allLetters, "буквенный серийник остался в верхнем A-Z");

    // Смешанные серийники - самые частые в накопителях.
    CheckMixedAlphabet(0x1111, 0, "WCC4N1234567", "WD WCC4N1234567");
    CheckMixedAlphabet(0x1111, 0, "ZR1ABCDE", "Seagate ZR1ABCDE");

    // Длина берётся из тримленной строки: ATA добивает поле пробелами.
    memset(padded, 0x20, sizeof(padded));
    memcpy(padded, "ABC123", 6);
    Check(DiskFltIdentityBuildSerial(0x1111, 0, padded, DISKFLT_ATA_SERIAL_MAX,
                                     serialA, &lengthA) && lengthA == 6,
          "пробелы ATA не удлиняют серийник");
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"ABC123", 6,
                                     serialB, &lengthB) &&
          lengthB == lengthA && memcmp(serialA, serialB, lengthA) == 0,
          "поле ATA и голая строка дают одно значение");

    Check(!DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"AB", 2,
                                      serialA, &lengthA),
          "слишком короткая строка не подменяется");
    Check(!DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"AB\x01" "CD", 5,
                                      serialA, &lengthA),
          "не печатный ASCII не подменяется");
}

static void PutUlong(UCHAR *Data, ULONG Value)
{
    Data[0] = (UCHAR)(Value & 0xFF);
    Data[1] = (UCHAR)((Value >> 8) & 0xFF);
    Data[2] = (UCHAR)((Value >> 16) & 0xFF);
    Data[3] = (UCHAR)((Value >> 24) & 0xFF);
}

static void PutUshort(UCHAR *Data, ULONG Value)
{
    Data[0] = (UCHAR)(Value & 0xFF);
    Data[1] = (UCHAR)((Value >> 8) & 0xFF);
}

// STORAGE_DEVICE_ID_DESCRIPTOR с двумя идентификаторами: ASCII VendorId (8
// байт) и бинарный EUI64 (4 байта). Серийника диска в цепочке нет и быть не
// может: DUID собирает её из page 0x83, поэтому проверяется только обход.
static ULONG BuildIdDescriptor(UCHAR *Buffer, ULONG Offset)
{
    ULONG first = Offset + DISKFLT_IDS_DESC_HEADER;
    ULONG second = first + DISKFLT_IDS_IDENT_HEADER + 8;
    ULONG end = second + DISKFLT_IDS_IDENT_HEADER + 4;

    memset(Buffer, 0, 512);
    PutUlong(Buffer + Offset, 1);                   // Version
    PutUlong(Buffer + Offset + 4, end - Offset);    // Size
    PutUlong(Buffer + Offset + 8, 2);               // NumberIdentifiers

    PutUlong(Buffer + first, 2);                    // CodeSet = Ascii
    PutUlong(Buffer + first + 4, 1);                // Type = VendorId
    PutUshort(Buffer + first + 8, 8);               // IdentifierSize
    PutUshort(Buffer + first + 10, DISKFLT_IDS_IDENT_HEADER + 8);   // NextOffset
    memcpy(Buffer + first + DISKFLT_IDS_IDENT_HEADER, "ATA     ", 8);

    PutUlong(Buffer + second, 1);                   // CodeSet = Binary
    PutUlong(Buffer + second + 4, 2);               // Type = EUI64
    PutUshort(Buffer + second + 8, 4);              // IdentifierSize
    PutUshort(Buffer + second + 10, 0);             // конец цепочки
    return end;
}

static void TestUniqueIdChain(void)
{
    UCHAR buffer[1024];
    ULONG offset = 20;
    ULONG end;
    ULONG current;
    ULONG i;

    printf("\n== цепочка идентификаторов DUID ==\n");

    end = BuildIdDescriptor(buffer, offset);
    Check(DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "VendorId + EUI64: цепочка сходится, конец по NextOffset == 0");
    Check(DiskFltIdentityValidateIdChain(buffer, end, offset),
          "граница ответа ровно по Size дескриптора");
    Check(!DiskFltIdentityValidateIdChain(buffer, end - 1, offset),
          "дескриптор вылезает за Information - отказ");

    (void)BuildIdDescriptor(buffer, offset);
    PutUshort(buffer + offset + DISKFLT_IDS_DESC_HEADER + 10, 0xFFF0);
    Check(!DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "NextOffset за границей дескриптора - отказ");

    (void)BuildIdDescriptor(buffer, offset);
    PutUshort(buffer + offset + DISKFLT_IDS_DESC_HEADER + 8, 0);
    Check(!DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "IdentifierSize == 0 - отказ");

    (void)BuildIdDescriptor(buffer, offset);
    PutUshort(buffer + offset + DISKFLT_IDS_DESC_HEADER + 8, 0x4000);
    Check(!DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "IdentifierSize больше дескриптора - отказ");

    (void)BuildIdDescriptor(buffer, offset);
    PutUlong(buffer + offset + 4, 8);
    Check(!DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "Size меньше заголовка дескриптора - отказ");

    // Цепочка на 33 идентификатора длиннее потолка обхода.
    memset(buffer, 0, sizeof(buffer));
    PutUlong(buffer + offset, 1);
    PutUlong(buffer + offset + 4, DISKFLT_IDS_DESC_HEADER + 33 * 20);
    PutUlong(buffer + offset + 8, 33);
    current = offset + DISKFLT_IDS_DESC_HEADER;
    for (i = 0; i < 33; i++) {
        PutUlong(buffer + current, 1);
        PutUlong(buffer + current + 4, 2);
        PutUshort(buffer + current + 8, 4);
        PutUshort(buffer + current + 10, (i == 32) ? 0 : 20);
        current += 20;
    }
    Check(!DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "33 идентификатора - отказ по потолку обхода");
    PutUshort(buffer + offset + DISKFLT_IDS_DESC_HEADER + 31 * 20 + 10, 0);
    PutUlong(buffer + offset + 4, DISKFLT_IDS_DESC_HEADER + 32 * 20);
    Check(DiskFltIdentityValidateIdChain(buffer, sizeof(buffer), offset),
          "32 идентификатора - цепочка влезает в потолок");
}

// STORAGE_DEVICE_ID_DESCRIPTOR с настоящим T10 vendor id (8 байт вендора и
// IdentifierSize - 8 байт идентификатора) и бинарным EUI64 следом.
static ULONG BuildVendorIdDescriptorSized(UCHAR *Buffer, ULONG Offset,
                                        ULONG IdentifierSize)
{
    ULONG first = Offset + DISKFLT_IDS_DESC_HEADER;
    ULONG vendorSize = DISKFLT_IDS_IDENT_HEADER + IdentifierSize;
    ULONG second = first + vendorSize;
    ULONG end = second + DISKFLT_IDS_IDENT_HEADER + 8;

    memset(Buffer, 0, 1024);
    PutUlong(Buffer + Offset, 1);                   // Version
    PutUlong(Buffer + Offset + 4, end - Offset);    // Size
    PutUlong(Buffer + Offset + 8, 2);               // NumberIdentifiers

    PutUlong(Buffer + first, 1);                    // CodeSet = Ascii
    PutUlong(Buffer + first + 4, 1);                // Type = VendorId (T10)
    PutUshort(Buffer + first + 8, IdentifierSize);  // IdentifierSize
    PutUshort(Buffer + first + 10, vendorSize);     // NextOffset
    memcpy(Buffer + first + DISKFLT_IDS_IDENT_HEADER, "ATA     WDC WD10EZEX-08W",
           (IdentifierSize < 24) ? IdentifierSize : 24);

    PutUlong(Buffer + second, 1);                   // CodeSet = Binary
    PutUlong(Buffer + second + 4, 2);               // Type = EUI64
    PutUshort(Buffer + second + 8, 8);              // IdentifierSize
    PutUshort(Buffer + second + 10, 0);             // конец цепочки
    memcpy(Buffer + second + DISKFLT_IDS_IDENT_HEADER,
           "\x00\x26\xB7\x38\x1A\xC6\xB0\x0D", 8);
    return end;
}

static ULONG BuildVendorIdDescriptor(UCHAR *Buffer, ULONG Offset)
{
    return BuildVendorIdDescriptorSized(Buffer, Offset, 24);
}

static void TestVendorIdTail(void)
{
    UCHAR buffer[1024];
    UCHAR snapshot[1024];
    const ULONG offset = 20;
    ULONG first = offset + DISKFLT_IDS_DESC_HEADER;
    ULONG vendorBytes = first + DISKFLT_IDS_IDENT_HEADER;
    ULONG eui64Offset = first + DISKFLT_IDS_IDENT_HEADER + 24;
    ULONG end;
    ULONG patched;
    const UCHAR eui64[8] = { 0x00, 0x26, 0xB7, 0x38, 0x1A, 0xC6, 0xB0, 0x0D };
    const char *realVendor = "ATA     ";

    printf("\n== T10 vendor id в цепочке ==\n");

    end = BuildVendorIdDescriptor(buffer, offset);
    patched = DiskFltIdentityApplyVendorIdTail(buffer, end, offset,
                                               (const UCHAR *)"SN0123456789ABC", 15);
    Check(patched == 1, "T10 vendor id найден и обновлён");
    Check(memcmp(buffer + vendorBytes, realVendor, 8) == 0,
          "первые 8 байт вендора не тронуты");
    Check(memcmp(buffer + vendorBytes + 8, "SN0123456789ABC", 15) == 0,
          "хвост заменён новым значением");
    Check(buffer[vendorBytes + 23] == ' ',
          "недостающий байт хвоста добит пробелом");
    Check(memcmp(buffer + eui64Offset + DISKFLT_IDS_IDENT_HEADER, eui64, 8) == 0,
          "бинарный EUI64 рядом не тронут");
    Check(DiskFltIdentityValidateIdChain(buffer, end, offset),
          "после правки цепочка по-прежнему сходится");

    // Реальное усечение: значение длиннее, чем 16 байт хвоста.
    end = BuildVendorIdDescriptor(buffer, offset);
    patched = DiskFltIdentityApplyVendorIdTail(
        buffer, end, offset, (const UCHAR *)"ABCDEFGHIJKLMNOPQRST", 20);
    Check(patched == 1, "длинное значение всё равно применяется, а не пропускается");
    Check(memcmp(buffer + vendorBytes + 8, "ABCDEFGHIJKLMNOP", 16) == 0,
          "значение усечено ровно по 16 байт хвоста");
    Check(buffer[eui64Offset] == 1 && buffer[eui64Offset + 4] == 2,
          "следующий идентификатор цел после усечения");
    Check(DiskFltIdentityValidateIdChain(buffer, end, offset),
          "после усечения цепочка сходится");

    // Битая цепочка: ни одного байта не меняем, в том числе до ошибки.
    end = BuildVendorIdDescriptor(buffer, offset);
    PutUshort(buffer + first + 10, 0xFFF0);
    memcpy(snapshot, buffer, end);
    patched = DiskFltIdentityApplyVendorIdTail(buffer, end, offset,
                                               (const UCHAR *)"SN0123456789ABC", 15);
    Check(patched == 0, "битая цепочка не патчится");
    Check(memcmp(buffer, snapshot, end) == 0,
          "при битой цепочке ни один байт не изменён");

    // Идентификатор без хвоста (IdentifierSize == 8): подходящего нет.
    end = BuildIdDescriptor(buffer, offset);
    patched = DiskFltIdentityApplyVendorIdTail(buffer, end, offset,
                                               (const UCHAR *)"SN0123456789ABC", 15);
    Check(patched == 0, "vendor id без места под хвост не патчится");

    // Хвост 2 байта (< 4): симметричный порог, тоже не патчится.
    end = BuildVendorIdDescriptorSized(buffer, offset, 10);
    patched = DiskFltIdentityApplyVendorIdTail(buffer, end, offset,
                                               (const UCHAR *)"SN0123456789ABC", 15);
    Check(patched == 0, "хвост короче 4 байт не патчится");
}

// Серийники этой машины: hex с OUI (Kingston) и буквенный префикс серии
// (Seagate). Оба правила сохранения проверяются на настоящих строках.
static void TestMachineSerials(void)
{
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG length = 0;
    ULONG i;
    BOOLEAN hexTail = TRUE;
    const char *kingston = "50026B7381AC6B0D";
    const char *seagate = "W9AKLYK8";

    printf("\n== серийники этой машины ==\n");

    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)kingston,
                                     (ULONG)strlen(kingston), serial, &length),
          "Kingston: серийник строится");
    Check(length == strlen(kingston), "Kingston: длина сохранена");
    Check(memcmp(serial, "50026B", 6) == 0, "Kingston: OUI 50026B на месте");
    for (i = 6; i < length; i++) {
        if (!((serial[i] >= '0' && serial[i] <= '9') ||
              (serial[i] >= 'A' && serial[i] <= 'F'))) {
            hexTail = FALSE;
        }
    }
    Check(hexTail, "Kingston: хвост только из 0-9A-F");
    Check(memcmp(serial + 6, kingston + 6, length - 6) != 0,
          "Kingston: хвост действительно другой");

    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)seagate,
                                     (ULONG)strlen(seagate), serial, &length),
          "Seagate: серийник строится");
    Check(length == strlen(seagate), "Seagate: длина сохранена");
    Check(serial[0] == 'W', "Seagate: префикс серии W на месте");
    Check(memcmp(serial + 1, seagate + 1, length - 1) != 0,
          "Seagate: остальное сгенерировано");

    // Перестройка с новой солью идёт от настоящей строки: та же пара
    // (строка, соль) даёт то же значение, другая соль - другое.
    {
        UCHAR first[DISKFLT_IDENTITY_SERIAL_MAX];
        UCHAR again[DISKFLT_IDENTITY_SERIAL_MAX];
        UCHAR other[DISKFLT_IDENTITY_SERIAL_MAX];
        ULONG firstLength = 0;
        ULONG againLength = 0;
        ULONG otherLength = 0;

        Check(DiskFltIdentityBuildSerial(0x1111, 0xAAAA, (const UCHAR *)kingston,
                                         (ULONG)strlen(kingston),
                                         first, &firstLength),
              "соль A: значение построено");
        Check(DiskFltIdentityBuildSerial(0x1111, 0xBBBB, (const UCHAR *)kingston,
                                         (ULONG)strlen(kingston),
                                         other, &otherLength),
              "соль B: значение построено");
        Check(firstLength == otherLength &&
              memcmp(first, other, firstLength) != 0,
              "соль B: значение отличается от A");
        Check(DiskFltIdentityBuildSerial(0x1111, 0xAAAA, (const UCHAR *)kingston,
                                         (ULONG)strlen(kingston),
                                         again, &againLength),
              "соль A снова: значение построено");
        Check(againLength == firstLength &&
              memcmp(again, first, firstLength) == 0,
              "соль A снова: значение ровно как в первый раз");
    }

    // Порог OUI: после первых 6 должно остаться не меньше 4 символов.
    // 8 hex-символов (осталось бы 2) - генерируется всё, 10 - OUI остаётся,
    // 12 - тоже.
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"50026B73", 8,
                                     serial, &length),
          "8 hex: серийник строится");
    Check(memcmp(serial, "50026B", 6) != 0,
          "8 hex: OUI не сохраняется (меньше 4 под генерацию)");
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"50026B7381", 10,
                                     serial, &length),
          "10 hex: серийник строится");
    Check(memcmp(serial, "50026B", 6) == 0,
          "10 hex: OUI сохраняется (ровно 4 под генерацию)");
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"50026B7381AC", 12,
                                     serial, &length),
          "12 hex: серийник строится");
    Check(memcmp(serial, "50026B", 6) == 0, "12 hex: OUI сохраняется");

    // Прогон из четырёх букв - уже не префикс серии: генерируется всё.
    Check(DiskFltIdentityBuildSerial(0x1111, 0, (const UCHAR *)"WXYZ1234", 8,
                                     serial, &length),
          "WXYZ1234: серийник строится");
    Check(memcmp(serial, "WXYZ", 4) != 0,
          "WXYZ1234: длинный прогон не сохраняется");
}

// VPD-страницы 0x80 и 0x83 в раскладке SCSI (через ATA-трансляцию они такие
// же): заголовок 4 байта, дальше строка или список дескрипторов.
static void TestVpdPages(void)
{
    UCHAR page[128];
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG serialLength = 0;
    ULONG pageLength;
    ULONG patched;
    const UCHAR eui64[8] = { 0x00, 0x26, 0xB7, 0x38, 0x1A, 0xC6, 0xB0, 0x0D };
    ULONG first = DISKFLT_VPD_HEADER;
    ULONG second;

    printf("\n== VPD 0x80 / 0x83 ==\n");

    memset(page, 0, sizeof(page));
    page[0] = 0x00;
    page[1] = 0x80;
    page[3] = 16;
    memcpy(page + DISKFLT_VPD_HEADER, "50026B7381AC6B0D", 16);
    Check(DiskFltIdentityBuildSerial(0x1111, 0, page + DISKFLT_VPD_HEADER, 16,
                                     serial, &serialLength),
          "0x80: серийник построен");
    Check(DiskFltIdentityWriteVpdPage80(page, 4 + 16, serial, serialLength),
          "0x80: страница распознана и подменена");
    Check(page[3] == 16, "0x80: page length не меняется");
    Check(memcmp(page + DISKFLT_VPD_HEADER, "50026B", 6) == 0,
          "0x80: OUI на месте");
    Check(memcmp(page + DISKFLT_VPD_HEADER + 6, "7381AC6B0D", 10) != 0,
          "0x80: хвост сгенерирован");

    // Ответ короче заявленного: режем по факту и правим page length.
    memset(page, 0, sizeof(page));
    page[1] = 0x80;
    page[3] = 20;
    memcpy(page + DISKFLT_VPD_HEADER, "50026B73", 8);
    Check(DiskFltIdentityBuildSerial(0x1111, 0, page + DISKFLT_VPD_HEADER, 8,
                                     serial, &serialLength) &&
          DiskFltIdentityWriteVpdPage80(page, 4 + 8, serial, serialLength),
          "0x80: короткий ответ всё равно патчится");
    Check(page[3] == 8, "0x80: page length срезан по факту");

    // 0x83: ASCII T10 (24) и бинарный EUI64 (8) рядом.
    memset(page, 0, sizeof(page));
    page[1] = 0x83;
    second = first + DISKFLT_VPD_HEADER + 24;
    pageLength = (second + DISKFLT_VPD_HEADER + 8) - DISKFLT_VPD_HEADER;
    page[3] = (UCHAR)pageLength;
    page[first] = DISKFLT_VPD_CODE_SET_ASCII;
    page[first + 1] = DISKFLT_VPD_TYPE_T10_ID;
    page[first + 3] = 24;
    memcpy(page + first + DISKFLT_VPD_HEADER, "ATA     WDC WD10EZEX-08W", 24);
    page[second] = 2;
    page[second + 1] = 2;
    page[second + 3] = 8;
    memcpy(page + second + DISKFLT_VPD_HEADER, eui64, 8);

    patched = DiskFltIdentitySpoofVpdPage83(page, 4 + pageLength,
                                            (const UCHAR *)"SN0123456789ABC", 15);
    Check(patched == 1, "0x83: T10 vendor id найден и обновлён");
    Check(memcmp(page + first + DISKFLT_VPD_HEADER, "ATA     ", 8) == 0,
          "0x83: вендор не тронут");
    Check(memcmp(page + first + DISKFLT_VPD_HEADER + 8, "SN0123456789ABC", 15) == 0,
          "0x83: хвост заменён");
    Check(page[first + DISKFLT_VPD_HEADER + 23] == ' ',
          "0x83: недостающий байт добит пробелом");
    Check(memcmp(page + second + DISKFLT_VPD_HEADER, eui64, 8) == 0,
          "0x83: бинарный EUI64 рядом не тронут");

    // Битая цепочка: дескриптор вылезает за страницу - ни одного байта.
    page[first + 3] = 0x7F;
    patched = DiskFltIdentitySpoofVpdPage83(page, 4 + pageLength,
                                            (const UCHAR *)"SN0123456789ABC", 15);
    Check(patched == 0, "0x83: битая цепочка не патчится");
}

static void TestDescriptor(void)
{
    UCHAR buffer[128];
    UCHAR serial[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG length = 0;
    const char *real = "ST1000DM003-1CH162";
    const ULONG offset = 0x40;

    printf("\n== поле дескриптора ==\n");

    memset(buffer, 0, sizeof(buffer));
    memcpy(buffer + offset, real, strlen(real) + 1);

    Check(DiskFltIdentityApplySerialField(buffer + offset,
                                          (ULONG)(sizeof(buffer) - offset),
                                          0x1111, 0,
                                          serial, &length),
          "подмена выполнена");
    Check(length == strlen(real), "длина не изменилась");
    Check(buffer[offset + length] == 0, "строка завершена нулём");
    Check(memcmp(buffer + offset, serial, length) == 0, "в поле записано новое значение");
    Check(memcmp(buffer + offset, real, length) != 0, "значение действительно другое");

    memset(buffer, 0, sizeof(buffer));
    memset(buffer + offset, 'A', sizeof(buffer) - offset);
    Check(!DiskFltIdentityApplySerialField(buffer + offset,
                                           (ULONG)(sizeof(buffer) - offset),
                                           0x1111, 0, serial, &length),
          "строка без нуля не трогается");

    memset(buffer, 0, sizeof(buffer));
    buffer[offset] = 'A';
    buffer[offset + 1] = 'B';
    buffer[offset + 2] = 0;
    Check(!DiskFltIdentityApplySerialField(buffer + offset,
                                           (ULONG)(sizeof(buffer) - offset),
                                           0x1111, 0, serial, &length),
          "короткая строка не трогается");
}

static void TestAtaConsistency(void)
{
    UCHAR block[DISKFLT_ATA_IDENTIFY_SIZE];
    UCHAR real[DISKFLT_ATA_SERIAL_MAX];
    UCHAR fromAta[DISKFLT_IDENTITY_SERIAL_MAX];
    UCHAR fromField[DISKFLT_IDENTITY_SERIAL_MAX];
    ULONG ataLength = 0;
    ULONG fieldLength = 0;
    UCHAR field[DISKFLT_IDENTITY_SERIAL_MAX + 1];
    const char *wd = "WD-WCC4E1234567";

    printf("\n== согласованность путей ==\n");

    FillBlock(block, wd, 0xA5);
    DiskFltIdentityAtaReadSerial(block, real);
    Check(memcmp(real, wd, strlen(wd)) == 0 && real[19] == ' ',
          "ATA: серийник читается в правильном порядке, хвост - пробелы");

    memcpy(field, wd, strlen(wd) + 1);
    Check(DiskFltIdentityApplySerialField(field, sizeof(field), 0x1111, 0,
                                          fromField, &fieldLength),
          "дескриптор: подмена выполнена");
    Check(DiskFltIdentityBuildSerial(0x1111, 0, real, DISKFLT_ATA_SERIAL_MAX,
                                     fromAta, &ataLength),
          "ATA: серийник строится");
    Check(ataLength == fieldLength && memcmp(fromAta, fromField, ataLength) == 0,
          "ATA и дескриптор дают одно и то же значение");
}

int main(void)
{
    (void)SetConsoleOutputCP(CP_UTF8);

    TestChecksum();
    TestSerialLength();
    TestSerial();
    TestMachineSerials();
    TestVpdPages();
    TestUniqueIdChain();
    TestVendorIdTail();
    TestDescriptor();
    TestAtaConsistency();

    printf("\n%s (%d ошибок)\n",
           Failures == 0 ? "ВСЕ ПРОВЕРКИ ПРОЙДЕНЫ" : "ЕСТЬ ОШИБКИ",
           Failures);
    return (Failures == 0) ? 0 : 1;
}
