// ---------------------------------------------------------------------------
// profile.c - профиль виртуализации идентификаторов накопителя.
//
// Команда говорит с control-device драйвера через IOCTL из identity.h:
//   SpoofPC.exe profile show        показать профиль
//   SpoofPC.exe profile on [seed]   включить подмену
//   SpoofPC.exe profile off         выключить подмену
//
//   SpoofPC.exe events              показать последние события драйвера
//   SpoofPC.exe events clear        очистить журнал событий
//
// Устройство ищется по интерфейсу, а не по имени объекта: так команда не
// зависит от namespace и от количества дисков в системе. Файл открывается на
// чтение и запись: IOCTL профиля требуют FILE_WRITE_DATA, их даёт только
// администратор (SDDL control-device).
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <winioctl.h>
#include <cfgmgr32.h>
#include <strsafe.h>
#include "../driver/identity.h"

// Интерфейсных путей на машине немного, но запас фиксированный: список
// возвращается мультистрокой, а не по одному элементу.
#define SPOOF_PROFILE_LIST_MAX 2048

static HANDLE SpoofProfileOpen(void)
{
    GUID guid = DISKFLT_INTERFACE_GUID;
    wchar_t list[SPOOF_PROFILE_LIST_MAX];
    const wchar_t *path;
    CONFIGRET result;
    HANDLE device = INVALID_HANDLE_VALUE;

    result = CM_Get_Device_Interface_ListW((LPGUID)&guid,
                                           NULL,
                                           list,
                                           _countof(list),
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (result != CR_SUCCESS) {
        LOG_ERROR(L"не удалось перечислить интерфейсы: код %lu", (unsigned long)result);
        return INVALID_HANDLE_VALUE;
    }
    if (list[0] == L'\0') {
        LOG_ERROR(L"канал управления SpoofCore не найден: драйвер не загружен?");
        return INVALID_HANDLE_VALUE;
    }

    for (path = list; *path != L'\0'; path += wcslen(path) + 1) {
        device = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                             OPEN_EXISTING, 0, NULL);
        if (device != INVALID_HANDLE_VALUE) {
            break;
        }
    }

    if (device == INVALID_HANDLE_VALUE) {
        LOG_ERROR(L"канал управления не открылся: ошибка %lu", GetLastError());
    }
    return device;
}

