// ---------------------------------------------------------------------------
// identity_format.c - чистая часть виртуализации серийника.
//
// Здесь нет ни WDF, ни обращений к реестру, ни работы с IRQL: только чистая
// арифметика над буфером. Модуль собирается и драйвером, и SpoofCoreTests.
// ---------------------------------------------------------------------------

// DISKFLT_KERNEL ставит проект драйвера, _KERNEL_MODE WDK определяет сам.
// В SpoofCoreTests не определено ни то, ни другое - там windows.h.
#if defined(_KERNEL_MODE) || defined(DISKFLT_KERNEL)
#include <ntddk.h>
#else
#include <windows.h>
#endif

#include "identity_format.h"

#define DISKFLT_FNV_BASIS 14695981039346656037ULL
#define DISKFLT_FNV_PRIME 1099511628211ULL

// Алфавит собирается из фактически присутствующих в настоящем серийнике
// классов символов. Смешанный серийник (WD: WCC4N1234567, Seagate: ZR1ABCDE)
// получает оба класса: иначе на модели, где серийники всегда смешанные,
// получилась бы чисто буквенная строка. Буквы I, L, O, U в настоящих
// серийниках встречаются, поэтому из алфавита ничего не выбрасываем.
static const UCHAR DiskFltIdentityDigits[] = "0123456789";
static const UCHAR DiskFltIdentityLetters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const UCHAR DiskFltIdentityAlnum[] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const UCHAR DiskFltIdentityHex[] = "0123456789ABCDEF";

// Сколько символов в начале реального серийника не генерируется, а
// сохраняется: OUI у hex-серийников (Kingston: 50026B...) и буквенный
// префикс серии (Seagate: W9AKLYK8).
#define DISKFLT_IDENTITY_OUI_CHARS    6
#define DISKFLT_IDENTITY_PREFIX_MAX   2

// Финальное перемешивание splitmix64: дешёвое, детерминированное и хорошо
// разводит соседние значения.
static ULONGLONG DiskFltIdentityMix(
    _In_ ULONGLONG Value)
{
    ULONGLONG mixed = Value;

    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ULL;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBULL;
    return mixed ^ (mixed >> 31);
}

static VOID DiskFltIdentityHashBytes(
    _Inout_ ULONGLONG *State,
    _In_reads_(Length) const UCHAR *Data,
    _In_ ULONG Length)
{
    ULONG i;

    for (i = 0; i < Length; i++) {
        *State ^= Data[i];
        *State *= DISKFLT_FNV_PRIME;
    }
}

static VOID DiskFltIdentityHashWord(
    _Inout_ ULONGLONG *State,
    _In_ ULONG Value)
{
    UCHAR bytes[4];

    bytes[0] = (UCHAR)(Value & 0xFF);
    bytes[1] = (UCHAR)((Value >> 8) & 0xFF);
    bytes[2] = (UCHAR)((Value >> 16) & 0xFF);
    bytes[3] = (UCHAR)((Value >> 24) & 0xFF);
    DiskFltIdentityHashBytes(State, bytes, sizeof(bytes));
}

