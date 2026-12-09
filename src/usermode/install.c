// ---------------------------------------------------------------------------
// install.c - шаги установки, удаления и статуса.
//
// Порядок шагов повторяет README и не переставляется:
//   1 права администратора           5 WinVerifyTrust на sys и cat
//   2 файлы рядом с exe              6 pnputil /add-driver /install
//   3 тестовый режим (testsigning)   7 проверка сервиса SpoofCore
//   4 сертификат в ROOT + TRUSTED_PUBLISHER
//   8 rollback.cmd и итог
//
// Сертификат вносится до проверки подписи: без него WinVerifyTrust на
// self-signed файле честно вернёт CERT_E_UNTRUSTEDROOT.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <strsafe.h>

#define SPOOFINSTALL_TIMEOUT_MS      120000
#define SPOOFINSTALL_SERVICE_POLLS   30
#define SPOOFINSTALL_POLL_SLEEP_MS   500

static char SpoofCmdOutput[SPOOFPC_PROC_OUTPUT_MAX];

static BOOL SpoofFileExists(const wchar_t *Path)
{
    DWORD attributes = GetFileAttributesW(Path);

    return (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

static void SpoofJoinPath(wchar_t *Out, size_t OutChars,
                          const wchar_t *Dir, const wchar_t *Name)
{
    (void)StringCchCopyW(Out, OutChars, Dir);
    (void)StringCchCatW(Out, OutChars, L"\\");
    (void)StringCchCatW(Out, OutChars, Name);
}

static BOOL SpoofContainsNoCase(const char *Haystack, const char *Needle)
{
    size_t needleLength;

    if (Haystack == NULL || Needle == NULL) {
        return FALSE;
    }
    needleLength = strlen(Needle);
    if (needleLength == 0) {
        return FALSE;
    }
    while (*Haystack != '\0') {
        if (_strnicmp(Haystack, Needle, needleLength) == 0) {
            return TRUE;
        }
        Haystack++;
    }
    return FALSE;
}

// Из строки вида "Published Name:     oem12.inf" вытаскивает "oem12.inf".
static BOOL SpoofExtractOemName(const char *Line, char *Out, size_t OutChars)
{
    const char *scan = Line;

    while (*scan != '\0') {
        if (_strnicmp(scan, "oem", 3) == 0) {
            const char *end = scan + 3;

            while (*end >= '0' && *end <= '9') {
                end++;
            }
            if (end > scan + 3 && _strnicmp(end, ".inf", 4) == 0) {
                size_t length = (size_t)(end - scan) + 4;

                if (length < OutChars) {
                    memcpy(Out, scan, length);
                    Out[length] = '\0';
                    return TRUE;
                }
            }
        }
        scan++;
    }
    return FALSE;
}

BOOL SpoofIsElevated(void)
{
    HANDLE token = NULL;
    TOKEN_ELEVATION elevation;
    DWORD size = sizeof(elevation);
    BOOL elevated = FALSE;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        if (GetTokenInformation(token, TokenElevation, &elevation, size, &size)) {
            elevated = (elevation.TokenIsElevated != 0);
        }
        CloseHandle(token);
    }
    return elevated;
}

static BOOL SpoofWideContainsNoCase(const wchar_t *Haystack, const wchar_t *Needle)
{
    size_t needleLength;

    if (Haystack == NULL || Needle == NULL) {
        return FALSE;
    }
    needleLength = wcslen(Needle);
    if (needleLength == 0) {
        return FALSE;
    }
    while (*Haystack != L'\0') {
        if (_wcsnicmp(Haystack, Needle, needleLength) == 0) {
            return TRUE;
        }
        Haystack++;
    }
    return FALSE;
}

// Состояние берётся из Control\SystemStartOptions, а не из вывода bcdedit:
// bcdedit переводит значения ("Да"/"Нет"), а SystemStartOptions содержит
// ASCII-токен TESTSIGNING и не зависит от языка системы. Строка описывает
// текущую загрузку, поэтому сразу после "testsigning on" до перезагрузки
// здесь ещё старое значение - установщик в этом случае и так требует reboot.
BOOL SpoofTestsigningEnabled(BOOL *Enabled)
{
    HKEY key = NULL;
    wchar_t options[4096];
    DWORD size = sizeof(options);
    DWORD type = 0;
    LONG status;

    if (Enabled != NULL) {
        *Enabled = FALSE;
    }

    status = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                           L"SYSTEM\\CurrentControlSet\\Control",
                           0, KEY_QUERY_VALUE, &key);
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegQueryValueExW(key, L"SystemStartOptions", NULL, &type,
                              (LPBYTE)options, &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || type != REG_SZ) {
        return FALSE;
    }
    options[_countof(options) - 1] = L'\0';

    if (SpoofWideContainsNoCase(options, L"TESTSIGNING") && Enabled != NULL) {
        *Enabled = TRUE;
    }
    return TRUE;
}

