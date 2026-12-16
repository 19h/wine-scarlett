/* Check the GameOS watch contract used by private bindless uploads. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "wine/gameos_memory.h"

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define PAGE_BYTES 4096
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

static void set_interval(struct gameos_watch_interval *iv, BYTE *base, UINT start, UINT end)
{
    iv->start = (UINT_PTR)(base + start * PAGE_BYTES);
    iv->end = (UINT_PTR)(base + end * PAGE_BYTES);
}

static int check_watch_reuse(graphics_call call)
{
    LONG (WINAPI *release)(HANDLE, void **, SIZE_T *, ULONG) =
            (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtFreeVirtualMemory");
    struct gameos_watch_batch batch = {0};
    const SIZE_T cell = 16 * PAGE_BYTES;
    BYTE *base = VirtualAlloc(NULL, 3 * cell, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    SIZE_T size = cell;
    void *hole;
    UINT i;

    CHECK(base && release && !ResetWriteWatch(base, 3 * cell));
    batch.requested = 3;
    for (i = 0; i < 3; ++i) set_interval(&batch.intervals[i], base, 16 * i, 16 * i + 2);
    for (i = 0; i < 3; ++i)
    {
        base[i * cell] = i + 1;
        CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
        CHECK(batch.completed == 3 && batch.intervals[i].count == 1
                && batch.pages[batch.intervals[i].first] == (UINT_PTR)(base + i * cell));
        CHECK(!batch.intervals[(i + 1) % 3].count && !batch.intervals[(i + 2) % 3].count);
    }

    /* A cached extent must not bridge a released hole, even if its first
     * page still belongs to the same write-watch allocation. */
    hole = base + cell;
    CHECK(!release(GetCurrentProcess(), &hole, &size, MEM_RELEASE));
    batch.requested = 1;
    set_interval(&batch.intervals[0], base, 0, 17);
    CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == ~0u);
    CHECK(VirtualAlloc(hole, cell, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == hole);
    set_interval(&batch.intervals[0], base, 16, 18);
    CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == ~0u);
    CHECK(VirtualFree(hole, 0, MEM_RELEASE));
    CHECK(VirtualFree(base, 0, MEM_RELEASE) && VirtualFree(base + 2 * cell, 0, MEM_RELEASE));
    CHECK(VirtualAlloc(base, 3 * cell, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE) == base);
    CHECK(!ResetWriteWatch(base, 3 * cell));
    base[cell + PAGE_BYTES] = 9;
    CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 1 && batch.intervals[0].count == 1
            && batch.pages[0] == (UINT_PTR)(base + cell + PAGE_BYTES));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));
    return 0;
}

static BOOL epoch_current(const struct gameos_read_epoch *epoch)
{
    UINT64 region, global;

    if (!epoch->sequence) return FALSE;
    region = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->region_address, __ATOMIC_ACQUIRE);
    global = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->global_address, __ATOMIC_ACQUIRE);
    return max(region, global) == epoch->sequence;
}

/* A same-address recommit can replace data without setting a write bit.
 * Exercise a range too wide for a two-region readable-prefix stamp. */
