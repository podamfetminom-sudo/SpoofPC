#include "spoofpc.h"
#include "..\\driver\\identity.h"
#include <strsafe.h>

static void PrintEvent(const SPOOF_EVENT *event)
{
    FILETIME ft;
    SYSTEMTIME st;
    ft.dwLowDateTime = event->Timestamp.LowPart;
    ft.dwHighDateTime = event->Timestamp.HighPart;
    if (!FileTimeToSystemTime(&ft, &st)) {
        ZeroMemory(&st, sizeof(st));
    }
    wprintf(L"%04u-%02u-%02u %02u:%02u:%02u seq=%lld pid=%lu tid=%lu "
            L"device=%lu ioctl=0x%08lX source=%u status=0x%08lX info=%llu serial=%S\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            event->Sequence, event->ProcessId, event->ThreadId,
            event->DeviceNumber, event->IoControlCode, event->Source,
            (ULONG)event->Status, (unsigned long long)event->Information,
            event->Original);
}

BOOL SpoofEventsPrint(void)
{
    HANDLE device;
    SPOOF_EVENT_QUERY query;
    SPOOF_EVENT events[SPOOFPC_EVENT_BATCH];
    DWORD returned = 0;
    BOOL ok;
    ULONG i;

    device = CreateFileW(SPOOF_CTL_WIN32, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        LOG_ERROR(L"не удалось открыть control device: %lu", GetLastError());
        return FALSE;
    }
    ZeroMemory(&query, sizeof(query));
    query.Version = SPOOF_PROTOCOL_VERSION;
    query.Capacity = SPOOFPC_EVENT_BATCH;
    ok = DeviceIoControl(device, SPOOF_IOCTL_QUERY_EVENTS, &query, sizeof(query),
                         events, sizeof(events), &returned, NULL);
    if (!ok) {
        LOG_ERROR(L"QUERY_EVENTS: ошибка %lu", GetLastError());
        CloseHandle(device);
        return FALSE;
    }
    if (returned == 0) {
        LOG_INFO(L"событий нет");
    } else {
        for (i = 0; i < returned / sizeof(SPOOF_EVENT); i++) {
            PrintEvent(&events[i]);
        }
    }
    CloseHandle(device);
    return TRUE;
}
