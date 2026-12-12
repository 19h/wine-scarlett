/* Test GameOS watch plans independently of Vulkan. */
#include <windows.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wine/gameos_memory.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

enum { PAGE = 4096, TILE = 65536, UNIFORM = 6102, SPLIT = 209, HOLES = 99,
        RANGES = UNIFORM + SPLIT + HOLES, SLICES = 3 * RANGES, BATCH = 128, PASSES = 100 };

static LONG query_plan(graphics_call call, struct gameos_watch_plan *plan, unsigned int count,
        struct gameos_watch_slice *slices, unsigned int capacity)
{
    return call(GAMEOS_QUERY_WATCH_PLAN, plan, offsetof(struct gameos_watch_plan, ranges) + count * sizeof(plan->ranges[0]),
            slices, capacity * sizeof(*slices));
}

static bool region(BYTE *allocation, BYTE *start, BYTE *end, DWORD state, DWORD protection)
{
    MEMORY_BASIC_INFORMATION info;

    return VirtualQuery(start + 37, &info, sizeof(info)) == sizeof(info)
            && info.AllocationBase == allocation && info.BaseAddress == start
            && info.RegionSize == (SIZE_T)(end - start) && info.State == state
            && info.Protect == protection && info.Type == MEM_PRIVATE;
}