static int check_wide_watch(graphics_call call)
{
    const SIZE_T width = 5 * 1024 * 1024;
    BYTE *data = VirtualAlloc(NULL, width + PAGE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    struct gameos_watch_range range = {(UINT_PTR)data, width};
    struct gameos_private_watch_epoch epoch = {0};
    UINT64 enable[] = {(UINT_PTR)data, width};
    unsigned int i;
    DWORD old;

    CHECK(data && !call(GAMEOS_ENABLE_PRIVATE_WATCH, enable, sizeof(enable), NULL, 0));
    data[width - 1] = 0x7d;
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, &range, sizeof(range), &epoch, sizeof(epoch)));
    CHECK(range.allocation_base == (UINT_PTR)data && epoch_current(&epoch.layout));
    CHECK(VirtualProtect(data + width, PAGE_BYTES, PAGE_READONLY, &old));
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, &range, sizeof(range), &epoch, sizeof(epoch)));
    CHECK(epoch.unchanged && epoch_current(&epoch.layout));

    CHECK(VirtualFree(data + width - PAGE_BYTES, PAGE_BYTES, MEM_DECOMMIT));
    CHECK(VirtualAlloc(data + width - PAGE_BYTES, PAGE_BYTES, MEM_COMMIT, PAGE_READWRITE)
            == data + width - PAGE_BYTES);
    CHECK(!data[width - 1] && !epoch_current(&epoch.layout));
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, &range, sizeof(range), &epoch, sizeof(epoch)));
    CHECK(!epoch.unchanged && epoch_current(&epoch.layout));
    /* A reused counter must not make an older range appear current. */
    for (i = 1; i <= 160; ++i)
    {
        struct gameos_watch_range other = {(UINT_PTR)data, width - i * PAGE_BYTES};
        struct gameos_private_watch_epoch stamp = {0};

        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, &other, sizeof(other), &stamp, sizeof(stamp)));
        CHECK(epoch_current(&stamp.layout));
    }
    CHECK(VirtualAlloc(data + width - PAGE_BYTES, PAGE_BYTES, MEM_RESET, PAGE_READWRITE)
            == data + width - PAGE_BYTES);
    CHECK(!epoch_current(&epoch.layout));
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, &range, sizeof(range), &epoch, sizeof(epoch)));
    CHECK(!epoch.unchanged && epoch_current(&epoch.layout));
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    return 0;
}

