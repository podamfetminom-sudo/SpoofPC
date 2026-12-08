// ---------------------------------------------------------------------------
// identity.c - состояние профиля виртуализации идентификаторов.
//
// Профиль один на всю машину: включена ли подмена и с какой солью. Читают его
// dispatch-рутины (план подмены), выставляют - IOCTL канала управления и
// DriverEntry, поэтому состояние живёт под KSPIN_LOCK, а наружу отдаётся
// копией фиксированного размера: ни в чтении, ни в записи нет выделений
// памяти и нет вызовов, требующих пассивного уровня.
//
// Seed и признак активности переживают перезагрузку: они лежат в
// HKLM\SYSTEM\CurrentControlSet\Services\SpoofCore\Parameters. Иначе
// "детерминированность после перезагрузки" держалась бы только на памяти
// процесса, который включал профиль.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include "identity.h"

#define DISKFLT_IDENTITY_TAG "[SpoofPC:Identity] "

// Путь ключа сервиса + "\Parameters" с запасом: длина ключа сервиса
// ограничена реестром, 260 символов хватает с большим избытком.
#define DISKFLT_REGISTRY_MAX_CHARS 260
#define DISKFLT_REGISTRY_PARAMETERS L"\\Parameters"
#define DISKFLT_REGISTRY_ACTIVE     L"Active"
#define DISKFLT_REGISTRY_SEED       L"Seed"

static KSPIN_LOCK DiskFltIdentityLock;
static DISKFLT_PROFILE DiskFltIdentityProfile;

// Копия пути, а не PUNICODE_STRING из DriverEntry: буфер аргумента живёт не
// дольше загрузки драйвера, а сохранять профиль нужно и позже.
static WCHAR DiskFltIdentityKeyPath[DISKFLT_REGISTRY_MAX_CHARS];
static USHORT DiskFltIdentityKeyPathBytes;

// ---------------------------------------------------------------------------
// Состояние профиля
// ---------------------------------------------------------------------------

VOID DiskFltIdentityInitialize(
    _In_opt_ PUNICODE_STRING RegistryPath)
{
    const ULONG tailBytes = (ULONG)(sizeof(DISKFLT_REGISTRY_PARAMETERS) - sizeof(WCHAR));

    KeInitializeSpinLock(&DiskFltIdentityLock);
    RtlZeroMemory(&DiskFltIdentityProfile, sizeof(DiskFltIdentityProfile));
    DiskFltIdentityProfile.Size = (ULONG)sizeof(DISKFLT_PROFILE);
    DiskFltIdentityKeyPathBytes = 0;

    if (RegistryPath == NULL || RegistryPath->Buffer == NULL) {
        DbgPrint(DISKFLT_IDENTITY_TAG "registry path не передан: "
                 "профиль не сохраняется\n");
        return;
    }
    if ((ULONG)RegistryPath->Length + tailBytes + sizeof(WCHAR) >
        sizeof(DiskFltIdentityKeyPath)) {
        DbgPrint(DISKFLT_IDENTITY_TAG "registry path слишком длинный: "
                 "профиль не сохраняется\n");
        return;
    }

    RtlCopyMemory(DiskFltIdentityKeyPath, RegistryPath->Buffer, RegistryPath->Length);
    RtlCopyMemory((PUCHAR)DiskFltIdentityKeyPath + RegistryPath->Length,
                  DISKFLT_REGISTRY_PARAMETERS,
                  sizeof(DISKFLT_REGISTRY_PARAMETERS));
    DiskFltIdentityKeyPathBytes = (USHORT)(RegistryPath->Length + tailBytes);
}

VOID DiskFltIdentitySnapshot(
    _Out_ PDISKFLT_PROFILE Profile)
{
    KIRQL irql;

    if (Profile == NULL) {
        return;
    }

    KeAcquireSpinLock(&DiskFltIdentityLock, &irql);
    *Profile = DiskFltIdentityProfile;
    KeReleaseSpinLock(&DiskFltIdentityLock, irql);
}

NTSTATUS DiskFltIdentitySetProfile(
    _In_ const DISKFLT_PROFILE *Profile)
{
    KIRQL irql;

    if (Profile == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    // Size - это версия раскладки: чужая структура не читается по полям.
    if (Profile->Size != sizeof(DISKFLT_PROFILE)) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Profile->Flags & ~DISKFLT_PROFILE_FLAGS_ALL) != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&DiskFltIdentityLock, &irql);
    DiskFltIdentityProfile.Size = (ULONG)sizeof(DISKFLT_PROFILE);
    DiskFltIdentityProfile.Flags = Profile->Flags & DISKFLT_PROFILE_FLAGS_ALL;
    DiskFltIdentityProfile.Seed = Profile->Seed;
    KeReleaseSpinLock(&DiskFltIdentityLock, irql);
    return STATUS_SUCCESS;
}

VOID DiskFltIdentityClearProfile(VOID)
{
    KIRQL irql;

    KeAcquireSpinLock(&DiskFltIdentityLock, &irql);
    DiskFltIdentityProfile.Size = (ULONG)sizeof(DISKFLT_PROFILE);
    DiskFltIdentityProfile.Flags = 0;
    DiskFltIdentityProfile.Seed = 0;
    KeReleaseSpinLock(&DiskFltIdentityLock, irql);
}

