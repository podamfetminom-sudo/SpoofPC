// ---------------------------------------------------------------------------
// ata.c - сырой блок IDENTIFY DEVICE (0xEC) с каждого физического диска.
//
// dump показывает только SCSI-путь. ATA-путь (0xEC) - пятый источник серийника,
// и в нём самая ломкая правка: байтовый своп строк и контрольное слово 255.
// Без этой команды провал по контрльной сумме на живой машине виден только
// глазами через smartctl, который на подменённом блоке может ответить
// "unsupported" - и причина останется непонятной.
//
// Печатается блок из 512 байт целиком, слово 255, сумма байт 0..509 и
// серийник после байтового свопа. Слово 255 в IDENTIFY собрано так, что
// (сумма байт 0..509 + младший байт слова 255) mod 256 = 0; старший байт
// остаётся 0x00. Это и проверяется по выводу.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <winioctl.h>
#include <ntddscsi.h>
#include "../driver/identity_format.h"

#define SPOOF_ATA_DRIVES     16
#define SPOOF_ATA_IDENTIFY   0xEC
#define SPOOF_ATA_TIMEOUT    30
#define SPOOF_ATA_LINE       16

// Раскладка числа в ATA: первый байт слова в памяти старший, поэтому строка
// печатается после свопа пар. Так же её читает драйвер перед подменой.
static void SpoofAtaSerial(const BYTE *Block, char *Out, size_t Chars)
{
    size_t index = 0;
    ULONG i;

    if (Chars == 0) {
        return;
    }
    Out[0] = '\0';
    for (i = 0; i < DISKFLT_ATA_SERIAL_WORDS; i++) {
        if (index + 2 > Chars - 1) {
            break;
        }
        Out[index++] = (char)Block[DISKFLT_ATA_SERIAL_OFFSET + i * 2 + 1];
        Out[index++] = (char)Block[DISKFLT_ATA_SERIAL_OFFSET + i * 2];
    }
    Out[index] = '\0';
    // Устройство добивает строку пробелами: на печати они только мешают.
    while (index > 0 && Out[index - 1] == ' ') {
        Out[--index] = '\0';
    }
}

static void SpoofAtaHex(const BYTE *Data, DWORD Length)
{
    DWORD offset;

    LOG_INFO(L"IDENTIFY: %lu байт", (unsigned long)Length);
    for (offset = 0; offset < Length; offset += SPOOF_ATA_LINE) {
        char line[SPOOF_ATA_LINE * 4 + 1];
        char text[SPOOF_ATA_LINE + 1];
        DWORD i;
        size_t used = 0;

        for (i = 0; i < SPOOF_ATA_LINE && offset + i < Length; i++) {
            BYTE value = Data[offset + i];

            sprintf_s(line + used, sizeof(line) - used, "%02X ", value);
            used += 3;
            text[i] = (value >= 0x20 && value <= 0x7E) ? (char)value : '.';
        }
        line[used] = '\0';
        text[i] = '\0';
        LOG_INFO(L"  %04lX  %-48S %S", (unsigned long)offset, line, text);
    }
}

// Один IDENTIFY с диска. Возвращает TRUE, если порт принял запрос.
static BOOL SpoofAtaIdentify(HANDLE Device, BYTE *Block, DWORD Length)
{
    ATA_PASS_THROUGH_DIRECT atad;
    DWORD returned = 0;

    if (Length < DISKFLT_ATA_IDENTIFY_SIZE) {
        return FALSE;
    }

    ZeroMemory(&atad, sizeof(atad));
    ZeroMemory(Block, Length);
    atad.Length = (USHORT)sizeof(atad);
    // DRDY_REQUIRED: порт ждёт готовности устройства сам, иначе 0xEC может
    // уйти в момент, когда диск ещё не отвечает.
    atad.AtaFlags = (USHORT)(ATA_FLAGS_DRDY_REQUIRED | ATA_FLAGS_DATA_IN);
    atad.DataTransferLength = DISKFLT_ATA_IDENTIFY_SIZE;
    atad.TimeOutValue = SPOOF_ATA_TIMEOUT;
    atad.DataBuffer = Block;
    atad.CurrentTaskFile[6] = SPOOF_ATA_IDENTIFY;

    return DeviceIoControl(Device, IOCTL_ATA_PASS_THROUGH_DIRECT,
                           &atad, (DWORD)sizeof(atad),
                           &atad, (DWORD)sizeof(atad), &returned, NULL) != FALSE;
}

