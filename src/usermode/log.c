// ---------------------------------------------------------------------------
// log.c - журнал установки: %ProgramData%\SpoofPC\install.log плюс эхо в
// консоль. Один и тот же формат в оба места, чтобы по логу можно было
// восстановить, что именно запускалось и с каким кодом возврата.
//
// Файл пишется в UTF-8 (при создании кладём BOM, чтобы notepad и Far не
// угадывали кодировку), консоль переводится в CP_UTF8 в main.c.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <shlobj.h>
#include <knownfolders.h>
#include <strsafe.h>

static HANDLE SpoofLogHandle = INVALID_HANDLE_VALUE;
static BOOL SpoofLogPlain;

static void SpoofOutBytes(const char *Utf8)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    size_t length;

    if (out == NULL || out == INVALID_HANDLE_VALUE || Utf8 == NULL) {
        return;
    }
    length = strlen(Utf8);
    if (length == 0) {
        return;
    }
    WriteFile(out, Utf8, (DWORD)length, &written, NULL);
}

static void SpoofFileBytes(const char *Utf8)
{
    DWORD written = 0;
    size_t length;

    if (SpoofLogHandle == INVALID_HANDLE_VALUE || Utf8 == NULL) {
        return;
    }
    length = strlen(Utf8);
    if (length == 0) {
        return;
    }
    WriteFile(SpoofLogHandle, Utf8, (DWORD)length, &written, NULL);
}

BOOL SpoofLogInit(void)
{
    PWSTR programData = NULL;
    wchar_t directory[MAX_PATH];
    wchar_t path[MAX_PATH];
    LARGE_INTEGER size;
    static const char bom[] = "\xEF\xBB\xBF";

    if (SpoofLogHandle != INVALID_HANDLE_VALUE) {
        return TRUE;
    }

    if (FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramData, 0, NULL, &programData)) ||
        programData == NULL) {
        return FALSE;
    }

    (void)StringCchCopyW(directory, _countof(directory), programData);
    CoTaskMemFree(programData);
    (void)StringCchCatW(directory, _countof(directory), L"\\" SPOOFPC_LOG_DIR);
    (void)StringCchCopyW(path, _countof(path), directory);
    (void)StringCchCatW(path, _countof(path), L"\\" SPOOFPC_LOG_NAME);

    // Каталог создаётся молча: на неудачу полагаться нельзя, CreateFile ниже
    // вернёт настоящую причину.
    CreateDirectoryW(directory, NULL);

    SpoofLogHandle = CreateFileW(path,
                                 FILE_APPEND_DATA,
                                 FILE_SHARE_READ,
                                 NULL,
                                 OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL,
                                 NULL);
    if (SpoofLogHandle == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    size.QuadPart = 0;
    if (GetFileSizeEx(SpoofLogHandle, &size) && size.QuadPart == 0) {
        SpoofFileBytes(bom);
    }
    return TRUE;
}

void SpoofLogClose(void)
{
    if (SpoofLogHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(SpoofLogHandle);
        SpoofLogHandle = INVALID_HANDLE_VALUE;
    }
}

// Вывод данных (dump, events): на экран и в файл идёт только тело строки.
// Метка времени сломала бы побайтовое сравнение двух дампов.
void SpoofLogSetPlain(BOOL Plain)
{
    SpoofLogPlain = Plain;
}

void SpoofLogRaw(const char *Utf8)
{
    if (Utf8 == NULL) {
        return;
    }
    SpoofOutBytes(Utf8);
    SpoofFileBytes(Utf8);
}

void SpoofLogWrite(const wchar_t *Level, const wchar_t *Format, ...)
{
    SYSTEMTIME now;
    wchar_t body[1536];
    wchar_t line[1792];
    char utf8[4096];
    va_list args;

    GetLocalTime(&now);

    va_start(args, Format);
    (void)_vsnwprintf_s(body, _countof(body), _TRUNCATE, Format, args);
    va_end(args);

    (void)StringCchPrintfW(line,
                           _countof(line),
                           L"%04u-%02u-%02u %02u:%02u:%02u [%s] %s\r\n",
                           (unsigned)now.wYear,
                           (unsigned)now.wMonth,
                           (unsigned)now.wDay,
                           (unsigned)now.wHour,
                           (unsigned)now.wMinute,
                           (unsigned)now.wSecond,
                           Level,
                           body);

    if (WideCharToMultiByte(CP_UTF8,
                            0,
                            line,
                            -1,
                            utf8,
                            (int)sizeof(utf8),
                            NULL,
                            NULL) <= 0) {
        return;
    }

    if (SpoofLogPlain) {
        wchar_t plain[1600];
        char plainUtf8[4096];

        (void)StringCchPrintfW(plain, _countof(plain), L"%s\r\n", body);
        (void)WideCharToMultiByte(CP_UTF8, 0, plain, -1, plainUtf8,
                                  (int)sizeof(plainUtf8), NULL, NULL);
        SpoofLogRaw(plainUtf8);
        return;
    }

    SpoofLogRaw(utf8);
}