// ---------------------------------------------------------------------------
// Реестр: HKLM\SYSTEM\CurrentControlSet\Services\SpoofCore\Parameters
// ---------------------------------------------------------------------------

static VOID DiskFltIdentityBuildKeyPath(
    _Out_ PUNICODE_STRING Path,
    _Out_ POBJECT_ATTRIBUTES Attributes)
{
    Path->Buffer = DiskFltIdentityKeyPath;
    Path->Length = DiskFltIdentityKeyPathBytes;
    Path->MaximumLength = DiskFltIdentityKeyPathBytes;

    // OBJ_KERNEL_HANDLE: хэндл не должен утечь в процесс, который прислал
    // IOCTL, иначе его можно закрыть снаружи.
    InitializeObjectAttributes(Attributes,
                               Path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL,
                               NULL);
}

static BOOLEAN DiskFltIdentityReadValue(
    _In_ HANDLE Key,
    _In_ PCWSTR Name,
    _Out_ PULONG Value)
{
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    UNICODE_STRING name;
    ULONG length = 0;
    NTSTATUS status;

    RtlInitUnicodeString(&name, Name);
    status = ZwQueryValueKey(Key,
                             &name,
                             KeyValuePartialInformation,
                             info,
                             sizeof(buffer),
                             &length);
    if (!NT_SUCCESS(status) ||
        info->Type != REG_DWORD ||
        info->DataLength != sizeof(ULONG)) {
        return FALSE;
    }

    RtlCopyMemory(Value, info->Data, sizeof(ULONG));
    return TRUE;
}

static NTSTATUS DiskFltIdentityWriteValue(
    _In_ HANDLE Key,
    _In_ PCWSTR Name,
    _In_ ULONG Value)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, Name);
    return ZwSetValueKey(Key, &name, 0, REG_DWORD, &Value, sizeof(Value));
}

VOID DiskFltIdentityLoad(VOID)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    ULONG active = 0;
    ULONG seed = 0;
    KIRQL irql;
    NTSTATUS status;

    if (DiskFltIdentityKeyPathBytes == 0) {
        return;
    }

    DiskFltIdentityBuildKeyPath(&path, &attributes);
    status = ZwOpenKey(&key, KEY_READ, &attributes);
    if (!NT_SUCCESS(status)) {
        // Первый запуск: ключа Parameters ещё нет, профиль остаётся выключенным.
        return;
    }

    (void)DiskFltIdentityReadValue(key, DISKFLT_REGISTRY_ACTIVE, &active);
    (void)DiskFltIdentityReadValue(key, DISKFLT_REGISTRY_SEED, &seed);
    ZwClose(key);

    KeAcquireSpinLock(&DiskFltIdentityLock, &irql);
    DiskFltIdentityProfile.Size = (ULONG)sizeof(DISKFLT_PROFILE);
    DiskFltIdentityProfile.Flags = (active != 0) ? DISKFLT_PROFILE_FLAG_ACTIVE : 0;
    DiskFltIdentityProfile.Seed = seed;
    KeReleaseSpinLock(&DiskFltIdentityLock, irql);

    DbgPrint(DISKFLT_IDENTITY_TAG "profile loaded: active=%lu seed=0x%08lX\n",
             active, seed);
}

VOID DiskFltIdentityPersist(VOID)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    DISKFLT_PROFILE profile;
    KIRQL irql;
    NTSTATUS status;

    if (DiskFltIdentityKeyPathBytes == 0) {
        return;
    }
    // ZwCreateKey/ZwSetValueKey требуют пассивного уровня. Подмена от этого не
    // зависит, поэтому при другом IRQL просто не сохраняем.
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        DbgPrint(DISKFLT_IDENTITY_TAG "profile не сохранён: irql=%lu\n",
                 (ULONG)KeGetCurrentIrql());
        return;
    }

    KeAcquireSpinLock(&DiskFltIdentityLock, &irql);
    profile = DiskFltIdentityProfile;
    KeReleaseSpinLock(&DiskFltIdentityLock, irql);

    DiskFltIdentityBuildKeyPath(&path, &attributes);
    status = ZwCreateKey(&key,
                         KEY_SET_VALUE,
                         &attributes,
                         0,
                         NULL,
                         REG_OPTION_NON_VOLATILE,
                         NULL);
    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_IDENTITY_TAG "profile не сохранён: "
                 "ZwCreateKey 0x%08lX\n", status);
        return;
    }

    status = DiskFltIdentityWriteValue(key,
                                       DISKFLT_REGISTRY_ACTIVE,
                                       (profile.Flags & DISKFLT_PROFILE_FLAG_ACTIVE) ? 1 : 0);
    if (NT_SUCCESS(status)) {
        status = DiskFltIdentityWriteValue(key, DISKFLT_REGISTRY_SEED, profile.Seed);
    }
    ZwClose(key);

    if (!NT_SUCCESS(status)) {
        DbgPrint(DISKFLT_IDENTITY_TAG "profile не сохранён: 0x%08lX\n", status);
    }
}
