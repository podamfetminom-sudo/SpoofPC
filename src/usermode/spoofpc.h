// ---------------------------------------------------------------------------
// spoofpc.h - общие объявления CLI-установщика SpoofPC (x64, /MT, консоль).
//
// Установщик делает ровно то, что описано в README: включает тестовый режим,
// кладёт сертификат в LocalMachine\ROOT и TRUSTED_PUBLISHER, проверяет подписи
// sys/cat и ставит пакет через pnputil. Ни один шаг не трогает чужие пакеты
// и чужие сертификаты: работаем только с SpoofCore.* и своим thumbprint.
// ---------------------------------------------------------------------------

#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define SPOOFPC_SERVICE_NAME     L"SpoofCore"
#define SPOOFPC_SYS_NAME         L"SpoofCore.sys"
#define SPOOFPC_INF_NAME         L"SpoofCore.inf"
#define SPOOFPC_CAT_NAME         L"SpoofCore.cat"
#define SPOOFPC_CER_NAME         L"SpoofCore.cer"
#define SPOOFPC_EXE_NAME         L"SpoofPC.exe"
#define SPOOFPC_LOG_DIR          L"SpoofPC"
#define SPOOFPC_LOG_NAME         L"install.log"
#define SPOOFPC_ROLLBACK_NAME    L"rollback.cmd"

// Пределы буферов: pnputil /enum-drivers на большом хосте печатает десятки
// килобайт, поэтому читаем с запасом, но фиксированно.
#define SPOOFPC_PROC_OUTPUT_MAX  (64 * 1024)
// Строка сборки драйвера: дата и время, которые он сообщает сам.
#define SPOOFPC_BUILD_MAX        64
#define SPOOFPC_THUMBPRINT_MAX   64
#define SPOOFPC_REASON_MAX       256

// log.c
BOOL SpoofLogInit(void);
void SpoofLogClose(void);
void SpoofLogWrite(const wchar_t *Level, const wchar_t *Format, ...);
void SpoofLogRaw(const char *Utf8);
// dump и events печатают данные без метки времени: иначе побайтовое
// сравнение двух дампов всегда даёт различия.
void SpoofLogSetPlain(BOOL Plain);

#define LOG_INFO(...)  SpoofLogWrite(L"INFO", __VA_ARGS__)
#define LOG_STEP(...)  SpoofLogWrite(L"STEP", __VA_ARGS__)
#define LOG_WARN(...)  SpoofLogWrite(L"WARN", __VA_ARGS__)
#define LOG_ERROR(...) SpoofLogWrite(L"ERROR", __VA_ARGS__)

// proc.c: запуск команды с перехватом stdout/stderr, ожидание и код возврата.
BOOL SpoofProcRun(const wchar_t *CommandLine,
                  DWORD TimeoutMs,
                  char *Output,
                  size_t OutputChars,
                  DWORD *ExitCode);

// cert.c
BOOL SpoofCertThumbprintFromFile(const wchar_t *CerPath,
                                 wchar_t *Thumbprint,
                                 size_t ThumbChars);
BOOL SpoofCertImport(const wchar_t *CerPath,
                     wchar_t *Thumbprint,
                     size_t ThumbChars);
BOOL SpoofCertIsInstalled(const wchar_t *Thumbprint);
BOOL SpoofCertRemove(const wchar_t *Thumbprint);

// verify.c
BOOL SpoofVerifyFile(const wchar_t *Path, wchar_t *Reason, size_t ReasonChars);

// profile.c: профиль подмены через канал управления драйвера.
BOOL SpoofCommandProfile(int Argc, wchar_t **Argv);

// profile.c: кольцевой буфер событий драйвера (что именно читают потребители).
BOOL SpoofCommandEvents(int Argc, wchar_t **Argv);

// profile.c: сборка загруженного драйвера через IOCTL_DISKFLT_QUERY_VERSION.
// FALSE - сервис не отвечает (не запущен или старая версия без IOCTL).
BOOL SpoofQueryDriverBuild(wchar_t *Buffer, size_t Chars);

// dump.c: сырые ответы диска - дескриптор, DUID и VPD 0x80/0x83.
BOOL SpoofCommandDump(int Argc, wchar_t **Argv);

// ata.c: сырой блок IDENTIFY DEVICE (0xEC) с каждого диска.
BOOL SpoofCommandAta(int Argc, wchar_t **Argv);

// install.c
BOOL SpoofIsElevated(void);
BOOL SpoofTestsigningEnabled(BOOL *Enabled);
BOOL SpoofSetTestsigning(BOOL Enable);
BOOL SpoofFindPublishedInf(char *Published, size_t PublishedChars);
BOOL SpoofQueryServiceState(wchar_t *State, size_t StateChars);
BOOL SpoofCommandInstall(const wchar_t *ExeDir);
BOOL SpoofCommandUninstall(const wchar_t *ExeDir);
BOOL SpoofCommandStatus(const wchar_t *ExeDir);
