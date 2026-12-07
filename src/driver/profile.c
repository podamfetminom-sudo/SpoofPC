#include <ntddk.h>
#include <ntstrsafe.h>

/* Структура состояния модуля */
typedef struct _STATE {
    ULONG Version;
    ULONG Flags;
    ULONG Pid;
    ULONG Reserved;
    WCHAR Text[40];
} STATE;

/* Глобальное состояние и спинлок для синхронизации */
static STATE g_State;
static KSPIN_LOCK g_Lock;

/* Инициализация: спинлок, обнуление, версия 1 */
VOID StateInit(VOID)
{
    KeInitializeSpinLock(&g_Lock);
    RtlZeroMemory(&g_State, sizeof(g_State));
    g_State.Version = 1;
}

/* Снимок состояния под спинлоком */
VOID StateSnapshot(STATE *Out)
{
    KIRQL irql;

    KeAcquireSpinLock(&g_Lock, &irql);
    *Out = g_State;
    KeReleaseSpinLock(&g_Lock, irql);
}

/* Применение нового состояния */
NTSTATUS StateApply(const STATE *In)
{
    KIRQL irql;

    if (In == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (In->Version != 1) {
        return STATUS_REVISION_MISMATCH;
    }

    KeAcquireSpinLock(&g_Lock, &irql);
    g_State.Flags = In->Flags;
    g_State.Pid = In->Pid;
    g_State.Text[39] = 0;
    RtlStringCchCopyW(g_State.Text, 40, In->Text);
    KeReleaseSpinLock(&g_Lock, irql);

    return STATUS_SUCCESS;
}

/* Активность состояния для заданного PID */
BOOLEAN StateActive(ULONG Pid)
{
    KIRQL irql;
    BOOLEAN active;

    KeAcquireSpinLock(&g_Lock, &irql);
    active = ((g_State.Flags & 1) != 0) &&
             (g_State.Text[0] != 0) &&
             (g_State.Pid == 0 || g_State.Pid == Pid);
    KeReleaseSpinLock(&g_Lock, irql);

    return active;
}
