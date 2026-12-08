// ---------------------------------------------------------------------------
// events.c - кольцевой буфер событий драйвера.
//
// Реализация сознательно без выделений и без блокировок: массив фиксированного
// размера, порядковый номер через InterlockedIncrement. Такой буфер можно
// писать из completion-рутины на DISPATCH_LEVEL, не заводя ни одной новой
// точки отказа на пути запроса.
// ---------------------------------------------------------------------------

#include <ntddk.h>
#include "identity.h"
#include "events.h"

static DISKFLT_EVENT DiskFltEventsRing[DISKFLT_EVENT_CAPACITY];

// Сколько записей сделано всего (1, 2, 3...) и сколько вытеснено.
static volatile LONG DiskFltEventsHead;
static volatile LONG DiskFltEventsDropped;

VOID DiskFltEventsRecord(
    _In_ ULONG IoControlCode,
    _In_ ULONG PropertyId,
    _In_ ULONG Flags,
    _In_reads_opt_(SerialLength) const UCHAR *Serial,
    _In_ ULONG SerialLength)
{
    LONG sequence;
    ULONG index;
    ULONG i;
    PDISKFLT_EVENT entry;

    if (SerialLength > DISKFLT_EVENT_SERIAL_MAX) {
        SerialLength = DISKFLT_EVENT_SERIAL_MAX;
    }
    if (Serial == NULL) {
        SerialLength = 0;
    }

    sequence = InterlockedIncrement(&DiskFltEventsHead);
    if (sequence <= 0) {
        // LONG переполнился за сотни миллионов запросов: счётчик уже
        // бесполезен, но массив остаётся валидным.
        return;
    }

    index = ((ULONG)sequence - 1) % DISKFLT_EVENT_CAPACITY;
    entry = &DiskFltEventsRing[index];
    entry->Sequence = (ULONG)sequence;
    entry->IoControlCode = IoControlCode;
    entry->PropertyId = PropertyId;
    entry->Flags = Flags;

    RtlZeroMemory(entry->Serial, sizeof(entry->Serial));
    for (i = 0; i < SerialLength; i++) {
        entry->Serial[i] = Serial[i];
    }

    if (sequence > DISKFLT_EVENT_CAPACITY) {
        InterlockedIncrement(&DiskFltEventsDropped);
    }
}

VOID DiskFltEventsQuery(
    _Out_writes_bytes_(BufferLength) PVOID Buffer,
    _In_ size_t BufferLength,
    _Out_opt_ PULONG BytesUsed)
{
    PDISKFLT_EVENTS_HEADER header;
    LONG recorded;
    ULONG available;
    ULONG fit;
    ULONG count;
    ULONG first;
    ULONG i;

    if (BytesUsed != NULL) {
        *BytesUsed = 0;
    }
    if (Buffer == NULL || BufferLength < sizeof(DISKFLT_EVENTS_HEADER)) {
        return;
    }

    recorded = InterlockedCompareExchange(&DiskFltEventsHead, 0, 0);
    if (recorded < 0) {
        recorded = 0;
    }
    available = ((ULONG)recorded < DISKFLT_EVENT_CAPACITY)
                    ? (ULONG)recorded : DISKFLT_EVENT_CAPACITY;
    fit = (ULONG)((BufferLength - sizeof(DISKFLT_EVENTS_HEADER)) / sizeof(DISKFLT_EVENT));
    if (fit > DISKFLT_EVENT_BATCH_MAX) {
        fit = DISKFLT_EVENT_BATCH_MAX;
    }
    count = (available < fit) ? available : fit;

    header = (PDISKFLT_EVENTS_HEADER)Buffer;
    // Recorded - монотонный счётчик всех записей, а не заполненность кольца:
    // иначе "два события" и "перезапись по кругу дважды" не отличить.
    header->Capacity = DISKFLT_EVENT_CAPACITY;
    header->Recorded = (ULONG)recorded;
    header->Dropped = (ULONG)InterlockedCompareExchange(&DiskFltEventsDropped, 0, 0);
    header->Returned = count;

    // Отдаём самые свежие count записей в порядке их Sequence.
    first = (ULONG)recorded - count;
    for (i = 0; i < count; i++) {
        RtlCopyMemory((PUCHAR)Buffer + sizeof(*header) + (size_t)i * sizeof(DISKFLT_EVENT),
                      &DiskFltEventsRing[(first + i) % DISKFLT_EVENT_CAPACITY],
                      sizeof(DISKFLT_EVENT));
    }

    if (BytesUsed != NULL) {
        *BytesUsed = (ULONG)(sizeof(*header) + (size_t)count * sizeof(DISKFLT_EVENT));
    }
}

VOID DiskFltEventsClear(VOID)
{
    InterlockedExchange(&DiskFltEventsHead, 0);
    InterlockedExchange(&DiskFltEventsDropped, 0);
    RtlZeroMemory(DiskFltEventsRing, sizeof(DiskFltEventsRing));
}
