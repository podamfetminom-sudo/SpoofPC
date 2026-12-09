// ---------------------------------------------------------------------------
// dump.c - дамп того, что драйвер видит и отдаёт потребителям.
//
// Без него проверять подмену нечем: на живой машине нужно сравнить "до" и
// "после" по всем четырём путям, а руками hex никто не набирает. Команда
// открывает каждый физический диск (запрос проходит через наш фильтр) и
// печатает:
//   - STORAGE_DEVICE_PROPERTY (дескриптор с SerialNumberOffset);
//   - StorageDeviceUniqueIdProperty (DUID, сырые байты);
//   - SCSI INQUIRY EVPD 0x80 (серийник) и 0x83 (дескрипторы) через
//     IOCTL_SCSI_PASS_THROUGH_DIRECT.
//
// На SATA все они идут через ATA-трансляцию, но раскладка ответа - SCSI.
// Печать сырая: задача команды - показать ответ как есть, а не разобрать его
// за драйвер.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <winioctl.h>
#include <ntddscsi.h>
#include <ntddstor.h>
#include "../driver/identity.h"

#define SPOOF_DUMP_DRIVES        16
#define SPOOF_DUMP_PROPERTY_MAX  4096
#define SPOOF_DUMP_VPD_MAX       255
#define SPOOF_DUMP_LINE          16
#define SPOOF_DUMP_SENSE_LENGTH  32
// Таймаут порта: ноль не значит "по вкусу", порт передаёт его в SRB как есть.
#define SPOOF_DUMP_TIMEOUT       30

