// ---------------------------------------------------------------------------
// proc.c - запуск sc/pnputil/bcdedit/certutil с pipe на stdout и stderr.
//
// Чтение идёт через PeekNamedPipe с коротким ожиданием, а не блокирующим
// ReadFile: команда работы с драйверами может повиснуть на сломанном стеке, и
// установщик не должен зависать вместе с ней. По истечении таймаута процесс
// снимается, а шаг считается неуспешным.
//
// Вывод отдаётся двумя путями: целиком в буфер вызывающего (для разбора имён
// пакетов) и построчно в журнал (для человека).
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <strsafe.h>

#define SPOOFPROC_POLL_MS     20
#define SPOOFPROC_LINE_MAX    1024

static void SpoofProcEcho(const char *Line, size_t Length)
{
    wchar_t wide[SPOOFPROC_LINE_MAX];
    int converted;

    if (Length == 0) {
        return;
    }
    converted = MultiByteToWideChar(CP_OEMCP, 0, Line, (int)Length,
                                    wide, (int)_countof(wide) - 1);
    if (converted <= 0) {
        converted = MultiByteToWideChar(CP_ACP, 0, Line, (int)Length,
                                        wide, (int)_countof(wide) - 1);
    }
    if (converted <= 0) {
        return;
    }
    wide[converted] = L'\0';
    SpoofLogWrite(L"OUT", L"%s", wide);
}

static void SpoofProcConsume(const char *Data,
                             DWORD Length,
                             char *LineAcc,
                             size_t *LineLen,
                             char *Output,
                             size_t OutputChars,
                             size_t *Used)
{
    DWORD i;

    for (i = 0; i < Length; i++) {
        char ch = Data[i];

        if (Output != NULL && *Used + 1 < OutputChars) {
            Output[*Used] = ch;
            (*Used)++;
            Output[*Used] = '\0';
        }
        if (ch == '\n') {
            SpoofProcEcho(LineAcc, *LineLen);
            *LineLen = 0;
            continue;
        }
        if (*LineLen + 1 < SPOOFPROC_LINE_MAX) {
            LineAcc[*LineLen] = ch;
            (*LineLen)++;
        }
    }
}

BOOL SpoofProcRun(const wchar_t *CommandLine,
                  DWORD TimeoutMs,
                  char *Output,
                  size_t OutputChars,
                  DWORD *ExitCode)
{
    SECURITY_ATTRIBUTES attributes;
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    HANDLE readPipe = NULL;
    HANDLE writePipe = NULL;
    wchar_t *command = NULL;
    char chunk[4096];
    char lineAcc[SPOOFPROC_LINE_MAX];
    size_t lineLen = 0;
    size_t used = 0;
    DWORD started;
    BOOL exited = FALSE;
    BOOL ok = FALSE;
    DWORD code = (DWORD)-1;

    if (ExitCode != NULL) {
        *ExitCode = (DWORD)-1;
    }
    if (Output != NULL && OutputChars > 0) {
        Output[0] = '\0';
    }
    if (CommandLine == NULL) {
        return FALSE;
    }
    lineAcc[0] = '\0';

    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = NULL;
    attributes.bInheritHandle = TRUE;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0)) {
        LOG_ERROR(L"CreatePipe: ошибка %lu", GetLastError());
        return FALSE;
    }
    if (!SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0)) {
        LOG_ERROR(L"SetHandleInformation: ошибка %lu", GetLastError());
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return FALSE;
    }

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = writePipe;
    startup.hStdError = writePipe;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    ZeroMemory(&process, sizeof(process));

    // CreateProcessW правит переданную строку, поэтому нужна своя копия.
    command = _wcsdup(CommandLine);
    if (command == NULL) {
        LOG_ERROR(L"не хватает памяти для командной строки");
        goto cleanup;
    }

    if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &process)) {
        LOG_ERROR(L"не удалось запустить \"%s\": ошибка %lu",
                  CommandLine, GetLastError());
        goto cleanup;
    }

    CloseHandle(writePipe);
    writePipe = NULL;

    started = GetTickCount();
    for (;;) {
        DWORD available = 0;
        DWORD got = 0;

        if (PeekNamedPipe(readPipe, NULL, 0, NULL, &available, NULL) && available > 0) {
            DWORD want = (available < (DWORD)sizeof(chunk)) ? available : (DWORD)sizeof(chunk);

            if (!ReadFile(readPipe, chunk, want, &got, NULL) || got == 0) {
                break;
            }
            SpoofProcConsume(chunk, got, lineAcc, &lineLen,
                             Output, OutputChars, &used);
            continue;
        }

        if (WaitForSingleObject(process.hProcess, SPOOFPROC_POLL_MS) == WAIT_OBJECT_0) {
            // Процесс закрыт: добираем то, что осталось в канале.
            while (PeekNamedPipe(readPipe, NULL, 0, NULL, &available, NULL) &&
                   available > 0) {
                DWORD want = (available < (DWORD)sizeof(chunk)) ?
                             available : (DWORD)sizeof(chunk);

                if (!ReadFile(readPipe, chunk, want, &got, NULL) || got == 0) {
                    break;
                }
                SpoofProcConsume(chunk, got, lineAcc, &lineLen,
                                 Output, OutputChars, &used);
            }
            exited = TRUE;
            break;
        }

        if (TimeoutMs != INFINITE && GetTickCount() - started > TimeoutMs) {
            LOG_ERROR(L"\"%s\" не завершилась за %lu мс, процесс снят",
                      CommandLine, TimeoutMs);
            TerminateProcess(process.hProcess, (UINT)-1);
            break;
        }
    }

    if (lineLen > 0) {
        SpoofProcEcho(lineAcc, lineLen);
    }

    if (!exited) {
        goto cleanup;
    }

    if (!GetExitCodeProcess(process.hProcess, &code)) {
        LOG_ERROR(L"GetExitCodeProcess: ошибка %lu", GetLastError());
        goto cleanup;
    }
    if (ExitCode != NULL) {
        *ExitCode = code;
    }
    ok = TRUE;

cleanup:
    if (writePipe != NULL) {
        CloseHandle(writePipe);
    }
    if (readPipe != NULL) {
        CloseHandle(readPipe);
    }
    if (process.hProcess != NULL) {
        CloseHandle(process.hProcess);
    }
    if (process.hThread != NULL) {
        CloseHandle(process.hThread);
    }
    if (command != NULL) {
        free(command);
    }
    return ok;
}
