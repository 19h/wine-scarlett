/* Collect CPU writes through guest aliases without consuming another backing's epoch. */
#include <windows.h>
#include <winternl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "wine/gameos_memory.h"

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
enum { PAGE = 4096, FRAME = 65536, PAGES_PER_FRAME = FRAME / PAGE };

typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

struct write_sample
{
    UINT64 epoch;
    UINT32 frame_count;
    struct gameos_physical_write frames[2];
};

static LONG query(graphics_call call, struct write_sample *sample)
{
    return call(GAMEOS_QUERY_PHYSICAL_WRITES, sample, offsetof(struct gameos_physical_writes, frames)
            + sample->frame_count * sizeof(*sample->frames), NULL, 0);
}

static int test_private_delta(graphics_call call)
{
    const SIZE_T size = 48 * FRAME;
    struct gameos_watch_batch batch = {.requested = 1};
    struct gameos_private_delta a, b;
    ULONG_PTR count = 4;
    DWORD granularity, old;
    void *dirty[4];
    UINT64 watch[2];
    BYTE *data;

    CHECK((data = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    a = (struct gameos_private_delta){(UINT_PTR)data + 17, size - 34};
    CHECK(call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    watch[0] = (UINT_PTR)data;
    watch[1] = size;
    CHECK(!call(GAMEOS_ENABLE_PRIVATE_WATCH, watch, sizeof(watch), NULL, 0));
    CHECK(!ResetWriteWatch(data, size));
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(a.sequence && !a.first && a.end == a.size);
    b = a;
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0) && !a.end);

    /* A peek does not reset the ordinary consumer. A destructive read
     * must leave a record for each mirror, even after it rearms the PTE. */
    data[2 * PAGE] = 9;
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(a.first == 2 * PAGE - 17 && a.end == 3 * PAGE - 17);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, data, size, dirty, &count, &granularity));
    CHECK(count == 1 && dirty[0] == data + 2 * PAGE);
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(!a.first && a.end == FRAME - 17);
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0) && !a.end);
    data[25 * FRAME + 127] = 1;
    batch.intervals[0].start = (UINT_PTR)data;
    batch.intervals[0].end = (UINT_PTR)data + size;
    CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == 1 && batch.pages[0] == (UINT_PTR)data + 25 * FRAME);
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(a.first == 25 * FRAME - 17 && a.end == 26 * FRAME - 17);
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &b, sizeof(b), NULL, 0));
    CHECK(!b.first && b.end == a.end);
    data[size - 18] = 2;
    CHECK(!ResetWriteWatch(data + size - PAGE, PAGE));
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(a.first == size - FRAME - 17 && a.end == a.size);
    CHECK(VirtualProtect(data + FRAME, PAGE, PAGE_NOACCESS, &old));
    CHECK(call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(VirtualProtect(data + FRAME, PAGE, old, &old));
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(a.first <= FRAME - 17 && a.end >= FRAME + PAGE - 17);
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    CHECK(VirtualAlloc(data, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE) == data);
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0));
    CHECK(!a.first && a.end == a.size);
    CHECK(!call(GAMEOS_QUERY_PRIVATE_DELTA, &a, sizeof(a), NULL, 0) && !a.end);
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    puts("Private watch preserved overlapping readers, resets, inaccessible pages and replacement.");
    return 0;
}

