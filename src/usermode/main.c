// ---------------------------------------------------------------------------
// main.c - точка входа SpoofPC.exe.
//
// Без аргументов крутится меню, с аргументом выполняется одна команда:
//   install | uninstall | status | profile show|on|off | dump | ata |
//   events | testsigning on | testsigning off | --help
// Коды возврата: 0 - успех, 1 - шаг не выполнен, 2 - неверные аргументы.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <strsafe.h>

static void SpoofUsage(void)
{
    LOG_INFO(L"SpoofPC - установщик фильтра DiskDrive (телеметрия и серийник)");
    LOG_INFO(L"  SpoofPC.exe install             установить фильтр");
    LOG_INFO(L"  SpoofPC.exe uninstall           удалить фильтр и сертификат");
    LOG_INFO(L"  SpoofPC.exe status              показать текущее состояние");
    LOG_INFO(L"  SpoofPC.exe profile show        показать профиль подмены");
    LOG_INFO(L"  SpoofPC.exe profile on [seed]   включить подмену серийника");
    LOG_INFO(L"  SpoofPC.exe profile off         выключить подмену серийника");
    LOG_INFO(L"  SpoofPC.exe events              последние события драйвера");
    LOG_INFO(L"  SpoofPC.exe events clear        очистить журнал событий");
    LOG_INFO(L"  SpoofPC.exe dump                сырые ответы: дескриптор, DUID, VPD 0x80/0x83");
    LOG_INFO(L"  SpoofPC.exe ata                 сырой блок ATA IDENTIFY (0xEC) с проверкой слова 255");
    LOG_INFO(L"  SpoofPC.exe testsigning on      включить тестовый режим");
    LOG_INFO(L"  SpoofPC.exe testsigning off     выключить тестовый режим");
    LOG_INFO(L"  SpoofPC.exe --help              эта справка");
    LOG_INFO(L"  SpoofPC.exe                     интерактивное меню");
    LOG_INFO(L"SpoofCore.sys, .inf, .cat и .cer должны лежать рядом с exe");
}

static BOOL SpoofReadLine(wchar_t *Buffer, size_t Chars)
{
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    DWORD read = 0;

    if (Buffer == NULL || Chars < 2) {
        return FALSE;
    }
    if (input == NULL || input == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    if (!GetConsoleMode(input, &mode)) {
        // Ввод перенаправлен: читаем через CRT, иначе ReadConsoleW не сработает.
        if (fgetws(Buffer, (int)Chars, stdin) == NULL) {
            return FALSE;
        }
    } else {
        if (!ReadConsoleW(input, Buffer, (DWORD)(Chars - 1), &read, NULL)) {
            return FALSE;
        }
        Buffer[read] = L'\0';
        while (read > 0 && (Buffer[read - 1] == L'\r' || Buffer[read - 1] == L'\n')) {
            Buffer[--read] = L'\0';
        }
    }
    return TRUE;
}

static int SpoofMenu(const wchar_t *ExeDir)
{
    wchar_t line[64];
    int result = 0;

    for (;;) {
        LOG_INFO(L"1 status | 2 install | 3 uninstall | 4 testsigning on | "
                 L"5 testsigning off | 0 выход");
        if (!SpoofReadLine(line, _countof(line))) {
            break;
        }

        if (line[0] == L'\0') {
            continue;
        }
        if (line[0] == L'0' || line[0] == L'q' || line[0] == L'Q') {
            break;
        }

        switch (line[0]) {
        case L'1':
            result = SpoofCommandStatus(ExeDir) ? 0 : 1;
            break;
        case L'2':
            result = SpoofCommandInstall(ExeDir) ? 0 : 1;
            break;
        case L'3':
            result = SpoofCommandUninstall(ExeDir) ? 0 : 1;
            break;
        case L'4':
            if (!SpoofIsElevated()) {
                LOG_ERROR(L"нужны права администратора");
                result = 1;
            } else {
                result = SpoofSetTestsigning(TRUE) ? 0 : 1;
            }
            break;
        case L'5':
            if (!SpoofIsElevated()) {
                LOG_ERROR(L"нужны права администратора");
                result = 1;
            } else {
                result = SpoofSetTestsigning(FALSE) ? 0 : 1;
            }
            break;
        default:
            LOG_WARN(L"не понял выбор \"%s\"", line);
            break;
        }
    }
    return result;
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t exePath[MAX_PATH];
    wchar_t exeDir[MAX_PATH];
    wchar_t *slash;
    int result = 0;

    // Лог и консоль в UTF-8: сообщения на русском, журнал читается в notepad.
    (void)SetConsoleOutputCP(CP_UTF8);
    if (!SpoofLogInit()) {
        fprintf(stderr, "SpoofPC: cannot open log under %%ProgramData%%\\SpoofPC\\\n");
    }

    exePath[0] = L'\0';
    if (GetModuleFileNameW(NULL, exePath, _countof(exePath)) == 0) {
        LOG_ERROR(L"GetModuleFileName: ошибка %lu", GetLastError());
        SpoofLogClose();
        return 1;
    }
    (void)StringCchCopyW(exeDir, _countof(exeDir), exePath);
    slash = wcsrchr(exeDir, L'\\');
    if (slash != NULL) {
        *slash = L'\0';
    }

    if (argc <= 1) {
        SpoofUsage();
        result = SpoofMenu(exeDir);
    } else if (_wcsicmp(argv[1], L"--help") == 0 ||
               _wcsicmp(argv[1], L"-h") == 0 ||
               _wcsicmp(argv[1], L"/?") == 0) {
        SpoofUsage();
    } else if (_wcsicmp(argv[1], L"install") == 0) {
        result = SpoofCommandInstall(exeDir) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"uninstall") == 0) {
        result = SpoofCommandUninstall(exeDir) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"status") == 0) {
        result = SpoofCommandStatus(exeDir) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"profile") == 0) {
        result = SpoofCommandProfile(argc, argv) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"events") == 0) {
        result = SpoofCommandEvents(argc, argv) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"dump") == 0) {
        result = SpoofCommandDump(argc, argv) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"ata") == 0) {
        result = SpoofCommandAta(argc, argv) ? 0 : 1;
    } else if (_wcsicmp(argv[1], L"testsigning") == 0) {
        if (argc < 3) {
            LOG_ERROR(L"testsigning требует on или off");
            result = 2;
        } else if (!SpoofIsElevated()) {
            LOG_ERROR(L"нужны права администратора");
            result = 1;
        } else if (_wcsicmp(argv[2], L"on") == 0) {
            result = SpoofSetTestsigning(TRUE) ? 0 : 1;
        } else if (_wcsicmp(argv[2], L"off") == 0) {
            result = SpoofSetTestsigning(FALSE) ? 0 : 1;
        } else {
            LOG_ERROR(L"ожидается on или off, получено \"%s\"", argv[2]);
            result = 2;
        }
    } else {
        LOG_ERROR(L"неизвестная команда \"%s\"", argv[1]);
        SpoofUsage();
        result = 2;
    }

    SpoofLogClose();
    return result;
}