BOOL SpoofSetTestsigning(BOOL Enable)
{
    DWORD exitCode = 0;
    wchar_t command[64];

    (void)StringCchPrintfW(command, _countof(command), L"bcdedit /set testsigning %s",
                           Enable ? L"on" : L"off");
    LOG_INFO(L"запуск: %s", command);
    if (!SpoofProcRun(command, 30000, SpoofCmdOutput, sizeof(SpoofCmdOutput), &exitCode)) {
        return FALSE;
    }
    if (exitCode != 0) {
        LOG_ERROR(L"bcdedit вернул %lu", exitCode);
        return FALSE;
    }
    LOG_INFO(L"изменение вступит в силу после перезагрузки");
    return TRUE;
}

BOOL SpoofFindPublishedInf(char *Published, size_t PublishedChars)
{
    DWORD exitCode = 0;
    char *line;
    char *next;
    char previous[10][128];
    size_t previousCount = 0;
    size_t i;

    if (Published == NULL || PublishedChars == 0) {
        return FALSE;
    }
    Published[0] = '\0';

    if (!SpoofProcRun(L"pnputil /enum-drivers", 60000,
                      SpoofCmdOutput, sizeof(SpoofCmdOutput), &exitCode) ||
        exitCode != 0) {
        LOG_WARN(L"pnputil /enum-drivers завершился с кодом %lu", exitCode);
        return FALSE;
    }

    // Published Name печатается перед Original Name, поэтому имя пакета ищем
    // не в той же строке, а в нескольких предыдущих: так разбор не зависит от
    // языка вывода.
    for (line = SpoofCmdOutput; line != NULL && *line != '\0'; line = next) {
        next = strchr(line, '\n');
        if (next != NULL) {
            *next = '\0';
            next++;
        }

        if (SpoofContainsNoCase(line, "spoofcore.inf")) {
            for (i = previousCount; i > 0; i--) {
                if (SpoofExtractOemName(previous[i - 1], Published, PublishedChars)) {
                    return TRUE;
                }
            }
            return FALSE;
        }

        if (previousCount == _countof(previous)) {
            memmove(previous[0], previous[1], sizeof(previous[1]) * (_countof(previous) - 1));
            previousCount--;
        }
        (void)StringCchCopyA(previous[previousCount], _countof(previous[0]), line);
        previousCount++;
    }
    return FALSE;
}