static void SpoofDumpHex(const char *Tag, const BYTE *Data, DWORD Length)
{
    DWORD offset;

    LOG_INFO(L"%S: %lu байт", Tag, (unsigned long)Length);
    for (offset = 0; offset < Length; offset += SPOOF_DUMP_LINE) {
        char line[SPOOF_DUMP_LINE * 4 + 1];
        char text[SPOOF_DUMP_LINE + 1];
        DWORD i;
        size_t used = 0;

        for (i = 0; i < SPOOF_DUMP_LINE && offset + i < Length; i++) {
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

// STORAGE_DEVICE_PROPERTY или StorageDeviceUniqueIdProperty: возвращается
// сырой ответ, UID разбирать за драйвер не нужно.
static BOOL SpoofDumpProperty(HANDLE Device, STORAGE_PROPERTY_ID Id,
                              const char *Name)
{
    STORAGE_PROPERTY_QUERY query;
    BYTE buffer[SPOOF_DUMP_PROPERTY_MAX];
    DWORD returned = 0;

    ZeroMemory(&query, sizeof(query));
    query.PropertyId = Id;
    query.QueryType = PropertyStandardQuery;
    ZeroMemory(buffer, sizeof(buffer));

    if (!DeviceIoControl(Device, IOCTL_STORAGE_QUERY_PROPERTY,
                         &query, sizeof(query),
                         buffer, sizeof(buffer), &returned, NULL)) {
        LOG_WARN(L"%S: IOCTL_STORAGE_QUERY_PROPERTY: ошибка %lu",
                 Name, GetLastError());
        return FALSE;
    }
    if (returned == 0) {
        LOG_WARN(L"%S: пустой ответ", Name);
        return FALSE;
    }

    SpoofDumpHex(Name, buffer, returned);
    return TRUE;
}

// INQUIRY EVPD: CDB[0]=0x12, CDB[1]=EVPD, CDB[2]=страница. Allocation length
// в CDB не трогаем: сколько просили, столько и разберём (лишнее устройство
// просто не отдаст).
static BOOL SpoofDumpVpd(HANDLE Device, BYTE Page)
{
    SCSI_PASS_THROUGH_DIRECT sptd;
    BYTE buffer[SPOOF_DUMP_VPD_MAX];
    DWORD returned = 0;
    DWORD length;
    char tag[32];

    ZeroMemory(&sptd, sizeof(sptd));
    ZeroMemory(buffer, sizeof(buffer));
    sptd.Length = sizeof(sptd);
    sptd.CdbLength = 6;
    sptd.DataIn = SCSI_IOCTL_DATA_IN;
    sptd.SenseInfoLength = SPOOF_DUMP_SENSE_LENGTH;
    sptd.SenseInfoOffset = (ULONG)(sizeof(buffer) - SPOOF_DUMP_SENSE_LENGTH);
    sptd.DataTransferLength = sizeof(buffer);
    sptd.TimeOutValue = SPOOF_DUMP_TIMEOUT;
    sptd.DataBuffer = buffer;
    sptd.Cdb[0] = 0x12;             // INQUIRY
    sptd.Cdb[1] = 0x01;             // EVPD
    sptd.Cdb[2] = Page;
    sptd.Cdb[3] = 0;
    sptd.Cdb[4] = (BYTE)(sizeof(buffer) - 1);

    (void)sprintf_s(tag, sizeof(tag), "VPD 0x%02X", (unsigned)Page);

    if (!DeviceIoControl(Device, IOCTL_SCSI_PASS_THROUGH_DIRECT,
                         &sptd, sizeof(sptd),
                         &sptd, sizeof(sptd), &returned, NULL)) {
        LOG_WARN(L"%S: IOCTL_SCSI_PASS_THROUGH_DIRECT: ошибка %lu",
                 tag, GetLastError());
        LOG_WARN(L"%S: ScsiStatus=%u", tag, (unsigned)sptd.ScsiStatus);
        return FALSE;
    }

    // Отклонённый INQUIRY и пустые данные выглядят одинаково, а это разные
    // вещи: статус и sense печатаются всегда.
    LOG_INFO(L"%S: ScsiStatus=%u", tag, (unsigned)sptd.ScsiStatus);
    if (sptd.ScsiStatus != 0) {
        SpoofDumpHex("sense", buffer + (sizeof(buffer) - SPOOF_DUMP_SENSE_LENGTH),
                     SPOOF_DUMP_SENSE_LENGTH);
    }
    // Длину берём из заголовка страницы: DeviceIoControl возвращает размер
    // структуры, а Resid есть не во всех вариантах SCSI_PASS_THROUGH_DIRECT.
    length = DISKFLT_VPD_HEADER + (DWORD)buffer[3];
    if (length > sizeof(buffer)) {
        length = sizeof(buffer);
    }
    SpoofDumpHex(tag, buffer, length);
    return TRUE;
}

// Каждый дескриптор 0x83: CodeSet, Type, Size и печатный payload. Так видно,
// что T10 vendor id (CodeSet 1, Type 1) остался с прежним вендором, а EUI64
// (CodeSet 2) не изменился.
static void SpoofDumpDesignators(const BYTE *Page, DWORD Length)
{
    DWORD offset = 4;
    DWORD end = 4 + (DWORD)Page[3];
    DWORD index = 0;

    if (Length < 4) {
        return;
    }
    if (end > Length) {
        end = Length;
    }

    while (offset + 4 <= end) {
        DWORD size = Page[offset + 3];
        char payload[65];
        DWORD i;

        if (size == 0 || offset + 4 + size > end) {
            LOG_WARN(L"0x83: дескриптор #%lu вылезает за страницу", index);
            break;
        }
        // Бинарный EUI64 печатается как hex в общем дампе; здесь - только
        // печатные символы, чтобы консоль не засорилась управляющими байтами.
        for (i = 0; i < size && i < sizeof(payload) - 1; i++) {
            BYTE value = Page[offset + 4 + i];

            payload[i] = (value >= 0x20 && value <= 0x7E) ? (char)value : '.';
        }
        payload[i] = '\0';
        LOG_INFO(L"  #%lu CodeSet=%u Type=%u Size=%lu payload=\"%S\"",
                 index,
                 (unsigned)Page[offset],
                 (unsigned)Page[offset + 1],
                 (unsigned long)size,
                 payload);
        offset += 4 + size;
        index++;
    }
}

BOOL SpoofCommandDump(int Argc, wchar_t **Argv)
{
    wchar_t path[64];
    ULONG index;
    BOOL found = FALSE;

    UNREFERENCED_PARAMETER(Argc);
    UNREFERENCED_PARAMETER(Argv);

    // Вывод сравнивается побайтово (fc /b off1.txt off2.txt), поэтому без
    // меток времени: иначе строки различались бы всегда.
    SpoofLogSetPlain(TRUE);

    for (index = 0; index < SPOOF_DUMP_DRIVES; index++) {
        HANDLE device;
        BYTE page83[SPOOF_DUMP_VPD_MAX];
        SCSI_PASS_THROUGH_DIRECT sptd;
        DWORD returned = 0;
        DWORD length;

        (void)swprintf_s(path, _countof(path),
                         L"\\\\.\\PhysicalDrive%lu", (unsigned long)index);
        device = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
        if (device == INVALID_HANDLE_VALUE) {
            DWORD error = GetLastError();

            // Диска с таким номером нет - это норма, молчим. Нет прав -
            // говорим внятно и идём дальше: один такой отказ не повод
            // прекращать дамп остальных дисков.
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

        LOG_INFO(L"=== %s ===", path);
        (void)SpoofDumpProperty(device, StorageDeviceProperty, "device descriptor");
        (void)SpoofDumpProperty(device, StorageDeviceUniqueIdProperty, "DUID");
        (void)SpoofDumpVpd(device, 0x80);
        (void)SpoofDumpVpd(device, 0x83);

        // Разбор 0x83 отдельным запросом: буфер первого уже напечатан.
        ZeroMemory(&sptd, sizeof(sptd));
        ZeroMemory(page83, sizeof(page83));
        sptd.Length = sizeof(sptd);
        sptd.CdbLength = 6;
        sptd.DataIn = SCSI_IOCTL_DATA_IN;
        sptd.SenseInfoLength = SPOOF_DUMP_SENSE_LENGTH;
        sptd.SenseInfoOffset = (ULONG)(sizeof(page83) - SPOOF_DUMP_SENSE_LENGTH);
        sptd.DataTransferLength = sizeof(page83);
        sptd.TimeOutValue = SPOOF_DUMP_TIMEOUT;
        sptd.DataBuffer = page83;
        sptd.Cdb[0] = 0x12;
        sptd.Cdb[1] = 0x01;
        sptd.Cdb[2] = 0x83;
        sptd.Cdb[4] = (BYTE)(sizeof(page83) - 1);
        if (DeviceIoControl(device, IOCTL_SCSI_PASS_THROUGH_DIRECT,
                            &sptd, sizeof(sptd), &sptd, sizeof(sptd),
                            &returned, NULL)) {
            LOG_INFO(L"0x83: ScsiStatus=%u", (unsigned)sptd.ScsiStatus);
            if (sptd.ScsiStatus != 0) {
                SpoofDumpHex("sense",
                             page83 + (sizeof(page83) - SPOOF_DUMP_SENSE_LENGTH),
                             SPOOF_DUMP_SENSE_LENGTH);
            } else {
                length = DISKFLT_VPD_HEADER + (DWORD)page83[3];
                if (length > sizeof(page83)) {
                    length = sizeof(page83);
                }
                SpoofDumpDesignators(page83, length);
            }
        } else {
            LOG_WARN(L"0x83: IOCTL_SCSI_PASS_THROUGH_DIRECT: ошибка %lu, "
                     L"ScsiStatus=%u",
                     GetLastError(), (unsigned)sptd.ScsiStatus);
        }

        CloseHandle(device);
    }

    if (!found) {
        LOG_ERROR(L"ни один физический диск не открылся: нужны права администратора");
        return FALSE;
    }
    return TRUE;
}