BOOLEAN DiskFltIdentityBuildSerial(
    _In_ ULONG DeviceKey,
    _In_ ULONG Seed,
    _In_reads_(ObservedLength) const UCHAR *Observed,
    _In_ ULONG ObservedLength,
    _Out_writes_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *Serial,
    _Out_ PULONG SerialLength)
{
    ULONG start = 0;
    ULONG end;
    ULONG length;
    ULONG i;
    ULONGLONG state;
    const UCHAR *alphabet;
    ULONG alphabetSize;
    BOOLEAN hasDigit = FALSE;
    BOOLEAN onlyDigits = TRUE;
    BOOLEAN allHex = TRUE;
    ULONG fixed = 0;
    ULONG run;

    if (Serial == NULL || SerialLength == NULL) {
        return FALSE;
    }

    *SerialLength = 0;
    for (i = 0; i < DISKFLT_IDENTITY_SERIAL_MAX; i++) {
        Serial[i] = 0;
    }
    if (Observed == NULL || ObservedLength == 0) {
        return FALSE;
    }

    // Длина и алфавит берутся из тримленной строки: ATA добивает поле
    // пробелами, и сырые 20 байт дали бы неверную длину.
    end = ObservedLength;
    while (start < end && (Observed[start] == ' ' || Observed[start] == 0)) {
        start++;
    }
    while (end > start && (Observed[end - 1] == ' ' || Observed[end - 1] == 0)) {
        end--;
    }
    length = end - start;
    if (length < DISKFLT_IDENTITY_SERIAL_MIN) {
        return FALSE;
    }
    if (length > DISKFLT_IDENTITY_SERIAL_MAX) {
        length = DISKFLT_IDENTITY_SERIAL_MAX;
    }

    // Только печатный ASCII: такой серийник читается любой утилитой и не
    // превращается в мусор после подмены. Здесь же собираются классы
    // символов, из которых потом выбирается алфавит.
    for (i = 0; i < length; i++) {
        UCHAR value = Observed[start + i];

        if (value < 0x21 || value > 0x7E) {
            return FALSE;
        }
        if ((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z')) {
            onlyDigits = FALSE;
            if (!((value >= 'A' && value <= 'F') || (value >= 'a' && value <= 'f'))) {
                allHex = FALSE;
            }
        } else if (value >= '0' && value <= '9') {
            hasDigit = TRUE;
        } else {
            onlyDigits = FALSE;
            allHex = FALSE;
        }
    }

    state = DISKFLT_FNV_BASIS;
    DiskFltIdentityHashWord(&state, DeviceKey);
    DiskFltIdentityHashWord(&state, Seed);
    if (DeviceKey == 0) {
        // Ключа устройства нет: единственное, чем диски отличаются, остаётся
        // наблюдаемая строка. Это вырожденный случай, он пишется в лог.
        for (i = 0; i < length; i++) {
            UCHAR value = Observed[start + i];

            state ^= value;
            state *= DISKFLT_FNV_PRIME;
        }
    }

    // Четыре класса: только цифры; hex (Kingston, OUI); только буквы; всё
    // остальное. Если нет ни цифр, ни букв (только пунктуация), остаются
    // цифры: набор обязан быть непустым.
    if (onlyDigits) {
        alphabet = DiskFltIdentityDigits;
        alphabetSize = (ULONG)(sizeof(DiskFltIdentityDigits) - 1);
    } else if (allHex) {
        alphabet = DiskFltIdentityHex;
        alphabetSize = (ULONG)(sizeof(DiskFltIdentityHex) - 1);
        // OUI (первые 6 символов) для hex-серийника - заводская привязка, её
        // подмена ломает узнаваемость модели без всякой пользы для целей.
        // Порог тот же, что у префикса серии: если после OUI под генерацию
        // остаётся меньше четырёх символов, генерируется всё.
        if (length >= DISKFLT_IDENTITY_OUI_CHARS + DISKFLT_IDENTITY_SERIAL_MIN) {
            fixed = DISKFLT_IDENTITY_OUI_CHARS;
        }
    } else if (!hasDigit) {
        alphabet = DiskFltIdentityLetters;
        alphabetSize = (ULONG)(sizeof(DiskFltIdentityLetters) - 1);
    } else {
        alphabet = DiskFltIdentityAlnum;
        alphabetSize = (ULONG)(sizeof(DiskFltIdentityAlnum) - 1);
    }

    // Буквенный прогон 1..2 в начале (Seagate: W...) - префикс серии. Если
    // после него остаётся меньше четырёх символов под генерацию, не сохраняем
    // ничего: иначе на коротком серийнике от подмены не осталось бы и следа.
    if (fixed == 0) {
        for (run = 0; run < length; run++) {
            UCHAR value = Observed[start + run];

            if (!((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z'))) {
                break;
            }
        }
        if (run >= 1 && run <= DISKFLT_IDENTITY_PREFIX_MAX &&
            length - run >= DISKFLT_IDENTITY_SERIAL_MIN) {
            fixed = run;
        }
    }

    for (i = 0; i < length; i++) {
        if (i < fixed) {
            Serial[i] = Observed[start + i];
            continue;
        }
        state = DiskFltIdentityMix(state + 0x9E3779B97F4A7C15ULL);
        Serial[i] = alphabet[(ULONG)((state >> 32) % alphabetSize)];
    }

    *SerialLength = length;
    return TRUE;
}

BOOLEAN DiskFltIdentityApplySerialField(
    _Inout_updates_(FieldSpace) UCHAR *Field,
    _In_ ULONG FieldSpace,
    _In_ ULONG DeviceKey,
    _In_ ULONG Seed,
    _Out_writes_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *Serial,
    _Out_ PULONG SerialLength)
{
    ULONG realLength = 0;
    ULONG serialLength = 0;
    ULONG i;

    if (SerialLength != NULL) {
        *SerialLength = 0;
    }
    if (Field == NULL || FieldSpace == 0 || Serial == NULL || SerialLength == NULL) {
        return FALSE;
    }

    while (realLength < FieldSpace && Field[realLength] != 0) {
        realLength++;
    }
    // Пустая строка или отсутствие нуля: это не серийник, ответ не трогаем.
    if (realLength == 0 || realLength == FieldSpace) {
        return FALSE;
    }

    if (!DiskFltIdentityBuildSerial(DeviceKey, Seed, Field, realLength,
                                    Serial, &serialLength)) {
        return FALSE;
    }
    if (serialLength + 1 > FieldSpace) {
        return FALSE;
    }

    for (i = 0; i < serialLength; i++) {
        Field[i] = Serial[i];
    }
    Field[serialLength] = 0;

    *SerialLength = serialLength;
    return TRUE;
}

static ULONG DiskFltIdentityReadUlong(
    _In_reads_(4) const UCHAR *Data)
{
    return (ULONG)Data[0] |
           ((ULONG)Data[1] << 8) |
           ((ULONG)Data[2] << 16) |
           ((ULONG)Data[3] << 24);
}

static ULONG DiskFltIdentityReadUshort(
    _In_reads_(2) const UCHAR *Data)
{
    return (ULONG)Data[0] | ((ULONG)Data[1] << 8);
}

// Начало цепочки: Current - первый STORAGE_IDENTIFIER, End - за последним
// байтом дескриптора (Size проверен).
static BOOLEAN DiskFltIdentityIdChainStart(
    _In_reads_(Length) const UCHAR *Buffer,
    _In_ ULONG Length,
    _In_ ULONG Offset,
    _Out_ PULONG Current,
    _Out_ PULONG End)
{
    ULONG descriptorSize;

    if (Buffer == NULL || Current == NULL || End == NULL) {
        return FALSE;
    }
    if (Offset >= Length || Length - Offset < DISKFLT_IDS_DESC_HEADER) {
        return FALSE;
    }
    descriptorSize = DiskFltIdentityReadUlong(Buffer + Offset + 4);
    if (descriptorSize < DISKFLT_IDS_DESC_HEADER ||
        descriptorSize > Length - Offset) {
        return FALSE;
    }
    *End = Offset + descriptorSize;
    *Current = Offset + DISKFLT_IDS_DESC_HEADER;
    return TRUE;
}

// Шаг по цепочке. Done - NextOffset == 0 или ровно дошли до конца дескриптора.
// FALSE - раскладка не сходится.
static BOOLEAN DiskFltIdentityIdChainStep(
    _In_ const UCHAR *Buffer,
    _In_ ULONG End,
    _Inout_ PULONG Current,
    _Out_ PULONG IdentifierSize,
    _Out_ BOOLEAN *Done)
{
    ULONG next;
    ULONG size;

    *Done = FALSE;
    *IdentifierSize = 0;
    if (*Current >= End) {
        // Ровно на границе дескриптора цепочка может кончиться и без
        // NextOffset == 0: тогда Size описывает её целиком.
        *Done = (*Current == End);
        return *Done;
    }
    if (End - *Current < DISKFLT_IDS_IDENT_HEADER) {
        return FALSE;
    }
    size = DiskFltIdentityReadUshort(Buffer + *Current + 8);
    if (size == 0) {
        return FALSE;
    }
    if (size > End - *Current - DISKFLT_IDS_IDENT_HEADER) {
        return FALSE;
    }
    *IdentifierSize = size;

    next = DiskFltIdentityReadUshort(Buffer + *Current + 10);
    if (next == 0) {
        *Done = TRUE;
        return TRUE;
    }
    // NextOffset отсчитывается от текущей структуры: шаг обязан идти вперёд
    // и оставаться внутри дескриптора.
    if (next > End - *Current) {
        return FALSE;
    }
    *Current += next;
    return TRUE;
}

BOOLEAN DiskFltIdentityValidateIdChain(
    _In_reads_(Length) const UCHAR *Buffer,
    _In_ ULONG Length,
    _In_ ULONG Offset)
{
    ULONG current;
    ULONG end;
    ULONG size;
    ULONG steps;
    BOOLEAN done;

    if (!DiskFltIdentityIdChainStart(Buffer, Length, Offset, &current, &end)) {
        return FALSE;
    }
    for (steps = 0; steps < DISKFLT_IDS_MAX_STEPS; steps++) {
        if (!DiskFltIdentityIdChainStep(Buffer, end, &current, &size, &done)) {
            return FALSE;
        }
        if (done) {
            return TRUE;
        }
    }
    return FALSE;   // слишком длинная цепочка или петля
}

ULONG DiskFltIdentityApplyVendorIdTail(
    _Inout_updates_(Length) UCHAR *Buffer,
    _In_ ULONG Length,
    _In_ ULONG Offset,
    _In_reads_(ValueLength) const UCHAR *Value,
    _In_ ULONG ValueLength)
{
    ULONG current;
    ULONG end;
    ULONG size;
    ULONG steps;
    ULONG patched = 0;
    BOOLEAN done;

    if (Buffer == NULL || Value == NULL || ValueLength == 0) {
        return 0;
    }
    // Сначала целая цепочка, потом правки: полуразобранный блок не меняем.
    if (!DiskFltIdentityValidateIdChain(Buffer, Length, Offset)) {
        return 0;
    }
    (void)DiskFltIdentityIdChainStart(Buffer, Length, Offset, &current, &end);

    for (steps = 0; steps < DISKFLT_IDS_MAX_STEPS; steps++) {
        ULONG start = current;   // шаг уже сдвигает current на следующий
        ULONG tail;
        ULONG i;
        ULONG written;

        if (!DiskFltIdentityIdChainStep(Buffer, end, &current, &size, &done)) {
            return 0;
        }
        if (done) {
            break;
        }
        // Только ASCII T10 vendor id: 8 байт вендора плюс 16 байт
        // идентификатора. Вендор не трогаем, иначе "ATA     " превратится в
        // мусор; хвост заменяем серийником, при нехватке места - усекаем,
        // при избытке - добиваем пробелами до прежней длины.
        if (DiskFltIdentityReadUlong(Buffer + start) == DISKFLT_IDS_CODE_SET_ASCII &&
            DiskFltIdentityReadUlong(Buffer + start + 4) == DISKFLT_IDS_TYPE_VENDOR_ID &&
            size >= DISKFLT_T10_VENDOR_BYTES + DISKFLT_T10_TAIL_MIN) {
            UCHAR *tailBytes = Buffer + start + DISKFLT_IDS_IDENT_HEADER +
                               DISKFLT_T10_VENDOR_BYTES;

            tail = size - DISKFLT_T10_VENDOR_BYTES;
            written = (ValueLength < tail) ? ValueLength : tail;
            for (i = 0; i < written; i++) {
                tailBytes[i] = Value[i];
            }
            for (; i < tail; i++) {
                tailBytes[i] = ' ';
            }
            patched++;
        }
    }
    return patched;
}

BOOLEAN DiskFltIdentityWriteVpdPage80(
    _Inout_updates_(Length) UCHAR *Page,
    _In_ ULONG Length,
    _In_reads_(SerialLength) const UCHAR *Serial,
    _In_ ULONG SerialLength)
{
    ULONG dataLength;
    ULONG i;

    if (Page == NULL || Serial == NULL || SerialLength == 0 ||
        Length <= DISKFLT_VPD_HEADER) {
        return FALSE;
    }
    if (Page[1] != 0x80) {
        return FALSE;
    }

    // Заявленная длина может быть больше фактически пришедшей: режем по
    // тому, что есть (короткий ответ - обычное дело для длинного серийника).
    dataLength = Page[3];
    if (dataLength == 0 || dataLength > Length - DISKFLT_VPD_HEADER) {
        dataLength = Length - DISKFLT_VPD_HEADER;
        Page[3] = (UCHAR)((dataLength > 0xFF) ? 0xFF : dataLength);
    }
    if (dataLength == 0) {
        return FALSE;
    }

    // Готовое значение не длиннее реального, поэтому page length не растёт;
    // длиннее неожиданно оказалось - режем по месту, а не пропускаем.
    for (i = 0; i < dataLength; i++) {
        Page[DISKFLT_VPD_HEADER + i] = (i < SerialLength) ? Serial[i] : ' ';
    }
    return TRUE;
}

ULONG DiskFltIdentitySpoofVpdPage83(
    _Inout_updates_(Length) UCHAR *Page,
    _In_ ULONG Length,
    _In_reads_(ValueLength) const UCHAR *Value,
    _In_ ULONG ValueLength)
{
    ULONG end;
    ULONG current;
    ULONG patched = 0;

    if (Page == NULL || Value == NULL || ValueLength == 0 ||
        Length <= DISKFLT_VPD_HEADER || Page[1] != 0x83) {
        return 0;
    }

    end = DISKFLT_VPD_HEADER + (ULONG)Page[3];
    if (end > Length) {
        end = Length;
    }

    // Сначала проверка всей цепочки: полуразобранный блок не меняем.
    for (current = DISKFLT_VPD_HEADER; current < end; ) {
        ULONG size;

        if (end - current < DISKFLT_VPD_HEADER) {
            return 0;
        }
        size = Page[current + 3];
        if (size == 0 || size > end - current - DISKFLT_VPD_HEADER) {
            return 0;
        }
        current += DISKFLT_VPD_HEADER + size;
    }
    if (current != end) {
        return 0;
    }

    for (current = DISKFLT_VPD_HEADER; current < end; ) {
        ULONG size = Page[current + 3];

        if (Page[current] == DISKFLT_VPD_CODE_SET_ASCII &&
            Page[current + 1] == DISKFLT_VPD_TYPE_T10_ID &&
            size >= DISKFLT_T10_VENDOR_BYTES + DISKFLT_T10_TAIL_MIN) {
            UCHAR *tail = Page + current + DISKFLT_VPD_HEADER + DISKFLT_T10_VENDOR_BYTES;
            ULONG tailSize = size - DISKFLT_T10_VENDOR_BYTES;
            ULONG written = (ValueLength < tailSize) ? ValueLength : tailSize;
            ULONG i;

            for (i = 0; i < written; i++) {
                tail[i] = Value[i];
            }
            for (; i < tailSize; i++) {
                tail[i] = ' ';
            }
            patched++;
        }
        current += DISKFLT_VPD_HEADER + size;
    }
    return patched;
}

// В ATA каждый байт слова лежит старшим вперёд, поэтому пары байт меняются
// местами: иначе серийник читается "перекрученным" по два символа.
VOID DiskFltIdentityAtaReadSerial(
    _In_reads_(DISKFLT_ATA_IDENTIFY_SIZE) const UCHAR *Block,
    _Out_writes_(DISKFLT_ATA_SERIAL_MAX) UCHAR *Serial)
{
    ULONG i;

    for (i = 0; i < DISKFLT_ATA_SERIAL_WORDS; i++) {
        Serial[i * 2] = Block[DISKFLT_ATA_SERIAL_OFFSET + i * 2 + 1];
        Serial[i * 2 + 1] = Block[DISKFLT_ATA_SERIAL_OFFSET + i * 2];
    }
}

// Хвост поля добивается пробелами: так делают настоящие накопители, и строка
// остаётся корректной при любой длине.
VOID DiskFltIdentityAtaWriteSerial(
    _Inout_updates_(DISKFLT_ATA_IDENTIFY_SIZE) UCHAR *Block,
    _In_reads_(Length) const UCHAR *Serial,
    _In_ ULONG Length)
{
    UCHAR field[DISKFLT_ATA_SERIAL_MAX];
    ULONG i;

    for (i = 0; i < DISKFLT_ATA_SERIAL_MAX; i++) {
        field[i] = 0x20;
    }
    if (Length > DISKFLT_ATA_SERIAL_MAX) {
        Length = DISKFLT_ATA_SERIAL_MAX;
    }
    for (i = 0; i < Length; i++) {
        field[i] = Serial[i];
    }

    for (i = 0; i < DISKFLT_ATA_SERIAL_WORDS; i++) {
        Block[DISKFLT_ATA_SERIAL_OFFSET + i * 2] = field[i * 2 + 1];
        Block[DISKFLT_ATA_SERIAL_OFFSET + i * 2 + 1] = field[i * 2];
    }
}

// Integrity word блока IDENTIFY (ACS): младший байт слова 255 - это 8-битная
// сумма байт 0..510 с обратным знаком, то есть сумма байт 0..510 после записи
// равна нулю по модулю 256. Старший байт - сигнатура (0xA5 у части дисков,
// 0x00 у многих SATA): он не наш и сохраняется как есть.
//
// Если накопитель отдал слово 255 ровно нулевым, контрольная сумма не
// реализована - не выдумываем её, блок остаётся как был.
VOID DiskFltIdentityAtaUpdateChecksum(
    _Inout_updates_(DISKFLT_ATA_IDENTIFY_SIZE) UCHAR *Block)
{
    UCHAR sum = 0;
    ULONG i;

    if (Block[DISKFLT_ATA_CHECKSUM_OFFSET] == 0 &&
        Block[DISKFLT_ATA_CHECKSUM_OFFSET + 1] == 0) {
        return;
    }

    for (i = 0; i < DISKFLT_ATA_CHECKSUM_OFFSET; i++) {
        sum = (UCHAR)(sum + Block[i]);
    }
    Block[DISKFLT_ATA_CHECKSUM_OFFSET] = (UCHAR)(0 - sum);
}

// Строка внутри ответа кончается на первом NUL. В STORAGE_DEVICE_DESCRIPTOR
// за серийником сразу идут VendorId и ProductId, поэтому длина «до конца
// дескриптора» - это не длина серийника, а длина всего остатка.
// Сверху длина ограничена DISKFLT_IDENTITY_SERIAL_MAX: ответ без NUL не
// должен вернуть длину больше той, на которую рассчитаны буферы значений,
// иначе вызывающий обрежет строку иначе, чем ATA-путь.
ULONG DiskFltIdentitySerialLength(
    _In_reads_(Available) const UCHAR *Data,
    _In_ ULONG Available)
{
    ULONG length = 0;

    if (Data == NULL) {
        return 0;
    }
    while (length < Available && Data[length] != 0 &&
           length < DISKFLT_IDENTITY_SERIAL_MAX) {
        length++;
    }
    return length;
}
