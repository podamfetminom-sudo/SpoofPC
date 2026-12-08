// ---------------------------------------------------------------------------
// profile.c - профиль виртуализации идентификаторов накопителя.
//
// Команда говорит с control-device драйвера через IOCTL из identity.h:
//   SpoofPC.exe profile show        показать профиль
//   SpoofPC.exe profile on [seed]   включить подмену
//   SpoofPC.exe profile off         выключить подмену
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