int main(int argc, char **argv)
{
    const BOOL test_epochs = argc > 1 && !strcmp(argv[1], "--epochs");
    const SIZE_T remap_offset = test_epochs ? 4 * 1024 * 1024 : 0;
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    BYTE *base = VirtualAlloc(NULL, 16 * PAGE_BYTES, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    struct gameos_watch_batch batch = {0};
    struct gameos_watch_range ranges[6] = {0};
    struct gameos_private_watch_epoch epoch = {0};
    ULONG_PTR count;
    void *dirty[8];
    DWORD gran, old;
    UINT64 enable[2];
    HANDLE read_pipe, write_pipe, section;
    BYTE *read_view, *write_view;
    ULONG_PTR pfns[2];

    CHECK(call && base && !check_watch_reuse(call));
    if (test_epochs) CHECK(!check_wide_watch(call));
    CHECK(!ResetWriteWatch(base, 16 * PAGE_BYTES));
    base[PAGE_BYTES] = 9;
    base[3 * PAGE_BYTES] = 11;
    base[5 * PAGE_BYTES] = 13;
    base[10 * PAGE_BYTES] = 15;
    batch.requested = 3;
    set_interval(&batch.intervals[0], base, 0, 2);
    set_interval(&batch.intervals[1], base, 4, 6);
    set_interval(&batch.intervals[2], base, 8, 10);
    CHECK(!call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0));
    CHECK(batch.completed == 3 && batch.intervals[0].count == 1
            && batch.intervals[1].count == 1 && batch.intervals[2].count == 0);
    CHECK(batch.pages[batch.intervals[0].first] == (UINT_PTR)(base + PAGE_BYTES));
    CHECK(batch.pages[batch.intervals[1].first] == (UINT_PTR)(base + 5 * PAGE_BYTES));
    count = sizeof(dirty) / sizeof(*dirty);
    CHECK(!GetWriteWatch(0, base, 16 * PAGE_BYTES, dirty, &count, &gran));
    CHECK(count == 2 && dirty[0] == base + 3 * PAGE_BYTES && dirty[1] == base + 10 * PAGE_BYTES);

    /* A decommitted gap can change again before the next submission. */
    CHECK(VirtualFree(base + 3 * PAGE_BYTES, PAGE_BYTES, MEM_DECOMMIT));
    CHECK(VirtualProtect(base + 10 * PAGE_BYTES, PAGE_BYTES, PAGE_READWRITE | PAGE_GUARD, &old));
    ranges[0] = (struct gameos_watch_range){ (UINT_PTR)base + 1, 8, 0 };
    ranges[1] = (struct gameos_watch_range){ (UINT_PTR)base + 16, 8, 0 };
    ranges[2] = (struct gameos_watch_range){ (UINT_PTR)base + 2 * PAGE_BYTES, 2 * PAGE_BYTES, 0 };
    ranges[3] = (struct gameos_watch_range){ (UINT_PTR)base + 3 * PAGE_BYTES, PAGE_BYTES, 0 };
    ranges[4] = (struct gameos_watch_range){ (UINT_PTR)base + 10 * PAGE_BYTES, PAGE_BYTES, 0 };
    ranges[5] = (struct gameos_watch_range){ (UINT_PTR)base + 11 * PAGE_BYTES, PAGE_BYTES, 0 };
    CHECK(!call(GAMEOS_QUERY_WATCH_EXTENTS, ranges, sizeof(ranges), NULL, 0));
    CHECK(ranges[0].allocation_base == (UINT_PTR)base && ranges[1].allocation_base == (UINT_PTR)base);
    CHECK(!ranges[2].allocation_base && ranges[3].allocation_base == GAMEOS_WATCH_INACCESSIBLE);
    CHECK(ranges[4].allocation_base == GAMEOS_WATCH_INACCESSIBLE && ranges[5].allocation_base == (UINT_PTR)base);
    CHECK(VirtualAlloc(base + 3 * PAGE_BYTES, PAGE_BYTES, MEM_COMMIT, PAGE_READWRITE));
    CHECK(!call(GAMEOS_QUERY_WATCH_EXTENTS, ranges, sizeof(ranges), NULL, 0));
    CHECK(ranges[2].allocation_base == (UINT_PTR)base && ranges[3].allocation_base == (UINT_PTR)base);
    enable[0] = (UINT_PTR)base;
    enable[1] = PAGE_BYTES;
    CHECK(call(GAMEOS_ENABLE_PRIVATE_WATCH, enable, sizeof(enable), NULL, 0));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));

    base = VirtualAlloc(NULL, 16 * PAGE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(base);
    enable[0] = (UINT_PTR)base;
    enable[1] = 16 * PAGE_BYTES;
    CHECK(!call(GAMEOS_ENABLE_PRIVATE_WATCH, enable, sizeof(enable), NULL, 0));
    ranges[0] = (struct gameos_watch_range){ (UINT_PTR)base + 4, PAGE_BYTES, 0 };
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), NULL, 0)
            && ranges[0].allocation_base == (UINT_PTR)base);
    if (test_epochs)
    {
        unsigned int i;

        CHECK(call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch) - 1));
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(epoch_current(&epoch.layout));
        base[5] = 7;
        CHECK(epoch_current(&epoch.layout));
        CHECK(VirtualProtect(base + 3 * PAGE_BYTES, PAGE_BYTES, PAGE_READONLY, &old));
        CHECK(!epoch_current(&epoch.layout));
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(epoch.unchanged && epoch_current(&epoch.layout));
        CHECK(VirtualProtect(base, 2 * PAGE_BYTES, PAGE_READONLY, &old) && !epoch_current(&epoch.layout));
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(!epoch.unchanged && epoch_current(&epoch.layout));
        CHECK(VirtualProtect(base, PAGE_BYTES, PAGE_READWRITE, &old));
        CHECK(VirtualProtect(base + PAGE_BYTES, PAGE_BYTES, PAGE_READWRITE, &old));
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(epoch_current(&epoch.layout));
        CHECK(VirtualAlloc(base, PAGE_BYTES, MEM_RESET, PAGE_READWRITE) == base && !epoch_current(&epoch.layout));
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(!epoch.unchanged && epoch_current(&epoch.layout));
        for (i = 0; i < 270; ++i)
            CHECK(VirtualProtect(base + 3 * PAGE_BYTES, PAGE_BYTES, (i & 1) ? PAGE_READONLY : PAGE_READWRITE, &old));
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(!epoch.unchanged && epoch_current(&epoch.layout));
    }
    CHECK(!ResetWriteWatch(base, 16 * PAGE_BYTES));
    CHECK(CreatePipe(&read_pipe, &write_pipe, NULL, 0));
    CHECK(WriteFile(write_pipe, "dirty", 5, &old, NULL) && old == 5);
    CHECK(ReadFile(read_pipe, base + 2 * PAGE_BYTES, 5, &old, NULL) && old == 5);
    count = sizeof(dirty) / sizeof(*dirty);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, base, 16 * PAGE_BYTES, dirty, &count, &gran)
            && count == 1 && dirty[0] == base + 2 * PAGE_BYTES);
    CHECK(CloseHandle(read_pipe) && CloseHandle(write_pipe));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));

    section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4 * PAGE_BYTES, NULL);
    CHECK(section);
    read_view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    write_view = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0);
    CHECK(read_view && write_view);
    write_view[0] = 27;
    CHECK(read_view[0] == 27);
    enable[0] = (UINT_PTR)read_view;
    enable[1] = PAGE_BYTES;
    CHECK(call(GAMEOS_ENABLE_PRIVATE_WATCH, enable, sizeof(enable), NULL, 0));
    ranges[0] = (struct gameos_watch_range){ (UINT_PTR)read_view, PAGE_BYTES, 0 };
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), NULL, 0) && !ranges[0].allocation_base);
    CHECK(UnmapViewOfFile(read_view) && UnmapViewOfFile(write_view) && CloseHandle(section));

    count = 2;
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 2 && !(pfns[0] % 16));
    read_view = VirtualAlloc(NULL, remap_offset + 16 * PAGE_BYTES, MEM_RESERVE | (test_epochs ? MEM_COMMIT : 0), PAGE_READWRITE);
    write_view = VirtualAlloc(NULL, 16 * PAGE_BYTES, MEM_RESERVE, PAGE_READWRITE);
    CHECK(read_view && write_view);
    enable[0] = (UINT_PTR)read_view;
    enable[1] = PAGE_BYTES;
    CHECK(!call(GAMEOS_ENABLE_PRIVATE_WATCH, enable, sizeof(enable), NULL, 0));
    if (test_epochs)
    {
        ranges[0] = (struct gameos_watch_range){ (UINT_PTR)read_view, PAGE_BYTES, 0 };
        CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), &epoch, sizeof(epoch)));
        CHECK(epoch_current(&epoch.layout));
    }
    CHECK(MapUserPhysicalPages(read_view + remap_offset, 1, pfns) && MapUserPhysicalPages(write_view, 1, pfns));
    if (test_epochs) CHECK(!epoch_current(&epoch.layout));
    write_view[0] = 38;
    CHECK(read_view[remap_offset] == 38);
    ranges[0] = (struct gameos_watch_range){ (UINT_PTR)read_view, PAGE_BYTES, 0 };
    CHECK(!call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, sizeof(ranges[0]), NULL, 0) && !ranges[0].allocation_base);
    CHECK(call(GAMEOS_ENABLE_PRIVATE_WATCH, enable, sizeof(enable), NULL, 0));
    CHECK(MapUserPhysicalPages(read_view + remap_offset, 1, NULL) && MapUserPhysicalPages(write_view, 1, NULL));
    CHECK(VirtualFree(read_view, 0, MEM_RELEASE) && VirtualFree(write_view, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    if (test_epochs) puts("Private watch epochs rejected protection, reset and disjoint physical alias changes");
    puts("Private CPU and file writes, guard, recommit and section and physical alias rejection passed");
    return 0;
}