BOOL SpoofQueryServiceState(wchar_t *State, size_t StateChars)
{
    DWORD exitCode = 0;
    char *found;

    if (State == NULL || StateChars == 0) {
        return FALSE;
    }
    (void)StringCchCopyW(State, StateChars, L"не зарегистрирован");

    if (!SpoofProcRun(L"sc query SpoofCore", 30000,
                      SpoofCmdOutput, sizeof(SpoofCmdOutput), &exitCode) ||
        exitCode != 0) {
        return FALSE;
    }

    // sc печатает "STATE : 4  RUNNING": берём цифру, она не зависит от локали.
    found = strstr(SpoofCmdOutput, "STATE");
    if (found == NULL) {
        return FALSE;
    }
    found = strchr(found, ':');
    if (found == NULL) {
        return FALSE;
    }
    found++;
    while (*found == ' ' || *found == '\t') {
        found++;
    }

    switch (*found) {
    case '1':
        (void)StringCchCopyW(State, StateChars, L"STOPPED");
        break;
    case '2':
        (void)StringCchCopyW(State, StateChars, L"START_PENDING");
        break;
    case '3':
        (void)StringCchCopyW(State, StateChars, L"STOP_PENDING");
        break;
    case '4':
        (void)StringCchCopyW(State, StateChars, L"RUNNING");
        break;
    case '5':
        (void)StringCchCopyW(State, StateChars, L"CONTINUE_PENDING");
        break;
    case '6':
        (void)StringCchCopyW(State, StateChars, L"PAUSE_PENDING");
        break;
    case '7':
        (void)StringCchCopyW(State, StateChars, L"PAUSED");
        break;
    default:
        (void)StringCchCopyW(State, StateChars, L"неизвестно");
        break;
    }
    return TRUE;
}

// rollback.cmd пишется в каталог exe: там его найдёт человек, который ставил
// драйвер. Скрипт собирается под текущую машину (точное имя oemN.inf и
// thumbprint), поэтому он точнее статического из архива.
static BOOL SpoofWriteRollback(const wchar_t *ExeDir,
                               const char *Published,
                               const wchar_t *Thumbprint)
{
    wchar_t path[MAX_PATH];
    char text[4096];
    char thumbAnsi[SPOOFPC_THUMBPRINT_MAX * 2];
    DWORD written = 0;
    HANDLE file;
    BOOL ok;

    SpoofJoinPath(path, _countof(path), ExeDir, SPOOFPC_ROLLBACK_NAME);

    if (WideCharToMultiByte(CP_ACP, 0, Thumbprint, -1, thumbAnsi,
                            (int)sizeof(thumbAnsi), NULL, NULL) <= 0) {
        thumbAnsi[0] = '\0';
    }

    if (Published != NULL && Published[0] != '\0') {
        (void)StringCchPrintfA(
            text, _countof(text),
            "@echo off\r\n"
            "rem SpoofPC rollback: removes the driver package, its certificate\r\n"
            "rem and switches test signing off. Run as administrator.\r\n"
            "setlocal\r\n"
            "net session >nul 2>&1\r\n"
            "if errorlevel 1 (\r\n"
            "  echo Run this script as administrator.\r\n"
            "  exit /b 1\r\n"
            ")\r\n"
            "echo [+] Removing package %s\r\n"
            "pnputil /delete-driver %s /uninstall /force\r\n"
            "echo [+] Removing service\r\n"
            "sc stop SpoofCore >nul 2>&1\r\n"
            "sc delete SpoofCore >nul 2>&1\r\n"
            "echo [+] Removing profile key (seed, active flag)\r\n"
            "reg delete \"HKLM\\SYSTEM\\CurrentControlSet\\Services\\SpoofCore\\Parameters\" /f >nul 2>&1\r\n"
            "echo [+] Removing certificate %s\r\n"
            "certutil -delstore ROOT %s\r\n"
            "certutil -delstore TrustedPublisher %s\r\n"
            "echo [+] Disabling test signing\r\n"
            "bcdedit /set testsigning off\r\n"
            "echo Done. Reboot to finish.\r\n"
            "pause\r\n",
            Published, Published, thumbAnsi, thumbAnsi, thumbAnsi);
    } else {
        (void)StringCchPrintfA(
            text, _countof(text),
            "@echo off\r\n"
            "rem SpoofPC rollback. The package name was not detected at install\r\n"
            "rem time: run 'pnputil /enum-drivers' and delete the entry whose\r\n"
            "rem Original Name is SpoofCore.inf.\r\n"
            "setlocal\r\n"
            "net session >nul 2>&1\r\n"
            "if errorlevel 1 (\r\n"
            "  echo Run this script as administrator.\r\n"
            "  exit /b 1\r\n"
            ")\r\n"
            "pnputil /enum-drivers\r\n"
            "echo [+] Removing service\r\n"
            "sc stop SpoofCore >nul 2>&1\r\n"
            "sc delete SpoofCore >nul 2>&1\r\n"
            "echo [+] Removing profile key (seed, active flag)\r\n"
            "reg delete \"HKLM\\SYSTEM\\CurrentControlSet\\Services\\SpoofCore\\Parameters\" /f >nul 2>&1\r\n"
            "echo [+] Removing certificate %s\r\n"
            "certutil -delstore ROOT %s\r\n"
            "certutil -delstore TrustedPublisher %s\r\n"
            "echo [+] Disabling test signing\r\n"
            "bcdedit /set testsigning off\r\n"
            "echo Done. Reboot to finish.\r\n"
            "pause\r\n",
            thumbAnsi, thumbAnsi, thumbAnsi);
    }

    file = CreateFileW(path, GENERIC_WRITE, 0, NULL,
                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        LOG_ERROR(L"не удалось создать %s: ошибка %lu", path, GetLastError());
        return FALSE;
    }
    ok = WriteFile(file, text, (DWORD)strlen(text), &written, NULL) &&
         written == (DWORD)strlen(text);
    CloseHandle(file);

    if (!ok) {
        LOG_ERROR(L"не удалось записать %s", path);
        return FALSE;
    }
    LOG_INFO(L"rollback: %s", path);
    return TRUE;
}