static int test_watch_slices(graphics_call call)
{
    struct gameos_watch_sliced_range ranges[5];
    struct gameos_watch_slice slices[3];
    DWORD old_protection;
    BYTE *watched, *ordinary;

    CHECK((watched = VirtualAlloc(NULL, 4 * PAGE, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK(VirtualAlloc(watched, PAGE, MEM_COMMIT, PAGE_READWRITE) == watched);
    CHECK(VirtualAlloc(watched + 2 * PAGE, 2 * PAGE, MEM_COMMIT, PAGE_READWRITE) == watched + 2 * PAGE);
    CHECK(VirtualProtect(watched + 3 * PAGE, PAGE, PAGE_READWRITE | PAGE_GUARD, &old_protection));
    CHECK((ordinary = VirtualAlloc(NULL, PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)));

    ranges[0] = (struct gameos_watch_sliced_range){(UINT_PTR)watched + 3, 4 * PAGE - 6};
    ranges[1] = (struct gameos_watch_sliced_range){(UINT_PTR)watched + PAGE, PAGE};
    ranges[2] = (struct gameos_watch_sliced_range){(UINT_PTR)ordinary, PAGE};
    ranges[3] = ranges[0];
    ranges[4] = (struct gameos_watch_sliced_range){(UINT_PTR)watched + 25, 16};
    CHECK(!call(GAMEOS_QUERY_WATCH_SLICES, ranges, sizeof(ranges), slices, sizeof(slices)));
    CHECK(!ranges[0].first && ranges[0].count == 2 && !ranges[1].count);
    CHECK(ranges[2].count == ~0u && ranges[3].count == ~0u && ranges[4].first == 2 && ranges[4].count == 1);
    CHECK(slices[0].start == (UINT_PTR)watched && slices[0].end == (UINT_PTR)watched + PAGE);
    CHECK(slices[1].start == (UINT_PTR)watched + 2 * PAGE && slices[1].end == (UINT_PTR)watched + 3 * PAGE);
    CHECK(slices[0].allocation_base == (UINT_PTR)watched && slices[1].allocation_base == (UINT_PTR)watched);
    CHECK(slices[2].start == slices[0].start && slices[2].end == slices[0].end);

    CHECK(VirtualAlloc(watched + PAGE, PAGE, MEM_COMMIT, PAGE_READWRITE) == watched + PAGE);
    CHECK(VirtualProtect(watched + 3 * PAGE, PAGE, PAGE_READONLY, &old_protection));
    CHECK(!call(GAMEOS_QUERY_WATCH_SLICES, ranges, sizeof(ranges[0]), slices, sizeof(slices)));
    CHECK(ranges[0].count == 1 && slices[0].end == (UINT_PTR)watched + 4 * PAGE);
    CHECK(VirtualFree(watched, 0, MEM_RELEASE) && VirtualFree(ordinary, 0, MEM_RELEASE));
    return 0;
}

static int test_sparse_probe(graphics_call call, BOOL wide, BOOL probe_writes)
{
    const SIZE_T stride = (wide ? 8 : 2) * FRAME, gap = 2 * stride + FRAME;
    const ULONG collect = probe_writes ? GAMEOS_COLLECT_PHYSICAL_WRITE_PROBES : GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH;
    struct gameos_physical_alias lease = {0};
    struct gameos_watch_batch batch = {.requested = probe_writes ? 6 : 5};
    struct write_sample sample = {.frame_count = 2};
    ULONG_PTR pfns[2], count = 2;
    BYTE *data, *writer, *unwatched = NULL;
    void *dirty[8];
    DWORD granularity;
    UINT32 i;

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2);
    CHECK((data = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((writer = VirtualAlloc(NULL, (batch.requested - 1) * stride + FRAME,
            MEM_RESERVE | (wide ? 0 : MEM_WRITE_WATCH), PAGE_READWRITE)));
    if (wide)
    {
        CHECK(VirtualFree(writer, 0, MEM_RELEASE));
        for (i = 0; i < batch.requested; ++i)
            CHECK(VirtualAlloc(writer + i * stride, FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE) == writer + i * stride);
        CHECK(VirtualAlloc(writer + gap, FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE) == writer + gap);
        unwatched = writer + 3 * stride + FRAME;
        CHECK(VirtualAlloc(unwatched, FRAME, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == unwatched);
        unwatched[0] = 0xab;
    }
    CHECK(MapUserPhysicalPages(data, 2, pfns));
    CHECK(MapUserPhysicalPages(writer + gap, 1, pfns + 1));
    for (i = 0; i < batch.requested; ++i) CHECK(MapUserPhysicalPages(writer + i * stride, 1, pfns));
    CHECK(!ResetWriteWatch(writer + gap, FRAME));
    for (i = 0; i < batch.requested; ++i)
        CHECK(!ResetWriteWatch(writer + i * stride, FRAME));
    lease.address = (UINT_PTR)data;
    lease.size = 2 * FRAME;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    sample.frames[0].frame = pfns[0] / PAGES_PER_FRAME;
    sample.frames[1].frame = pfns[1] / PAGES_PER_FRAME;
    CHECK(!query(call, &sample));

    for (i = 0; i < batch.requested; ++i)
    {
        batch.intervals[i].start = (UINT_PTR)writer + i * stride;
        batch.intervals[i].end = batch.intervals[i].start + FRAME;
    }
    writer[3 * PAGE] = 0x37;
    if (probe_writes) writer[stride + 3 * PAGE] = 0x39;
    writer[gap + 5 * PAGE] = 0x51;
    writer[2 * stride + 9 * PAGE] = 0x97;
    CHECK(!call(collect, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == batch.requested && batch.intervals[0].count == 1 && batch.intervals[1].count == probe_writes
            && batch.intervals[2].count == 1 && !batch.intervals[3].count && !batch.intervals[4].count);
    CHECK(batch.pages[0] == (UINT_PTR)writer + 3 * PAGE);
    CHECK(batch.pages[batch.intervals[2].first] == (UINT_PTR)writer + 2 * stride + 9 * PAGE);
    CHECK(!query(call, &sample) && sample.frames[0].pages == ((1 << 3) | (1 << 9)) && !sample.frames[1].pages);
    if (probe_writes)
    {
        writer[2 * stride + 3 * PAGE] = 0x32;
        writer[3 * PAGE] ^= 1;
        writer[stride + 3 * PAGE] ^= 1;
        CHECK(!call(collect, &batch, sizeof(batch), NULL, 0));
        CHECK(batch.completed == batch.requested && batch.intervals[2].count == 2);
        CHECK(batch.pages[batch.intervals[2].first] == (UINT_PTR)writer + 2 * stride + 3 * PAGE);
        CHECK(batch.pages[batch.intervals[2].first + 1] == (UINT_PTR)writer + 2 * stride + 9 * PAGE);
        CHECK(!query(call, &sample) && sample.frames[0].pages == ((1 << 3) | (1 << 9)) && !sample.frames[1].pages);
        /* More dirty pages than the probe budget switches back to an
         * exact reset. The next collection sees the interval clean. */
        for (i = 10; i < 15; ++i) writer[2 * stride + i * PAGE] = i;
        writer[3 * PAGE] ^= 1;
        writer[stride + 3 * PAGE] ^= 1;
        CHECK(!call(collect, &batch, sizeof(batch), NULL, 0));
        CHECK(batch.completed == batch.requested && batch.intervals[2].count == 7);
        CHECK(!query(call, &sample) && sample.frames[0].pages == (0x7e00 | (1 << 3)) && !sample.frames[1].pages);
    }
    CHECK(!call(collect, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == batch.requested);
    for (i = 0; i < batch.completed; ++i) CHECK(!batch.intervals[i].count);
    CHECK(!query(call, &sample) && !sample.frames[0].pages && !sample.frames[1].pages);
    count = ARRAYSIZE(dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, writer + gap, FRAME, dirty, &count, &granularity));
    CHECK(count == 1 && dirty[0] == writer + gap + 5 * PAGE);
    CHECK(!query(call, &sample) && !sample.frames[0].pages && sample.frames[1].pages == (1 << 5));

    CHECK(!call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    if (wide)
    {
        CHECK(unwatched[0] == 0xab && VirtualFree(unwatched, 0, MEM_RELEASE));
        for (i = 0; i < batch.requested; ++i) CHECK(VirtualFree(writer + i * stride, 0, MEM_RELEASE));
        CHECK(VirtualFree(writer + gap, 0, MEM_RELEASE));
    }
    else CHECK(VirtualFree(writer, 0, MEM_RELEASE));
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    count = 2;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    printf("Sparse watch collection preserved unrelated writes across %s watched and reserved gaps\n", wide ? "wide" : "short");
    return 0;
}

static int test_write_history(graphics_call call)
{
    const ULONG header = offsetof(struct gameos_physical_writes, frames);
    struct gameos_physical_mapping_index index = {0};
    struct gameos_physical_alias lease = {0};
    struct write_sample sample = {.frame_count = 2}, history = {0};
    ULONG_PTR count = 2, pfns[2];
    UINT64 notice[2] = {0, 1}, epoch, before_wrap;
    UINT32 first, second, i;
    BYTE *data;

    CHECK((data = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2);
    CHECK(MapUserPhysicalPages(data, 2, pfns));
    lease.address = (UINT_PTR)data;
    lease.size = 2 * FRAME;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    first = sample.frames[0].frame = pfns[0] / PAGES_PER_FRAME;
    second = sample.frames[1].frame = pfns[1] / PAGES_PER_FRAME;
    index.frames[first / 64] |= 1ull << (first % 64);
    index.frames[second / 64] |= 1ull << (second % 64);
    CHECK(call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames),
            &history, header + sizeof(history.frames)));
    CHECK(!query(call, &sample));
    epoch = history.epoch = sample.epoch;
    notice[0] = (UINT_PTR)data + 3 * PAGE;
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    notice[0] = (UINT_PTR)data + FRAME + PAGE;
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    notice[0] = (UINT_PTR)data + 9 * PAGE;
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    CHECK(call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames),
            &history, header + sizeof(history.frames[0])) && history.epoch == epoch);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames),
            &history, header + sizeof(history.frames)));
    CHECK(history.frame_count == 2 && history.frames[0].frame == second && history.frames[0].pages == (1 << 1)
            && history.frames[1].frame == first && history.frames[1].pages == ((1 << 3) | (1 << 9)));
    before_wrap = history.epoch;
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames), &history, header));
    CHECK(!history.frame_count && history.epoch == before_wrap);
    index.frames[second / 64] &= ~(1ull << (second % 64));
    history.epoch = epoch;
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames),
            &history, header + sizeof(history.frames[0])));
    CHECK(history.epoch == before_wrap && history.frame_count == 1 && history.frames[0].frame == first
            && history.frames[0].pages == ((1 << 3) | (1 << 9)));

    for (i = 0; i < 4096; ++i) CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames),
            &history, header + sizeof(history.frames[0])));
    CHECK(history.frame_count == 1 && history.frames[0].frame == first && history.frames[0].pages == (1 << 9));
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    history.epoch = before_wrap;
    CHECK(call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames),
            &history, header + sizeof(history.frames[0])) && history.epoch == before_wrap);
    sample.epoch = before_wrap;
    CHECK(!query(call, &sample) && sample.frames[0].pages == (1 << 9) && !sample.frames[1].pages);
    CHECK(!call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    CHECK(VirtualFree(data, 0, MEM_RELEASE) && FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    puts("Physical write history retained independent epochs, masks and membership through wraparound");
    return 0;
}

static int test_watch_observation(graphics_call call)
{
    const ULONG header = offsetof(struct gameos_physical_writes, frames);
    struct gameos_physical_mapping_index index = {0};
    struct gameos_physical_alias lease = {0};
    struct gameos_watch_batch batch = {.requested = 1};
    struct write_sample sample = {.frame_count = 2}, other = {.frame_count = 1}, short_result = {0};
    ULONG_PTR count = 2, pfns[2], aliases[2];
    UINT64 epoch;
    BYTE *data, *writer;
    UINT32 i;

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2);
    CHECK((data = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((writer = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    aliases[0] = aliases[1] = pfns[0];
    CHECK(MapUserPhysicalPages(data, 2, pfns) && MapUserPhysicalPages(writer, 2, aliases));
    CHECK(!ResetWriteWatch(writer, 2 * FRAME));
    lease.address = (UINT_PTR)data;
    lease.size = 2 * FRAME;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    for (i = 0; i < 2; ++i)
    {
        sample.frames[i].frame = pfns[i] / PAGES_PER_FRAME;
        index.frames[sample.frames[i].frame / 64] |= 1ull << (sample.frames[i].frame % 64);
    }
    CHECK(!query(call, &sample));
    epoch = short_result.epoch = other.epoch = sample.epoch;

    batch.intervals[0].start = (UINT_PTR)writer;
    batch.intervals[0].end = (UINT_PTR)writer + 2 * FRAME;
    writer[3 * PAGE] = 0x31;
    CHECK(!call(GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == 1);
    CHECK(call(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, index.frames, sizeof(index.frames), &short_result, header));
    CHECK(short_result.epoch == epoch);

    writer[FRAME + 3 * PAGE] = 0x32;
    writer[FRAME + 9 * PAGE] = 0x91;
    CHECK(!call(GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == 2);
    writer[3 * PAGE] = 0x33;
    writer[9 * PAGE] = 0x92;
    CHECK(!call(GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == 2);

    /* A reader with an unrelated frame still sees the current epoch and
     * can use it for subsequent queries with a different frame set. */
    other.frames[0].frame = sample.frames[1].frame;
    CHECK(!query(call, &other) && other.epoch == epoch + 1 && !other.frames[0].pages);
    writer[FRAME + 3 * PAGE] = 0x34;
    CHECK(!call(GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    other.frames[0].frame = sample.frames[0].frame;
    CHECK(!query(call, &other) && other.epoch == epoch + 2 && other.frames[0].pages == (1 << 3));
    CHECK(!query(call, &sample) && sample.epoch == other.epoch);
    CHECK(sample.frames[0].pages == ((1 << 3) | (1 << 9)) && !sample.frames[1].pages);
    CHECK(data[3 * PAGE] == 0x34 && data[9 * PAGE] == 0x92);

    CHECK(!call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    CHECK(VirtualFree(writer, 0, MEM_RELEASE) && VirtualFree(data, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    puts("Alias reports coalesced until observation and remained visible to independent readers");
    return 0;
}

static BOOL mirror_current(const struct gameos_read_epoch *epoch)
{
    UINT64 first, last;

    if (!epoch->sequence) return FALSE;
    first = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->region_address, __ATOMIC_ACQUIRE);
    last = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->global_address, __ATOMIC_ACQUIRE);
    return max(first, last) == epoch->sequence;
}

/* A busy VM or an in-flight kernel write is a legitimate reason to decline
 * enrollment. Require a usable proof before each invalidation test. */
static BOOL arm_mirror(graphics_call call, BYTE *ptr, struct gameos_read_epoch *epoch)
{
    struct gameos_watch_range range = {(UINT_PTR)ptr, 4};
    unsigned int i;

    for (i = 0; i < 128; ++i)
    {
        if (!call(GAMEOS_QUERY_PHYSICAL_MIRRORS, &range, sizeof(range), epoch, sizeof(*epoch))
                && mirror_current(epoch)) return TRUE;
        Sleep(1);
    }
    return FALSE;
}

/* Prime immediately after a clean observation, with unobserved writes
 * either just before protection or after reuse. Rearm before the query
 * to make sure reusing the same frames cannot revive the old proof. */
static int test_watch_spans(graphics_call call, BYTE *writer, BYTE *boundary,
        const struct gameos_read_epoch *epoch)
{
    struct gameos_watch_batch batch = {.requested = 2};
    const UINT64 *first = (const UINT64 *)(UINT_PTR)epoch->region_address;
    const UINT64 *last = (const UINT64 *)(UINT_PTR)epoch->global_address;
    struct gameos_read_epoch renewed;
    unsigned int pass, i, retry;
    DWORD granularity;
    ULONG_PTR n;
    void *dirty[4];

    batch.intervals[0].start = (UINT_PTR)writer;
    batch.intervals[0].end = (UINT_PTR)writer + 7 * PAGE;
    batch.intervals[1].start = (UINT_PTR)writer + 10 * PAGE;
    batch.intervals[1].end = (UINT_PTR)writer + 2 * FRAME;
    for (pass = 0; pass < 16; ++pass)
    {
        for (i = 0; i < 48; ++i)
        {
            CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
            CHECK(batch.completed == 2 && !batch.intervals[0].count && !batch.intervals[1].count);
        }
        if (!(pass & 1))
        {
            writer[2 * PAGE + 3] ^= 0x37;
            writer[8 * PAGE + 6] ^= 0x19;
            writer[FRAME + 7 * PAGE + 9] ^= 0x73;
            CHECK(__atomic_load_n(first, __ATOMIC_ACQUIRE) == ~(UINT64)0);
            CHECK(__atomic_load_n(last, __ATOMIC_ACQUIRE) == ~(UINT64)0);
        }
        for (retry = 0; retry < 128; ++retry)
        {
            if (!call(GAMEOS_PRIME_WATCH_SPANS, batch.intervals,
                    batch.requested * sizeof(batch.intervals[0]), NULL, 0)
                    && __atomic_load_n(first, __ATOMIC_ACQUIRE) != ~(UINT64)0
                    && __atomic_load_n(last, __ATOMIC_ACQUIRE) != ~(UINT64)0) break;
            Sleep(1);
        }
        CHECK(retry < 128);
        if (pass & 1)
        {
            for (i = 0; i < 24; ++i)
            {
                CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
                CHECK(batch.completed == 2 && !batch.intervals[0].count && !batch.intervals[1].count);
            }
            writer[2 * PAGE + 3] ^= 0x37;
            writer[8 * PAGE + 6] ^= 0x19;
            writer[FRAME + 7 * PAGE + 9] ^= 0x73;
            CHECK(arm_mirror(call, boundary, &renewed));
        }
        CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
        CHECK(batch.completed == 2 && batch.intervals[0].count == 1 && batch.intervals[1].count == 1);
        CHECK(batch.pages[batch.intervals[0].first] == (UINT_PTR)writer + 2 * PAGE);
        CHECK(batch.pages[batch.intervals[1].first] == (UINT_PTR)writer + FRAME + 7 * PAGE);
        n = sizeof(dirty) / sizeof(*dirty);
        CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, writer, 2 * FRAME, dirty, &n, &granularity));
        CHECK(n == 1 && dirty[0] == writer + 8 * PAGE);
    }
    printf("Verified writes before protection and after reuse across 16 interval pairs.\n");
    return 0;
}

/* A resumed streaming writer should not take a fault per 64 KiB.
 * Released neighbours lose their proofs before writes can reach them,
 * while the ordinary write watch still reports just the actual stores. */
static int test_mirror_run(graphics_call call)
{
    enum { FRAMES = 12 };
    struct gameos_read_epoch epoch[FRAMES], fresh;
    ULONG_PTR pfns[FRAMES], count = FRAMES, n;
    MEMORY_BASIC_INFORMATION mbi;
    DWORD granularity, protect;
    BYTE *data, *writer;
    void *dirty[8];
    UINT i;

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == FRAMES);
    CHECK((data = VirtualAlloc(NULL, FRAMES * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((writer = VirtualAlloc(NULL, FRAMES * FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK(MapUserPhysicalPages(data, FRAMES, pfns) && MapUserPhysicalPages(writer, FRAMES, pfns));
    CHECK(!ResetWriteWatch(writer, FRAMES * FRAME));
    for (i = 0; i < FRAMES; ++i) CHECK(arm_mirror(call, data + i * FRAME, &epoch[i]));

    /* The run must stop before a split frame, even when the first pages
     * of the split frame are still guarded. */
    CHECK(VirtualProtect(writer + 5 * FRAME + PAGE, PAGE, PAGE_READONLY, &protect));
    ((volatile BYTE *)writer)[PAGE] = 17;
    CHECK(!mirror_current(&epoch[0]) && mirror_current(&epoch[1]));
    ((volatile BYTE *)writer)[FRAME + 2 * PAGE] = 18;
    for (i = 1; i < 5; ++i) CHECK(!mirror_current(&epoch[i]));
    CHECK(VirtualQuery(writer + 5 * FRAME + PAGE, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.Protect == PAGE_READONLY);
    for (i = 6; i < FRAMES; ++i) CHECK(mirror_current(&epoch[i]));
    n = sizeof(dirty) / sizeof(*dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, writer, FRAMES * FRAME, dirty, &n, &granularity));
    CHECK(n == 2 && granularity == PAGE && dirty[0] == writer + PAGE && dirty[1] == writer + FRAME + 2 * PAGE);

    CHECK(arm_mirror(call, data + 3 * FRAME, &fresh) && !mirror_current(&epoch[3]));
    writer[3 * FRAME] = 19;
    CHECK(!mirror_current(&fresh) && data[3 * FRAME] == 19);
    CHECK(VirtualFree(writer, 0, MEM_RELEASE) && VirtualFree(data, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    return 0;
}

static int test_physical_mirrors(graphics_call call)
{
    struct gameos_read_epoch epoch, old;
    struct gameos_physical_alias lease = {0};
    ULONG_PTR pfns[2], count = 2, n;
    BYTE *data, *writer, *alias, *boundary;
    DWORD granularity, protect, actual;
    MEMORY_BASIC_INFORMATION mbi;
    UINT64 storage[2];
    void *dirty[4];
    WCHAR path[MAX_PATH];
    HANDLE file;

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2);
    CHECK((data = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((writer = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK((alias = VirtualAlloc(NULL, FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK(MapUserPhysicalPages(data, 2, pfns) && MapUserPhysicalPages(writer, 2, pfns));
    boundary = data + FRAME - 2;
    CHECK(!ResetWriteWatch(writer, 2 * FRAME));
    CHECK(arm_mirror(call, boundary, &epoch) && epoch.region_address != epoch.global_address);
    CHECK(VirtualQuery(writer, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.Protect == PAGE_READWRITE);
    CHECK(!test_watch_spans(call, writer, boundary, &epoch));
    CHECK(arm_mirror(call, boundary, &epoch));
    /* Change the older of two generations and then rearm through an alias.
     * Neither invalidate nor rearm may leave the old maximum current. */
    old = epoch;
    writer[FRAME - 1] = 17;
    CHECK(!mirror_current(&old) && data[FRAME - 1] == 17);
    CHECK(arm_mirror(call, boundary, &epoch) && !mirror_current(&old));
    n = sizeof(dirty) / sizeof(*dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, writer, 2 * FRAME, dirty, &n, &granularity));
    CHECK(n == 1 && granularity == PAGE && dirty[0] == writer + FRAME - PAGE);
    ((volatile BYTE *)writer)[FRAME] = 0;
    CHECK(!mirror_current(&epoch));
    CHECK(arm_mirror(call, boundary, &epoch));
    CHECK(VirtualProtect(writer + PAGE, PAGE, PAGE_READONLY, &protect) && !mirror_current(&epoch));
    CHECK(VirtualProtect(writer + PAGE, PAGE, protect, &protect));
    CHECK(arm_mirror(call, boundary, &epoch));
    CHECK(MapUserPhysicalPages(alias, 1, pfns) && !mirror_current(&epoch));
    CHECK(arm_mirror(call, boundary, &epoch));
    storage[0] = (UINT_PTR)alias;
    storage[1] = 1;
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, storage, sizeof(storage), NULL, 0) && !mirror_current(&epoch));
    CHECK(arm_mirror(call, boundary, &epoch));
    alias[FRAME - 2] = 23;
    CHECK(!mirror_current(&epoch) && *boundary == 23);
    CHECK(arm_mirror(call, boundary, &epoch));
    CHECK(MapUserPhysicalPages(alias, 1, pfns) && !mirror_current(&epoch));
    CHECK(GetModuleFileNameW(NULL, path, MAX_PATH));
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE && arm_mirror(call, boundary, &epoch));
    CHECK(ReadFile(file, writer + FRAME - PAGE, PAGE * 2, &actual, NULL) && actual == PAGE * 2);
    CHECK(!mirror_current(&epoch) && !memcmp(data + FRAME - PAGE, "MZ", 2));
    CloseHandle(file);
    /* Scatter reads use page-aligned kernel destinations without the
     * contiguous read path's initial virtual_check_buffer_for_write. */
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    {
        FILE_SEGMENT_ELEMENT segments[3] = {0};
        OVERLAPPED ov = {0};

        segments[0].Buffer = writer + FRAME - PAGE;
        segments[1].Buffer = writer + FRAME + PAGE;
        CHECK((ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)));
        memset(writer + FRAME - PAGE, 0x7d, PAGE);
        CHECK(arm_mirror(call, boundary, &epoch));
        CHECK(ReadFileScatter(file, segments, PAGE * 2, NULL, &ov) || GetLastError() == ERROR_IO_PENDING);
        CHECK(GetOverlappedResult(file, &ov, &actual, TRUE) && actual == PAGE * 2);
        CHECK(!mirror_current(&epoch) && !memcmp(data + FRAME - PAGE, "MZ", 2));
        CloseHandle(ov.hEvent);
    }
    CloseHandle(file);
    /* Server replies write their variable part directly into guest memory. */
    {
        UNICODE_STRING name;
        OBJECT_ATTRIBUTES attrs;
        HANDLE key;
        ULONG result;
        KEY_NAME_INFORMATION *info = (void *)writer;

        RtlInitUnicodeString(&name, L"\\Registry\\Machine\\Software");
        InitializeObjectAttributes(&attrs, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
        CHECK(!NtOpenKey(&key, KEY_READ, &attrs));
        CHECK(arm_mirror(call, boundary, &epoch));
        CHECK(!NtQueryKey(key, KeyNameInformation, info, PAGE, &result));
        CHECK(!mirror_current(&epoch) && info->NameLength > 0 && result == info->NameLength + sizeof(ULONG));
        CloseHandle(key);
    }
    /* Guest device and system information output can bypass file.c. */
    {
        UNICODE_STRING name;
        OBJECT_ATTRIBUTES attrs;
        IO_STATUS_BLOCK io;
        HANDLE device;
        ULONG result = 0;
        NTSTATUS status;
        BOOL invalidated;

        RtlInitUnicodeString(&name, L"\\Device\\CNG");
        InitializeObjectAttributes(&attrs, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
        CHECK(!NtOpenFile(&device, GENERIC_READ | SYNCHRONIZE, &attrs, &io,
                FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT));
        CHECK(arm_mirror(call, boundary, &epoch));
        status = NtDeviceIoControlFile(device, NULL, NULL, NULL, &io, 0x00390008,
                NULL, 0, writer, 32);
        invalidated = !mirror_current(&epoch);
        CloseHandle(device);
        CHECK(arm_mirror(call, boundary, &epoch));
        CHECK(!NtQuerySystemInformation(SystemInterruptInformation, writer, FRAME, &result));
        CHECK(result && result <= FRAME && !mirror_current(&epoch));
        CHECK(!status && io.Information == 32 && invalidated);
    }
    CHECK(arm_mirror(call, boundary, &epoch));
    lease.address = (UINT_PTR)data;
    lease.size = FRAME;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0) && !mirror_current(&epoch));
    CHECK(!call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    CHECK(arm_mirror(call, boundary, &epoch));
    CHECK(MapUserPhysicalPages(data + FRAME, 1, NULL) && !mirror_current(&epoch));
    CHECK(VirtualFree(alias, 0, MEM_RELEASE) && VirtualFree(writer, 0, MEM_RELEASE));
    CHECK(VirtualFree(data, 0, MEM_RELEASE) && FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    CHECK(!test_mirror_run(call));
    puts("Physical mirrors invalidated across both tiles, aliases, protection, kernel IO and leases");
    return 0;
}

static int test_texture_events(graphics_call call)
{
    const UINT32 storage = GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_STORAGE);
    const UINT32 map = GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_MAP);
    const UINT32 unmap = GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_UNMAP);
    struct gameos_texture_event_batch *batch;
    ULONG size = sizeof(*batch) + GAMEOS_TEX_EVENT_CAPACITY * sizeof(batch->events[0]);
    ULONG_PTR pfn, count = 1;
    UINT64 notice[3] = {0, 1, 0};
    UINT32 i;
    BYTE *data;

    CHECK((batch = HeapAlloc(GetProcessHeap(), 0, size)));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, &pfn) && count == 1);
    CHECK((data = VirtualAlloc(NULL, FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK(!call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, batch, size));

    /* Return just a prefix. Report only kinds missing from that prefix. */
    notice[0] = (UINT_PTR)data;
    CHECK(MapUserPhysicalPages(data, 1, &pfn));
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    CHECK(MapUserPhysicalPages(data, 1, NULL));
    CHECK(!call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, batch, sizeof(*batch) + sizeof(batch->events[0])));
    CHECK(batch->count == 1 && batch->events[0].kind == GAMEOS_TEX_EVENT_MAP);
    CHECK(batch->overflow == (storage | unmap));
    CHECK(MapUserPhysicalPages(data, 1, &pfn));
    CHECK(!call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, batch, sizeof(*batch)));
    CHECK(!batch->count && batch->overflow == map);

    /* A full producer must still merge an adjacent write. A subsequent
     * gap and an unmap have to survive as distinct loss flags. */
    CHECK(2 * GAMEOS_TEX_EVENT_CAPACITY <= FRAME);
    for (i = 0; i < GAMEOS_TEX_EVENT_CAPACITY; ++i)
    {
        notice[0] = (UINT_PTR)data + 2 * i;
        CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    }
    ++notice[0];
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    notice[0] = (UINT_PTR)data;
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    CHECK(MapUserPhysicalPages(data, 1, NULL));
    CHECK(!call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, batch, size));
    CHECK(batch->count == GAMEOS_TEX_EVENT_CAPACITY && batch->overflow == (storage | unmap));
    CHECK(batch->events[batch->count - 1].end == (UINT_PTR)data + 2 * GAMEOS_TEX_EVENT_CAPACITY);
    CHECK(!call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, batch, size));
    CHECK(!batch->count && !batch->overflow);
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, &pfn));
    CHECK(VirtualFree(data, 0, MEM_RELEASE) && HeapFree(GetProcessHeap(), 0, batch));
    puts("Texture notification loss masks, coalescing and drain reset passed");
    return 0;
}

static int test_storage_pages(graphics_call call)
{
    struct gameos_storage_write write = {.offset = FRAME - 2, .size = 4}, old, second;
    struct gameos_physical_alias lease = {0}, wrong;
    struct gameos_read_epoch epoch, busy;
    struct gameos_watch_range range;
    struct write_sample sample = {.frame_count = 2};
    ULONG_PTR pfns[3], reversed[2], count = 3, n, *fill, reused;
    DWORD granularity;
    BYTE *data, *watch;
    void *dirty[8];

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3);
    CHECK((data = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((watch = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK(MapUserPhysicalPages(data, 2, pfns) && MapUserPhysicalPages(watch, 2, pfns));
    memset(data, 0x5c, 2 * FRAME);
    range = (struct gameos_watch_range){(UINT_PTR)(data + FRAME - 2), 4};
    CHECK(arm_mirror(call, data + FRAME - 2, &epoch));

    write.pages[0] = pfns[0];
    CHECK(call(GAMEOS_BEGIN_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    write.pages[1] = pfns[1] + 1;
    CHECK(call(GAMEOS_BEGIN_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    write.pages[1] = pfns[1];
    CHECK(call(GAMEOS_BEGIN_STORAGE_WRITE, &write, sizeof(write) - 1, NULL, 0));
    CHECK(!write.cookie && mirror_current(&epoch));
    CHECK(!call(GAMEOS_BEGIN_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    CHECK(write.cookie && !mirror_current(&epoch));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MIRRORS, &range, sizeof(range), &busy, sizeof(busy)));
    CHECK(!busy.sequence);
    wrong = (struct gameos_physical_alias){.cookie = write.cookie};
    CHECK(call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &wrong, sizeof(wrong), NULL, 0));
    CHECK(call(GAMEOS_CHECK_PHYSICAL_ALIAS, &wrong, sizeof(wrong), NULL, 0));

    /* Replace a mapping and enroll a second observer while the I/O is pending. */
    reversed[0] = pfns[1];
    reversed[1] = pfns[0];
    CHECK(MapUserPhysicalPages(watch, 2, reversed) && !ResetWriteWatch(watch, 2 * FRAME));
    lease.address = (UINT_PTR)data;
    lease.size = 2 * FRAME;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    sample.frames[0].frame = pfns[0] / PAGES_PER_FRAME;
    sample.frames[1].frame = pfns[1] / PAGES_PER_FRAME;
    CHECK(!query(call, &sample));
    memset((BYTE *)(UINT_PTR)write.pages[0] + FRAME - 2, 0x12, 2);
    memset((BYTE *)(UINT_PTR)write.pages[1], 0x34, 1);
    old = write;
    write.size = 5;
    CHECK(call(GAMEOS_END_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    write.size = 3;
    write.pages[0] = write.pages[1] = 0;
    CHECK(!call(GAMEOS_END_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    CHECK(call(GAMEOS_END_STORAGE_WRITE, &old, sizeof(old), NULL, 0));
    CHECK(data[FRAME-3] == 0x5c && data[FRAME-2] == 0x12 && data[FRAME-1] == 0x12);
    CHECK(data[FRAME] == 0x34 && data[FRAME+1] == 0x5c);
    CHECK(watch[0] == 0x34 && watch[2 * FRAME - 1] == 0x12);
    CHECK(!query(call, &sample) && sample.frames[0].pages == 0x8000 && sample.frames[1].pages == 1);
    n = ARRAY_SIZE(dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, watch, 2 * FRAME, dirty, &n, &granularity));
    CHECK(n == 2 && granularity == PAGE && dirty[0] == watch && dirty[1] == watch + 2 * FRAME - PAGE);
    CHECK(!call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    CHECK(VirtualFree(watch, 0, MEM_RELEASE) && VirtualFree(data, 0, MEM_RELEASE));

    /* Two in-flight operations must keep a freed frame out of the allocator
     * until both finish. Reserve the other frame IDs without touching the bulk data. */
    write = (struct gameos_storage_write){.size = 1, .pages = {pfns[2]}};
    second = write;
    CHECK(!call(GAMEOS_BEGIN_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    CHECK(!call(GAMEOS_BEGIN_STORAGE_WRITE, &second, sizeof(second), NULL, 0));
    CHECK(write.cookie != second.cookie && write.pages[0] == second.pages[0]);
    CHECK(call(GAMEOS_END_STORAGE_WRITE, &old, sizeof(old), NULL, 0));
    n = GAMEOS_PHYSICAL_MAX_FRAMES - 4;
    CHECK((fill = HeapAlloc(GetProcessHeap(), 0, n * sizeof(*fill))));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &n, fill) && n == GAMEOS_PHYSICAL_MAX_FRAMES - 4);
    count = 1;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns + 2) && count == 1);
    *(BYTE *)(UINT_PTR)write.pages[0] = 0xc3;
    CHECK(!call(GAMEOS_END_STORAGE_WRITE, &write, sizeof(write), NULL, 0));
    count = 1;
    CHECK(!AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && !count);
    CHECK(*(BYTE *)(UINT_PTR)second.pages[0] == 0xc3);
    second.size = 0;
    CHECK(!call(GAMEOS_END_STORAGE_WRITE, &second, sizeof(second), NULL, 0));
    count = 1;
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && reused == pfns[2]);
    CHECK((data = VirtualAlloc(NULL, FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK(MapUserPhysicalPages(data, 1, &reused) && !data[0]);
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &n, fill) && HeapFree(GetProcessHeap(), 0, fill));
    count = 3;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3);
    puts("Storage pins, remapped watches, independent epochs and deferred PFN reuse passed");
    return 0;
}

int main(int argc, char **argv)
{
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_physical_alias lease = {0};
    struct gameos_watch_batch batch = {.requested = 2};
    struct write_sample sample = {.frame_count = 2}, earlier, delta = {0};
    const ULONG delta_size = offsetof(struct gameos_physical_writes, frames) + sizeof(delta.frames);
    ULONG_PTR pfns[2], count = 2, dirty_count;
    UINT32 frames[2];
    UINT64 storage[2];
    BYTE *guest, *writer, *second, *snapshot;
    void *dirty[8];
    DWORD granularity;

    CHECK(call);
    if (argc == 2 && !strcmp(argv[1], "--sparse-probe")) return test_sparse_probe(call, FALSE, FALSE);
    if (argc == 2 && !strcmp(argv[1], "--wide-probe")) return test_sparse_probe(call, TRUE, FALSE);
    if (argc == 2 && !strcmp(argv[1], "--dirty-probe")) return test_sparse_probe(call, FALSE, TRUE);
    if (argc == 2 && !strcmp(argv[1], "--wide-dirty-probe")) return test_sparse_probe(call, TRUE, TRUE);
    if (argc == 2 && !strcmp(argv[1], "--write-history")) return test_write_history(call);
    if (argc == 2 && !strcmp(argv[1], "--watch-observation")) return test_watch_observation(call);
    if (argc == 2 && !strcmp(argv[1], "--physical-mirrors")) return test_physical_mirrors(call);
    if (argc == 2 && !strcmp(argv[1], "--texture-events")) return test_texture_events(call);
    if (argc == 2 && !strcmp(argv[1], "--storage-pages")) return test_storage_pages(call);
    if (argc == 2 && !strcmp(argv[1], "--private-delta")) return test_private_delta(call);
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2);
    CHECK(!test_watch_slices(call));
    CHECK((guest = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((writer = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK((second = VirtualAlloc(NULL, FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK(MapUserPhysicalPages(guest, 2, pfns));
    CHECK(MapUserPhysicalPages(writer, 2, pfns));
    CHECK(MapUserPhysicalPages(second, 1, pfns));
    CHECK(!ResetWriteWatch(writer, 2 * FRAME) && !ResetWriteWatch(second, FRAME));

    lease.address = (UINT_PTR)guest;
    lease.size = 2 * FRAME;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    snapshot = (BYTE *)(UINT_PTR)lease.base;
    sample.frames[0].frame = pfns[0] / PAGES_PER_FRAME;
    sample.frames[1].frame = pfns[1] / PAGES_PER_FRAME;
    frames[0] = sample.frames[0].frame;
    frames[1] = sample.frames[1].frame;
    CHECK(call(GAMEOS_QUERY_PHYSICAL_WRITE_DELTA, frames, sizeof(frames), &delta,
            offsetof(struct gameos_physical_writes, frames)));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_DELTA, frames, sizeof(frames), &delta, delta_size));
    CHECK(delta.frame_count == 2 && delta.frames[0].frame == frames[0] && delta.frames[0].pages == 0xffff);
    CHECK(delta.frames[1].frame == frames[1] && delta.frames[1].pages == 0xffff);
    CHECK(!query(call, &sample) && sample.epoch && sample.frames[0].pages == 0xffff && sample.frames[1].pages == 0xffff);
    earlier = sample;

    writer[3 * PAGE + 9] = 0x37;
    second[3 * PAGE + 15] = 0x38;
    second[8 * PAGE + 5] = 0x85;
    writer[FRAME + PAGE] = 0x91;
    batch.intervals[0].start = (UINT_PTR)writer;
    batch.intervals[0].end = (UINT_PTR)writer + 2 * FRAME;
    batch.intervals[1].start = (UINT_PTR)second;
    batch.intervals[1].end = (UINT_PTR)second + FRAME;
    CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 2 && batch.intervals[0].count == 2 && batch.intervals[1].count == 2);
    CHECK(!query(call, &sample) && sample.epoch > earlier.epoch);
    CHECK(sample.frames[0].pages == ((1 << 3) | (1 << 8)) && sample.frames[1].pages == (1 << 1));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_DELTA, frames, sizeof(frames), &delta, delta_size));
    CHECK(delta.epoch == sample.epoch && delta.frame_count == 2 && delta.frames[0].pages == sample.frames[0].pages);
    CHECK(snapshot[3 * PAGE + 9] == 0x37 && snapshot[3 * PAGE + 15] == 0x38
            && snapshot[8 * PAGE + 5] == 0x85 && snapshot[FRAME + PAGE] == 0x91);
    CHECK(!query(call, &earlier) && earlier.epoch == sample.epoch);
    CHECK(earlier.frames[0].pages == sample.frames[0].pages && earlier.frames[1].pages == sample.frames[1].pages);
    CHECK(!query(call, &sample) && !sample.frames[0].pages && !sample.frames[1].pages);

    writer[4 * PAGE + 1] = 0x41;
    second[7 * PAGE + 6] = 0x76;
    CHECK(!ResetWriteWatch(writer + 4 * PAGE, PAGE));
    dirty_count = sizeof(dirty) / sizeof(*dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, second, FRAME, dirty, &dirty_count, &granularity));
    CHECK(dirty_count == 1 && dirty[0] == second + 7 * PAGE && granularity == PAGE);
    CHECK(!query(call, &sample) && sample.frames[0].pages == ((1 << 4) | (1 << 7)) && !sample.frames[1].pages);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_DELTA, frames, sizeof(frames), &delta, delta_size));
    CHECK(delta.epoch == sample.epoch && delta.frame_count == 1 && delta.frames[0].frame == frames[0]);
    CHECK(delta.frames[0].pages == sample.frames[0].pages);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_WRITE_DELTA, frames, sizeof(frames), &delta, delta_size) && !delta.frame_count);

    writer[FRAME - PAGE] = 0x19;
    writer[FRAME] = 0x90;
    writer[FRAME + 2 * PAGE] = 0x83;
    dirty_count = sizeof(dirty) / sizeof(*dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, writer, 2 * FRAME, dirty, &dirty_count, &granularity));
    CHECK(dirty_count == 3 && dirty[0] == writer + FRAME - PAGE && dirty[1] == writer + FRAME
            && dirty[2] == writer + FRAME + 2 * PAGE && granularity == PAGE);
    CHECK(!query(call, &sample) && sample.frames[0].pages == (1 << 15) && sample.frames[1].pages == (1 | (1 << 2)));

    second[12 * PAGE + 7] = 0xc7;
    CHECK(MapUserPhysicalPages(second, 1, pfns));
    CHECK(!query(call, &sample) && sample.frames[0].pages == 0xffff && !sample.frames[1].pages);
    CHECK(snapshot[12 * PAGE + 7] == 0xc7);
    writer[5 * PAGE] = 0x50;
    CHECK(VirtualFree(writer + 5 * PAGE, PAGE, MEM_DECOMMIT));
    CHECK(!query(call, &sample) && sample.frames[0].pages == (1 << 5) && !sample.frames[1].pages);
    CHECK(snapshot[5 * PAGE] == 0x50);

    guest[FRAME - 1] = 0xdd;
    guest[FRAME] = 0xee;
    storage[0] = (UINT_PTR)guest + FRAME - 1;
    storage[1] = 2;
    CHECK(!call(GAMEOS_NOTIFY_STORAGE_WRITE, storage, sizeof(storage), NULL, 0));
    CHECK(!query(call, &sample) && sample.frames[0].pages == (1 << 15) && sample.frames[1].pages == 1);
    CHECK(snapshot[FRAME - 1] == 0xdd && snapshot[FRAME] == 0xee);

    CHECK(!call(GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease, sizeof(lease), NULL, 0));
    CHECK(query(call, &sample));
    CHECK(MapUserPhysicalPages(writer, 2, NULL) && MapUserPhysicalPages(second, 1, NULL));
    CHECK(MapUserPhysicalPages(guest, 2, NULL));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2);
    CHECK(VirtualFree(guest, 0, MEM_RELEASE) && VirtualFree(writer, 0, MEM_RELEASE) && VirtualFree(second, 0, MEM_RELEASE));
    puts("Alias writes, independent epochs, compact masks, watch resets, remap, decommit and storage writes passed");
    return 0;
}