// Сборка загруженного драйвера: без неё после pnputil и перезагрузки не
// отличить новый билд от прежнего - имя файла и каталог одинаковые.
BOOL SpoofQueryDriverBuild(wchar_t *Buffer, size_t Chars)
{
    DISKFLT_VERSION version;
    DWORD returned = 0;
    HANDLE device;
    int wide;

    if (Buffer == NULL || Chars < 2) {
        return FALSE;
    }
    Buffer[0] = L'\0';

    device = SpoofProfileOpen();
    if (device == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    ZeroMemory(&version, sizeof(version));
    if (!DeviceIoControl(device, IOCTL_DISKFLT_QUERY_VERSION, NULL, 0,
                         &version, sizeof(version), &returned, NULL) ||
        returned < sizeof(DISKFLT_VERSION) ||
        version.Size != sizeof(DISKFLT_VERSION) ||
        version.BuildLength == 0 ||
        version.BuildLength > DISKFLT_VERSION_MAX) {
        CloseHandle(device);
        return FALSE;
    }

    wide = MultiByteToWideChar(CP_UTF8, 0, version.Build,
                               (int)version.BuildLength, Buffer, (int)Chars - 1);
    CloseHandle(device);
    if (wide <= 0) {
        Buffer[0] = L'\0';
        return FALSE;
    }
    Buffer[wide] = L'\0';
    return TRUE;
}

// wcstoul с базой 0: seed можно задать и десятичным, и 0x-числом.
static BOOL SpoofProfileParseSeed(const wchar_t *Text, ULONG *Seed)
{
    wchar_t *end = NULL;
    unsigned long value;

    value = wcstoul(Text, &end, 0);
    if (end == Text || *end != L'\0') {
        return FALSE;
    }
    *Seed = (ULONG)value;
    return TRUE;
}

BOOL SpoofCommandProfile(int Argc, wchar_t **Argv)
{
    DISKFLT_PROFILE profile;
    DWORD returned = 0;
    HANDLE device;
    BOOL ok = TRUE;

    if (Argc < 3) {
        LOG_ERROR(L"profile требует show, on или off");
        return FALSE;
    }

    device = SpoofProfileOpen();
    if (device == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    if (_wcsicmp(Argv[2], L"show") == 0) {
        memset(&profile, 0, sizeof(profile));
        if (!DeviceIoControl(device, IOCTL_DISKFLT_QUERY_PROFILE, NULL, 0,
                             &profile, sizeof(profile), &returned, NULL)) {
            LOG_ERROR(L"IOCTL_DISKFLT_QUERY_PROFILE: ошибка %lu", GetLastError());
            ok = FALSE;
        } else if (profile.Size != sizeof(profile)) {
            LOG_ERROR(L"драйвер вернул профиль другого размера: %lu", profile.Size);
            ok = FALSE;
        } else {
            LOG_INFO(L"профиль: %s, seed=0x%08lX",
                     ((profile.Flags & DISKFLT_PROFILE_FLAG_ACTIVE) != 0)
                         ? L"активен" : L"выключен",
                     profile.Seed);
        }
    } else if (_wcsicmp(Argv[2], L"on") == 0) {
        memset(&profile, 0, sizeof(profile));
        profile.Size = (ULONG)sizeof(profile);
        profile.Flags = DISKFLT_PROFILE_FLAG_ACTIVE;
        if (Argc > 3 && !SpoofProfileParseSeed(Argv[3], &profile.Seed)) {
            LOG_ERROR(L"seed не число: \"%s\"", Argv[3]);
            ok = FALSE;
        } else if (!DeviceIoControl(device, IOCTL_DISKFLT_SET_PROFILE,
                                    &profile, sizeof(profile),
                                    NULL, 0, &returned, NULL)) {
            LOG_ERROR(L"IOCTL_DISKFLT_SET_PROFILE: ошибка %lu", GetLastError());
            ok = FALSE;
        } else {
            LOG_INFO(L"профиль включён, seed=0x%08lX: серийники в ответах меняются",
                     profile.Seed);
        }
    } else if (_wcsicmp(Argv[2], L"off") == 0) {
        if (!DeviceIoControl(device, IOCTL_DISKFLT_CLEAR_PROFILE,
                             NULL, 0, NULL, 0, &returned, NULL)) {
            LOG_ERROR(L"IOCTL_DISKFLT_CLEAR_PROFILE: ошибка %lu", GetLastError());
            ok = FALSE;
        } else {
            LOG_INFO(L"профиль выключен: фильтр снова только логирует");
        }
    } else {
        LOG_ERROR(L"profile принимает show, on или off, получено \"%s\"", Argv[2]);
        ok = FALSE;
    }

    CloseHandle(device);
    return ok;
}

// Печатает флаги события словами: по ним видно, был ли профиль включён и
// изменил ли драйвер ответ.
static const wchar_t *SpoofEventFlags(ULONG Flags)
{
    if ((Flags & DISKFLT_EVENT_FLAG_PROFILE) != 0 &&
        (Flags & DISKFLT_EVENT_FLAG_SPOOFED) != 0) {
        return L"подмена";
    }
    if ((Flags & DISKFLT_EVENT_FLAG_PROFILE) != 0) {
        return L"профиль, без правки";
    }
    return L"проброс";
}

BOOL SpoofCommandEvents(int Argc, wchar_t **Argv)
{
    const ULONG capacity = DISKFLT_EVENT_CAPACITY;
    const size_t bytes = sizeof(DISKFLT_EVENTS_HEADER) + capacity * sizeof(DISKFLT_EVENT);
    DISKFLT_EVENTS_HEADER *header;
    const DISKFLT_EVENT *entries;
    DWORD returned = 0;
    HANDLE device;
    BOOL clear = FALSE;
    BOOL ok = TRUE;
    ULONG i;

    if (Argc > 2) {
        if (_wcsicmp(Argv[2], L"clear") == 0) {
            clear = TRUE;
        } else {
            LOG_ERROR(L"events принимает только clear, получено \"%s\"", Argv[2]);
            return FALSE;
        }
    }

    // Журнал сохраняется в файл и сравнивается глазами, а не побайтово, но
    // метки времени в нём только мешают: записи уже пронумерованы.
    SpoofLogSetPlain(TRUE);

    // Сборка в заголовке: иначе непонятно, какой билд эти события записал.
    {
        wchar_t build[SPOOFPC_BUILD_MAX];

        if (SpoofQueryDriverBuild(build, _countof(build))) {
            LOG_INFO(L"сборка драйвера: %s", build);
        } else {
            LOG_INFO(L"сборка драйвера: не прочитана");
        }
    }

    device = SpoofProfileOpen();
    if (device == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    if (clear) {
        if (!DeviceIoControl(device, IOCTL_DISKFLT_CLEAR_EVENTS, NULL, 0,
                             NULL, 0, &returned, NULL)) {
            LOG_ERROR(L"IOCTL_DISKFLT_CLEAR_EVENTS: ошибка %lu", GetLastError());
            ok = FALSE;
        } else {
            LOG_INFO(L"журнал событий очищен");
        }
        CloseHandle(device);
        return ok;
    }

    header = (DISKFLT_EVENTS_HEADER *)malloc(bytes);
    if (header == NULL) {
        LOG_ERROR(L"не удалось выделить буфер под журнал событий");
        CloseHandle(device);
        return FALSE;
    }

    if (!DeviceIoControl(device, IOCTL_DISKFLT_QUERY_EVENTS, NULL, 0,
                         header, (DWORD)bytes, &returned, NULL)) {
        LOG_ERROR(L"IOCTL_DISKFLT_QUERY_EVENTS: ошибка %lu", GetLastError());
        ok = FALSE;
    } else if (returned < sizeof(DISKFLT_EVENTS_HEADER) ||
               header->Returned > capacity) {
        LOG_ERROR(L"драйвер вернул заголовок событий неверного размера: %lu",
                  (unsigned long)returned);
        ok = FALSE;
    } else {
        entries = (const DISKFLT_EVENT *)(header + 1);
        LOG_INFO(L"событий: %lu, вытеснено: %lu, ёмкость: %lu",
                 header->Recorded, header->Dropped, header->Capacity);
        for (i = 0; i < header->Returned; i++) {
            LOG_INFO(L"  %lu ioctl=0x%08lX property=%lu %s serial=\"%S\"",
                     entries[i].Sequence,
                     entries[i].IoControlCode,
                     entries[i].PropertyId,
                     SpoofEventFlags(entries[i].Flags),
                     entries[i].Serial);
        }
        if (header->Returned == 0) {
            LOG_INFO(L"событий нет: драйвер ещё не видел ни одного запроса");
        }
    }

    free(header);
    CloseHandle(device);
    return ok;
}