BOOL SpoofCommandInstall(const wchar_t *ExeDir)
{
    wchar_t sysPath[MAX_PATH];
    wchar_t infPath[MAX_PATH];
    wchar_t catPath[MAX_PATH];
    wchar_t cerPath[MAX_PATH];
    wchar_t thumb[SPOOFPC_THUMBPRINT_MAX];
    wchar_t reason[SPOOFPC_REASON_MAX];
    wchar_t state[64];
    wchar_t command[2 * MAX_PATH];
    char published[MAX_PATH];
    DWORD exitCode = 0;
    BOOL testsigning = FALSE;
    BOOL rebootNeeded = FALSE;
    BOOL missing = FALSE;
    int attempt;

    thumb[0] = L'\0';
    published[0] = '\0';

    LOG_STEP(L"1/8 права администратора");
    if (!SpoofIsElevated()) {
        LOG_ERROR(L"нужны права администратора: закрой и запусти exe заново "
                  L"через \"Запуск от имени администратора\"");
        return FALSE;
    }
    LOG_INFO(L"проверка пройдена");

    LOG_STEP(L"2/8 файлы рядом с exe");
    SpoofJoinPath(sysPath, _countof(sysPath), ExeDir, SPOOFPC_SYS_NAME);
    SpoofJoinPath(infPath, _countof(infPath), ExeDir, SPOOFPC_INF_NAME);
    SpoofJoinPath(catPath, _countof(catPath), ExeDir, SPOOFPC_CAT_NAME);
    SpoofJoinPath(cerPath, _countof(cerPath), ExeDir, SPOOFPC_CER_NAME);
    if (!SpoofFileExists(sysPath)) {
        LOG_ERROR(L"нет %s", sysPath);
        missing = TRUE;
    }
    if (!SpoofFileExists(infPath)) {
        LOG_ERROR(L"нет %s", infPath);
        missing = TRUE;
    }
    if (!SpoofFileExists(catPath)) {
        LOG_ERROR(L"нет %s", catPath);
        missing = TRUE;
    }
    if (!SpoofFileExists(cerPath)) {
        LOG_ERROR(L"нет %s", cerPath);
        missing = TRUE;
    }
    if (missing) {
        LOG_ERROR(L"распакуй архив целиком, exe ищет файлы рядом с собой");
        return FALSE;
    }
    LOG_INFO(L"sys, inf, cat и cer на месте");

    LOG_STEP(L"3/8 тестовый режим");
    if (!SpoofTestsigningEnabled(&testsigning)) {
        LOG_WARN(L"не удалось прочитать bcdedit: считаю тестовый режим выключенным");
        testsigning = FALSE;
    }
    if (testsigning) {
        LOG_INFO(L"testsigning уже включён");
    } else {
        if (!SpoofSetTestsigning(TRUE)) {
            return FALSE;
        }
        rebootNeeded = TRUE;
    }

    LOG_STEP(L"4/8 сертификат в LocalMachine\\ROOT и TRUSTED_PUBLISHER");
    if (!SpoofCertImport(cerPath, thumb, _countof(thumb))) {
        LOG_ERROR(L"сертификат не установлен, подпись проверять нечем");
        return FALSE;
    }

    LOG_STEP(L"5/8 подпись sys и cat");
    if (!SpoofVerifyFile(sysPath, reason, _countof(reason))) {
        LOG_ERROR(L"%s: %s", SPOOFPC_SYS_NAME, reason);
        return FALSE;
    }
    LOG_INFO(L"%s: подпись в порядке", SPOOFPC_SYS_NAME);
    // .cat - каталог (PKCS#7), WinVerifyTrust с WTD_CHOICE_FILE его не
    // проверяет (TRUST_E_NOSIGNATURE); подпись каталога проверяет pnputil
    // на шаге 6/8. Здесь доверяем pnputil и не блокируем установку.
    LOG_INFO(L"%s: каталог, проверка подписи - на шаге pnputil", SPOOFPC_CAT_NAME);

    LOG_STEP(L"6/8 установка пакета через pnputil");
    (void)StringCchPrintfW(command, _countof(command),
                           L"pnputil /add-driver \"%s\" /install", infPath);
    LOG_INFO(L"запуск: %s", command);
    if (!SpoofProcRun(command, SPOOFINSTALL_TIMEOUT_MS,
                      SpoofCmdOutput, sizeof(SpoofCmdOutput), &exitCode)) {
        LOG_ERROR(L"pnputil не выполнился");
        return FALSE;
    }
    if (exitCode != 0) {
        LOG_ERROR(L"pnputil вернул %lu, пакет не установлен", exitCode);
        return FALSE;
    }
    LOG_INFO(L"pnputil завершился успешно");

    LOG_STEP(L"7/8 сервис SpoofCore");
    if (SpoofFindPublishedInf(published, _countof(published))) {
        LOG_INFO(L"пакет в системе: %hs", published);
    } else {
        LOG_WARN(L"имя oemN.inf не найдено: пакет мог не встать");
    }
    for (attempt = 0; attempt < SPOOFINSTALL_SERVICE_POLLS; attempt++) {
        if (SpoofQueryServiceState(state, _countof(state)) &&
            wcscmp(state, L"RUNNING") == 0) {
            break;
        }
        Sleep(SPOOFINSTALL_POLL_SLEEP_MS);
    }
    if (wcscmp(state, L"RUNNING") == 0) {
        LOG_INFO(L"сервис в состоянии RUNNING");
    } else {
        LOG_WARN(L"сервис в состоянии %s: скорее всего нужна перезагрузка", state);
        rebootNeeded = TRUE;
    }

    LOG_STEP(L"8/8 откат и итог");
    if (!SpoofWriteRollback(ExeDir, published, thumb)) {
        LOG_WARN(L"файл отката не создан, но установка уже выполнена");
    }
    if (rebootNeeded) {
        LOG_WARN(L"перезагрузи машину, чтобы фильтр встал в стек дисков");
    } else {
        LOG_INFO(L"установка завершена");
    }
    LOG_INFO(L"журнал: %%ProgramData%%\\SpoofPC\\install.log");
    return TRUE;
}

