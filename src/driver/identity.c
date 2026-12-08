// ---------------------------------------------------------------------------
// identity.c - профиль виртуализации идентификаторов накопителя.
//
// Профиль один на всю машину: включена ли подмена и с какой солью. Читают его
// dispatch-рутины (план подмены), выставляют - IOCTL канала управления,
// поэтому состояние живёт под KSPIN_LOCK, а наружу отдаётся копией
// фиксированного размера: ни в чтении, ни в записи нет выделений памяти.
//
// Синтетический серийник выводится из настоящего: один и тот же диск даёт одно
// и то же значение на всех путях доступа и после перезагрузки, разные диски -
// разные значения. Длина берётся от настоящего серийника, поэтому подмена
// всегда влезает в то место, которое реальная строка уже занимает.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include "identity.h"

#define DISKFLT_IDENTITY_TAG "[SpoofPC:Identity] "

// Crockford base32: цифры и буквы без I, L, O, U. Серийник не читается двояко
// и остаётся в верхнем ASCII, как у настоящих накопителей.
static const UCHAR DiskFltIdentityAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static KSPIN_LOCK DiskFltIdentityLock;
static DISKFLT_PROFILE DiskFltIdentityProfile;

// ---------------------------------------------------------------------------
// Состояние профиля
// ---------------------------------------------------------------------------

VOID DiskFltIdentityInitialize(VOID)
{
    KeInitializeSpinLock(&DiskFltIdentityLock);
    RtlZeroMemory(&DiskFltIdentityProfile, sizeof(DiskFltIdentityProfile));
    DiskFltIdentityProfile.Size = (ULONG)sizeof(DISKFLT_PROFILE);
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
// Синтетический серийник
// ---------------------------------------------------------------------------

// Финальное перемешивание splitmix64: дешёвое, детерминированное и хорошо
// разводит соседние значения, поэтому соседние серийники не похожи друг на
// друга посимвольно.
static ULONGLONG DiskFltIdentityMix(
    _In_ ULONGLONG Value)
{
    ULONGLONG mixed = Value;

    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ULL;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBULL;
    return mixed ^ (mixed >> 31);
}

// Строит синтетический серийник той же длины, что и настоящий. Настоящий
// обрезается по пробелам и нулям (ATA добивает поле пробелами), к верхнему
// регистру приводится только для хэша: разные пути доступа к одному диску
// могут отдавать строку в разном регистре, но подмена должна совпасть.
BOOLEAN DiskFltIdentityBuildSerial(
    _In_reads_(RealLength) const UCHAR *Real,
    _In_ ULONG RealLength,
    _In_ ULONG Seed,
    _Out_writes_(DISKFLT_IDENTITY_SERIAL_MAX) UCHAR *Serial,
    _Out_ PULONG SerialLength)
{
    ULONG start = 0;
    ULONG end;
    ULONG length;
    ULONG i;
    ULONGLONG state;

    if (Serial == NULL || SerialLength == NULL) {
        return FALSE;
    }

    *SerialLength = 0;
    RtlZeroMemory(Serial, DISKFLT_IDENTITY_SERIAL_MAX);
    if (Real == NULL || RealLength == 0) {
        return FALSE;
    }

    end = RealLength;
    while (start < end && (Real[start] == ' ' || Real[start] == 0)) {
        start++;
    }
    while (end > start && (Real[end - 1] == ' ' || Real[end - 1] == 0)) {
        end--;
    }
    length = end - start;
    if (length < DISKFLT_IDENTITY_SERIAL_MIN) {
        return FALSE;
    }
    if (length > DISKFLT_IDENTITY_SERIAL_MAX) {
        length = DISKFLT_IDENTITY_SERIAL_MAX;
    }

    // Только печатный ASCII: такой серийник читается любой утилитой и не
    // превращается в мусор после подмены.
    for (i = 0; i < length; i++) {
        UCHAR value = Real[start + i];

        if (value < 0x21 || value > 0x7E) {
            return FALSE;
        }
    }

    // FNV-1a по нормализованной строке, Basis смешан с солью профиля: с другой
    // солью тот же диск выглядит как другое устройство.
    state = 14695981039346656037ULL ^
            ((ULONGLONG)Seed * 0x9E3779B97F4A7C15ULL);
    for (i = 0; i < length; i++) {
        UCHAR value = Real[start + i];

        if (value >= 'a' && value <= 'z') {
            value = (UCHAR)(value - 'a' + 'A');
        }
        state ^= value;
        state *= 1099511628211ULL;
    }

    for (i = 0; i < length; i++) {
        state = DiskFltIdentityMix(state + 0x9E3779B97F4A7C15ULL);
        Serial[i] = DiskFltIdentityAlphabet[(ULONG)((state >> 59) & 0x1F)];
    }

    *SerialLength = length;
    return TRUE;
}