static int query_runs(void)
{
    enum { SIZE = 256 * 1024 * 1024, N = 2048 };
    LARGE_INTEGER before, after, frequency;
    BYTE *data, *end, *other, *split;
    LONGLONG ticks = 0;
    unsigned int i;
    DWORD old;

    CHECK((data = VirtualAlloc(NULL, SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    CHECK((other = VirtualAlloc(NULL, PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    end = data + SIZE;
    split = data + SIZE / 2;
    CHECK(region(data, split, end, MEM_COMMIT, PAGE_READWRITE));
    QueryPerformanceFrequency(&frequency);
    for (i = 0; i < N; ++i)
    {
        CHECK(VirtualProtect(other, PAGE, i % 2 ? PAGE_READWRITE : PAGE_NOACCESS, &old));
        QueryPerformanceCounter(&before);
        CHECK(region(data, split - i * PAGE, end, MEM_COMMIT, PAGE_READWRITE));
        QueryPerformanceCounter(&after);
        ticks += after.QuadPart - before.QuadPart;
    }
    printf("%u queries during unrelated protection changes in %.3f ms\n", N,
            1000.0 * ticks / frequency.QuadPart);
    CHECK(region(data, data, end, MEM_COMMIT, PAGE_READWRITE));
    CHECK(VirtualProtect(split, PAGE, PAGE_READONLY, &old));
    CHECK(region(data, split + PAGE, end, MEM_COMMIT, PAGE_READWRITE));
    /* A backwards scan can end before the cached suffix, or touch it
     * with a different protection. Neither case may merge the runs. */
    CHECK(region(data, data, split, MEM_COMMIT, PAGE_READWRITE));
    CHECK(region(data, split + PAGE, end, MEM_COMMIT, PAGE_READWRITE));
    CHECK(region(data, split, split + PAGE, MEM_COMMIT, PAGE_READONLY));
    CHECK(region(data, data, split, MEM_COMMIT, PAGE_READWRITE));
    /* Changing only the excluded page must extend the preceding run. */
    CHECK(VirtualProtect(split, PAGE, PAGE_READWRITE, &old));
    CHECK(region(data, data, end, MEM_COMMIT, PAGE_READWRITE));
    CHECK(VirtualProtect(end - PAGE, PAGE, PAGE_GUARD | PAGE_READWRITE, &old));
    CHECK(region(data, data, end - PAGE, MEM_COMMIT, PAGE_READWRITE));
    CHECK(region(data, end - PAGE, end, MEM_COMMIT, PAGE_GUARD | PAGE_READWRITE));
    CHECK(VirtualProtect(data, PAGE, PAGE_NOACCESS, &old));
    CHECK(region(data, data + PAGE, end - PAGE, MEM_COMMIT, PAGE_READWRITE));
    CHECK(region(data, data, data + PAGE, MEM_COMMIT, PAGE_NOACCESS));
    CHECK(region(data, data + PAGE, end - PAGE, MEM_COMMIT, PAGE_READWRITE));
    CHECK(VirtualFree(split, PAGE, MEM_DECOMMIT));
    for (i = 0; i < 512; ++i)
        CHECK(VirtualProtect(other, PAGE, i % 2 ? PAGE_READWRITE : PAGE_NOACCESS, &old));
    CHECK(region(data, data + PAGE, split, MEM_COMMIT, PAGE_READWRITE));
    CHECK(region(data, split, split + PAGE, MEM_RESERVE, 0));
    CHECK(VirtualAlloc(split, PAGE, MEM_COMMIT, PAGE_READWRITE) == split);
    CHECK(region(data, data + PAGE, end - PAGE, MEM_COMMIT, PAGE_READWRITE));
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    CHECK(VirtualAlloc(data, SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY) == data);
    CHECK(region(data, data + PAGE, end, MEM_COMMIT, PAGE_READONLY));
    CHECK(VirtualFree(data, 0, MEM_RELEASE) && VirtualFree(other, 0, MEM_RELEASE));
    puts("VirtualQuery followed run boundaries, journal wrap and allocation replacement");
    return 0;
}

static int parity(graphics_call call, struct gameos_watch_plan *plan, struct gameos_watch_slice *slices)
{
    ULONG_PTR count = 3;
    void *dirty[3];
    DWORD granularity, saved;
    UINT64 watch_args[2], classified, validated;
    unsigned int i;
    BYTE *data, *other;

    CHECK((data = VirtualAlloc(NULL, 3 * PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    plan->ranges[0] = (struct gameos_watch_sliced_range){(UINT_PTR)data + 64, 3 * PAGE - 64};
    CHECK(!query_plan(call, plan, 1, slices, 3));
    CHECK(plan->ranges[0].count == ~0u);
    classified = plan->classified_generation;

    watch_args[0] = (UINT_PTR)data;
    watch_args[1] = 3 * PAGE;
    CHECK(!call(GAMEOS_ENABLE_PRIVATE_WATCH, watch_args, sizeof(watch_args), NULL, 0));
    CHECK(!query_plan(call, plan, 1, slices, 3));
    CHECK(plan->ranges[0].count == 1 && plan->classified_generation != classified);
    CHECK(slices[0].start == (UINT_PTR)data && slices[0].end == (UINT_PTR)data + 3 * PAGE);
    classified = plan->classified_generation;
    validated = plan->validated_generation;

    CHECK(!ResetWriteWatch(data, 3 * PAGE));
    data[64] = 0xa5;
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, data, 3 * PAGE, dirty, &count, &granularity));
    CHECK(count == 1 && dirty[0] == data);
    CHECK(!query_plan(call, plan, 1, slices, 3));
    CHECK(plan->classified_generation == classified && plan->validated_generation == validated);
    /* With the same query and epochs the output is left alone. */
    slices[0].allocation_base = 0;
    CHECK(!query_plan(call, plan, 1, slices, 3) && !slices[0].allocation_base);
    slices[0].allocation_base = (UINT_PTR)data;

    CHECK((other = VirtualAlloc(NULL, PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    CHECK(!query_plan(call, plan, 1, slices, 3));
    CHECK(plan->classified_generation == classified && plan->validated_generation != validated);

    CHECK(VirtualProtect(data + PAGE, PAGE, PAGE_NOACCESS, &saved));
    CHECK(!query_plan(call, plan, 1, slices, 3));
    CHECK(plan->classified_generation != classified && plan->ranges[0].count == 2);
    CHECK(slices[0].end == (UINT_PTR)data + PAGE && slices[1].start == (UINT_PTR)data + 2 * PAGE);
    CHECK(slices[0].allocation_base == (UINT_PTR)data && slices[1].allocation_base == (UINT_PTR)data);
    CHECK(VirtualProtect(data + PAGE, PAGE, saved, &saved));
    CHECK(!query_plan(call, plan, 1, slices, 3) && plan->ranges[0].count == 1);

    /* A hole inside the envelope but outside the requested spans. */
    plan->ranges[0].size = PAGE - 64;
    plan->ranges[1] = (struct gameos_watch_sliced_range){(UINT_PTR)data + 2 * PAGE, PAGE};
    plan->validated_generation = 0;
    CHECK(!query_plan(call, plan, 2, slices, 3));
    classified = plan->classified_generation;
    CHECK(VirtualProtect(data + PAGE, PAGE, PAGE_NOACCESS, &saved));
    CHECK(!query_plan(call, plan, 2, slices, 3) && plan->classified_generation == classified);
    CHECK(VirtualProtect(data + PAGE, PAGE, saved, &saved));
    CHECK(!query_plan(call, plan, 2, slices, 3) && plan->classified_generation == classified);

    /* The relevant change ages out of the journal before the next query. */
    CHECK(VirtualProtect(data, PAGE, PAGE_NOACCESS, &saved));
    for (i = 0; i < 300; ++i)
    {
        DWORD previous;

        CHECK(VirtualProtect(other, PAGE, i % 2 ? PAGE_READWRITE : PAGE_NOACCESS, &previous));
    }
    CHECK(!query_plan(call, plan, 2, slices, 3));
    CHECK(plan->classified_generation != classified && !plan->ranges[0].count);
    CHECK(VirtualFree(other, 0, MEM_RELEASE));

    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    CHECK(VirtualAlloc(data, 3 * PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == data);
    classified = plan->classified_generation;
    CHECK(!query_plan(call, plan, 2, slices, 3) && plan->ranges[0].count == ~0u && plan->ranges[1].count == ~0u);
    CHECK(plan->classified_generation != classified);
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    puts("watch plan followed enrollment, protection and same-address allocation replacement");
    return query_runs();
}

static int timing(graphics_call call, struct gameos_watch_plan *plan, struct gameos_watch_slice *out, bool retained)
{
    LARGE_INTEGER before, after, frequency;
    UINT64 ticks = 0;
    BYTE *flat, *holes;
    unsigned int i, pass;

    CHECK(QueryPerformanceFrequency(&frequency));
    CHECK((flat = VirtualAlloc(NULL, 256 * TILE, MEM_WRITE_WATCH | MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    CHECK((holes = VirtualAlloc(NULL, 5 * SPLIT * TILE, MEM_WRITE_WATCH | MEM_RESERVE, PAGE_READWRITE)));
    for (i = 0; i < UNIFORM; ++i)
        plan->ranges[i] = (struct gameos_watch_sliced_range){(UINT_PTR)(flat + (i * 131 % 240) * TILE),
                i % 23 ? PAGE : 8 * TILE};
    for (i = 0; i < SPLIT; ++i)
    {
        BYTE *base = holes + i * 5 * TILE;

        CHECK(VirtualAlloc(base, TILE, MEM_COMMIT, PAGE_READWRITE) == base);
        CHECK(VirtualAlloc(base + 2 * TILE, TILE, MEM_COMMIT, PAGE_READWRITE) == base + 2 * TILE);
        CHECK(VirtualAlloc(base + 4 * TILE, TILE, MEM_COMMIT, PAGE_READWRITE) == base + 4 * TILE);
        plan->ranges[UNIFORM + i] = (struct gameos_watch_sliced_range){(UINT_PTR)base, 5 * TILE};
    }
    for (i = 0; i < HOLES; ++i)
        plan->ranges[UNIFORM + SPLIT + i] = (struct gameos_watch_sliced_range){(UINT_PTR)(holes + (5 * i + 1) * TILE), TILE};

    for (pass = 0; pass <= PASSES; ++pass)
    {
        unsigned int slices = 0;

        QueryPerformanceCounter(&before);
        if (retained) CHECK(!query_plan(call, plan, RANGES, out, SLICES));
        else
        {
            for (i = 0; i < RANGES; i += BATCH)
            {
                unsigned int n = min(RANGES - i, BATCH);

                CHECK(!call(GAMEOS_QUERY_WATCH_SLICES, &plan->ranges[i], n * sizeof(plan->ranges[0]),
                        &out[3 * i], 3 * n * sizeof(out[0])));
            }
        }
        for (i = 0; i < RANGES; ++i) slices += plan->ranges[i].count;
        QueryPerformanceCounter(&after);
        CHECK(slices == UNIFORM + 3 * SPLIT);
        if (pass) ticks += after.QuadPart - before.QuadPart;
    }
    printf("%s %u ranges, %u slices, %.3f ms/pass\n", retained ? "Retained" : "Batched", RANGES,
            UNIFORM + 3 * SPLIT, 1000.0 * ticks / frequency.QuadPart / PASSES);
    CHECK(VirtualFree(flat, 0, MEM_RELEASE) && VirtualFree(holes, 0, MEM_RELEASE));
    return 0;
}

int main(int argc, char **argv)
{
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    bool retained = argc == 2 && !strcmp(argv[1], "--retained"), batched = argc == 2 && !strcmp(argv[1], "--batched");
    struct gameos_watch_plan *plan;
    struct gameos_watch_slice *slices;
    int status;

    CHECK((argc == 1 || retained || batched) && call);
    CHECK((plan = calloc(1, offsetof(struct gameos_watch_plan, ranges) + RANGES * sizeof(plan->ranges[0]))));
    CHECK((slices = calloc(SLICES, sizeof(*slices))));
    status = argc == 1 ? parity(call, plan, slices) : timing(call, plan, slices, retained);
    free(slices);
    free(plan);
    return status;
}