BOOL SpoofCommandUninstall(const wchar_t *ExeDir)
{
    wchar_t cerPath[MAX_PATH];
    wchar_t thumb[SPOOFPC_THUMBPRINT_MAX];
    wchar_t command[2 * MAX_PATH];
    char published[MAX_PATH];
    DWORD exitCode = 0;

    published[0] = '\0';
    thumb[0] = L'\0';

    LOG_STEP(L"1/5 права администратора");
    if (!SpoofIsElevated()) {
        LOG_ERROR(L"нужны права администратора");
        return FALSE;
    }
    LOG_INFO(L"проверка пройдена");

    LOG_STEP(L"2/5 удаление пакета из driver store");
    if (SpoofFindPublishedInf(published, _countof(published))) {
        (void)StringCchPrintfW(command, _countof(command),
                               L"pnputil /delete-driver %hs /uninstall /force",
                               published);
        LOG_INFO(L"запуск: %s", command);
        if (!SpoofProcRun(command, SPOOFINSTALL_TIMEOUT_MS,
                          SpoofCmdOutput, sizeof(SpoofCmdOutput), &exitCode)) {
            LOG_ERROR(L"pnputil не выполнился");
            return FALSE;
        }
        if (exitCode != 0) {
            LOG_ERROR(L"pnputil вернул %lu, пакет не удалён", exitCode);
            return FALSE;
        }
        LOG_INFO(L"пакет %hs удалён", published);
    } else {
        LOG_INFO(L"пакета SpoofCore.inf в driver store нет");
    }

    LOG_STEP(L"3/5 сервис");
    (void)StringCchPrintfW(command, _countof(command), L"sc delete %s",
                           SPOOFPC_SERVICE_NAME);
    if (SpoofProcRun(command, 30000, SpoofCmdOutput, sizeof(SpoofCmdOutput), &exitCode) &&
        exitCode == 0) {
        LOG_INFO(L"сервис %s удалён", SPOOFPC_SERVICE_NAME);
    } else {
        LOG_INFO(L"сервиса %s нет или он уже удалён", SPOOFPC_SERVICE_NAME);
    }

    LOG_STEP(L"4/5 сертификат");
    SpoofJoinPath(cerPath, _countof(cerPath), ExeDir, SPOOFPC_CER_NAME);
    if (SpoofFileExists(cerPath) &&
        SpoofCertThumbprintFromFile(cerPath, thumb, _countof(thumb))) {
        if (!SpoofCertRemove(thumb)) {
            LOG_WARN(L"сертификат удалён не полностью, проверь хранилища вручную");
        }
    } else {
        LOG_WARN(L"рядом с exe нет %s: удали сертификат вручную через certlm.msc",
                 SPOOFPC_CER_NAME);
    }

    LOG_STEP(L"5/5 итог");
    LOG_INFO(L"тестовый режим не выключал: если он больше не нужен, "
             L"выполни testsigning off");

    LOG_INFO(L"удаление завершено, журнал: %%ProgramData%%\\SpoofPC\\install.log");
    return TRUE;
}