BOOL SpoofCommandAta(int Argc, wchar_t **Argv)
{
    wchar_t path[64];
    ULONG index;
    BOOL found = FALSE;

    UNREFERENCED_PARAMETER(Argc);
    UNREFERENCED_PARAMETER(Argv);

    // Без меток времени: вывод сравнивается глазами "до" и "после".
    SpoofLogSetPlain(TRUE);

    for (index = 0; index < SPOOF_ATA_DRIVES; index++) {
        BYTE block[DISKFLT_ATA_IDENTIFY_SIZE];
        char serial[DISKFLT_ATA_SERIAL_MAX + 1];
        HANDLE device;
        UCHAR sum = 0;
        ULONG i;

        (void)swprintf_s(path, _countof(path),
                         L"\\\\.\\PhysicalDrive%lu", (unsigned long)index);
        device = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
        if (device == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
            device = CreateFileW(path, GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                 OPEN_EXISTING, 0, NULL);
        }
        if (device == INVALID_HANDLE_VALUE) {
            DWORD error = GetLastError();

            if (error == ERROR_ACCESS_DENIED) {
                LOG_WARN(L"%s: отказано в доступе, нужны права администратора",
                         path);
            } else if (error != ERROR_FILE_NOT_FOUND &&
                       error != ERROR_PATH_NOT_FOUND) {
                LOG_WARN(L"%s: не открылся, ошибка %lu", path, error);
            }
            continue;
        }
        found = TRUE;

        LOG_INFO(L"=== %s (ATA IDENTIFY) ===", path);
        if (!SpoofAtaIdentify(device, block, sizeof(block))) {
            LOG_WARN(L"%s: IOCTL_ATA_PASS_THROUGH_DIRECT: ошибка %lu",
                     path, GetLastError());
            CloseHandle(device);
            continue;
        }

        SpoofAtaHex(block, DISKFLT_ATA_IDENTIFY_SIZE);

        for (i = 0; i < DISKFLT_ATA_CHECKSUM_OFFSET; i++) {
            sum = (UCHAR)(sum + block[i]);
        }
        SpoofAtaSerial(block, serial, sizeof(serial));

        LOG_INFO(L"word255=0x%02X%02X (младший 0x%02X, старший 0x%02X)",
                 (unsigned)block[DISKFLT_ATA_CHECKSUM_OFFSET + 1],
                 (unsigned)block[DISKFLT_ATA_CHECKSUM_OFFSET],
                 (unsigned)block[DISKFLT_ATA_CHECKSUM_OFFSET],
                 (unsigned)block[DISKFLT_ATA_CHECKSUM_OFFSET + 1]);
        LOG_INFO(L"сумма байт 0..%lu=0x%02X, нужен младший байт 0x%02X",
                 (unsigned long)(DISKFLT_ATA_CHECKSUM_OFFSET - 1),
                 (unsigned)sum,
                 (unsigned)(UCHAR)(0 - sum));
        if ((UCHAR)(sum + block[DISKFLT_ATA_CHECKSUM_OFFSET]) == 0) {
            LOG_INFO(L"контрольная сумма: сошлась");
        } else {
            LOG_WARN(L"контрольная сумма: НЕ сошлась");
        }
        LOG_INFO(L"серийник после байтового свопа: \"%S\"", serial);

        CloseHandle(device);
    }

    if (!found) {
        LOG_ERROR(L"ни один физический диск не открылся: нужны права администратора");
        return FALSE;
    }
    return TRUE;
}