BOOL SpoofCommandStatus(const wchar_t *ExeDir)
{
    wchar_t path[MAX_PATH];
    wchar_t state[64];
    wchar_t thumb[SPOOFPC_THUMBPRINT_MAX];
    char published[MAX_PATH];
    BOOL testsigning = FALSE;
    BOOL haveTestsigning;
    BOOL elevated = SpoofIsElevated();

    LOG_INFO(L"права администратора: %s", elevated ? L"да" : L"нет");
    LOG_INFO(L"каталог exe: %s", ExeDir);

    haveTestsigning = SpoofTestsigningEnabled(&testsigning);
    if (haveTestsigning) {
        LOG_INFO(L"тестовый режим: %s", testsigning ? L"включён" : L"выключен");
    } else {
        LOG_WARN(L"тестовый режим: состояние bcdedit не прочитано");
    }

    if (SpoofFindPublishedInf(published, _countof(published))) {
        LOG_INFO(L"пакет в driver store: %hs", published);
    } else {
        LOG_INFO(L"пакет в driver store: не найден");
    }

    if (SpoofQueryServiceState(state, _countof(state))) {
        LOG_INFO(L"сервис %s: %s", SPOOFPC_SERVICE_NAME, state);
    } else {
        LOG_INFO(L"сервис %s: не зарегистрирован", SPOOFPC_SERVICE_NAME);
    }

    // Сборка загруженного образа и время файла в системе: по ним видно, тот ли
    // билд работает и тот ли лежит на диске (образ обновляется после
    // перезагрузки, файл - сразу).
    {
        wchar_t build[SPOOFPC_BUILD_MAX];
        WIN32_FILE_ATTRIBUTE_DATA info;

        if (SpoofQueryDriverBuild(build, _countof(build))) {
            LOG_INFO(L"загруженный драйвер: сборка %s", build);
        } else {
            LOG_INFO(L"загруженный драйвер: сборка не прочитана "
                     L"(сервис не запущен или билд без версии)");
        }

        if (ExpandEnvironmentStringsW(
                L"%SystemRoot%\\System32\\drivers\\" SPOOFPC_SYS_NAME,
                path, _countof(path)) != 0 &&
            GetFileAttributesExW(path, GetFileExInfoStandard, &info)) {
            SYSTEMTIME local;

            if (FileTimeToSystemTime(&info.ftLastWriteTime, &local)) {
                LOG_INFO(L"%s в системе: %04u-%02u-%02u %02u:%02u:%02u UTC",
                         SPOOFPC_SYS_NAME,
                         (unsigned)local.wYear,
                         (unsigned)local.wMonth,
                         (unsigned)local.wDay,
                         (unsigned)local.wHour,
                         (unsigned)local.wMinute,
                         (unsigned)local.wSecond);
            }
        } else {
            LOG_INFO(L"%s в системе: не найден", SPOOFPC_SYS_NAME);
        }
    }

    SpoofJoinPath(path, _countof(path), ExeDir, SPOOFPC_SYS_NAME);
    LOG_INFO(L"%s рядом с exe: %s", SPOOFPC_SYS_NAME,
             SpoofFileExists(path) ? L"есть" : L"нет");
    SpoofJoinPath(path, _countof(path), ExeDir, SPOOFPC_INF_NAME);
    LOG_INFO(L"%s рядом с exe: %s", SPOOFPC_INF_NAME,
             SpoofFileExists(path) ? L"есть" : L"нет");
    SpoofJoinPath(path, _countof(path), ExeDir, SPOOFPC_CAT_NAME);
    LOG_INFO(L"%s рядом с exe: %s", SPOOFPC_CAT_NAME,
             SpoofFileExists(path) ? L"есть" : L"нет");
    SpoofJoinPath(path, _countof(path), ExeDir, SPOOFPC_CER_NAME);
    LOG_INFO(L"%s рядом с exe: %s", SPOOFPC_CER_NAME,
             SpoofFileExists(path) ? L"есть" : L"нет");

    thumb[0] = L'\0';
    SpoofJoinPath(path, _countof(path), ExeDir, SPOOFPC_CER_NAME);
    if (SpoofFileExists(path) &&
        SpoofCertThumbprintFromFile(path, thumb, _countof(thumb))) {
        LOG_INFO(L"сертификат %s в LocalMachine: %s", thumb,
                 SpoofCertIsInstalled(thumb) ? L"есть" : L"нет");
    } else {
        LOG_INFO(L"сертификат: проверить нельзя, %s рядом с exe нет",
                 SPOOFPC_CER_NAME);
    }

    return TRUE;
}
