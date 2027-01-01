/* Delayed GPU publication must not write through a reused guest VA. */
#include <windows.h>
#include <stdio.h>
#include "wine/gameos_memory.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while (0)

typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);
static graphics_call call;

static BOOL capture(struct gameos_readback *copy)
{
    struct gameos_read_range range = {copy->address, (UINT64)(copy->rows - 1) * copy->pitch + copy->row_bytes};

    return !call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &copy->epoch, sizeof(copy->epoch))
            && range.readable == range.size && copy->epoch.sequence;
}

static LONG publish(struct gameos_readback *copy)
{
    return call(GAMEOS_PUBLISH_READBACK, copy, sizeof(*copy), NULL, 0);
}

static int test(DWORD flags)
{
    const SIZE_T size = 4 << 20;
    BYTE *base, *dst, source[8192];
    struct gameos_readback copy = {0}, bad;
    DWORD old;
    unsigned int i;

    base = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT | flags, PAGE_READWRITE);
    CHECK(base);
    dst = (BYTE *)(((UINT_PTR)base + (2 << 20)) & ~(UINT_PTR)((2 << 20) - 1)) - 4096;
    memset(source, 0x37, sizeof(source));
    memset(dst, 0xcb, sizeof(source));
    copy.address = (UINT_PTR)dst;
    copy.source = (UINT_PTR)source;
    copy.rows = 32;
    copy.pitch = 256;
    copy.row_bytes = 193;
    CHECK(capture(&copy));
    if (flags) CHECK(!ResetWriteWatch(dst, sizeof(source)));
    CHECK(!publish(&copy));
    for (i = 0; i < sizeof(source); ++i) CHECK(dst[i] == (i % 256 < 193 ? 0x37 : 0xcb));
    if (flags)
    {
        void *dirty[2];
        ULONG_PTR count = 2;
        DWORD granularity;

        CHECK(!GetWriteWatch(0, dst, sizeof(source), dirty, &count, &granularity));
        CHECK(count == 2 && dirty[0] == dst && dirty[1] == dst + 4096);
    }

    bad = copy;
    bad.epoch.region_address = 1;
    CHECK(publish(&bad));
    bad = copy;
    bad.row_bytes = bad.pitch + 1;
    CHECK(publish(&bad));
    bad = copy;
    bad.rows = ~0u;
    CHECK(publish(&bad));
    bad = copy;
    bad.address = ~(UINT64)0 - 4095;
    CHECK(publish(&bad));

    memset(source, 0x55, sizeof(source));
    CHECK(VirtualProtect(dst + 4096, 4096, PAGE_READONLY, &old));
    CHECK(publish(&copy));
    CHECK(capture(&copy));
    CHECK(publish(&copy));
    CHECK(dst[0] == 0x37 && dst[4096] == 0x37);
    CHECK(VirtualProtect(dst + 4096, 4096, PAGE_READWRITE | PAGE_GUARD, &old));
    CHECK(publish(&copy));
    CHECK(VirtualProtect(dst + 4096, 4096, PAGE_READWRITE, &old));
    CHECK(old == (PAGE_READWRITE | PAGE_GUARD));
    CHECK(publish(&copy));
    CHECK(capture(&copy));
    CHECK(VirtualFree(dst + 4096, 4096, MEM_DECOMMIT));
    CHECK(VirtualAlloc(dst + 4096, 4096, MEM_COMMIT, PAGE_READWRITE) == dst + 4096);
    dst[4096] = 0x88;
    CHECK(publish(&copy));
    CHECK(dst[0] == 0x37 && dst[4096] == 0x88);
    CHECK(capture(&copy));
    CHECK(VirtualAlloc(dst, 4096, MEM_RESET, PAGE_READWRITE) == dst);
    CHECK(publish(&copy));
    CHECK(dst[4096] == 0x88);

    CHECK(capture(&copy));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));
    CHECK(VirtualAlloc(base, size, MEM_RESERVE | MEM_COMMIT | flags, PAGE_READWRITE) == base);
    dst[0] = 0x41;
    CHECK(publish(&copy));
    CHECK(dst[0] == 0x41);
    copy.row_bytes = copy.pitch;
    CHECK(capture(&copy));
    CHECK(!publish(&copy));
    CHECK(!memcmp(dst, source, sizeof(source)));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));
    return 0;
}

/* Packed rows may use streaming stores. Exercise the size and alignment
 * boundaries, including an unaligned source and watched destinations. */
static int test_packed(DWORD flags)
{
    static const unsigned int sizes[] = {32767, 32768, 32769, 32896, 262144};
    enum { PAGE = 4096, SIZE = 262144 };
    struct gameos_readback copy = {0};
    BYTE *base, *dst, *src;
    unsigned int i, j;

    CHECK((base = VirtualAlloc(NULL, SIZE + 2 * PAGE, MEM_RESERVE | MEM_COMMIT | flags, PAGE_READWRITE)));
    CHECK((src = VirtualAlloc(NULL, SIZE + PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (i = 0; i < SIZE + PAGE; ++i) src[i] = (BYTE)((i * 17) ^ (i >> 6));
    for (i = 0; i < ARRAYSIZE(sizes); ++i)
    {
        for (j = 0; j < 3; ++j)
        {
            unsigned int size = sizes[i];
            unsigned int offset = j == 2 ? 1 : 0;

            dst = base + PAGE + offset;
            memset(base, 0xcb, SIZE + 2 * PAGE);
            copy.address = (UINT_PTR)dst;
            copy.source = (UINT_PTR)(src + j);
            copy.rows = 1;
            copy.pitch = copy.row_bytes = size;
            CHECK(capture(&copy));
            if (flags) CHECK(!ResetWriteWatch(base, SIZE + 2 * PAGE));
            CHECK(!publish(&copy));
            CHECK(!memcmp(dst, src + j, size));
            CHECK(dst[-1] == 0xcb && dst[size] == 0xcb);
            if (flags)
            {
                void *dirty[SIZE / PAGE + 2];
                ULONG_PTR count = ARRAYSIZE(dirty);
                DWORD granularity;
                unsigned int k;

                CHECK(!GetWriteWatch(0, base, SIZE + 2 * PAGE, dirty, &count, &granularity));
                CHECK(granularity == PAGE && count == (size + offset + PAGE - 1) / PAGE);
                for (k = 0; k < count; ++k) CHECK(dirty[k] == base + (k + 1) * PAGE);
            }
        }
    }
    CHECK(VirtualFree(src, 0, MEM_RELEASE));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));
    return 0;
}

/* Start one page before a region boundary. A four MiB copy then touches
 * three consecutive layout regions. No single region can prove it current. */
static int test_unaligned(DWORD flags)
{
    enum { REGION = 2 << 20, PAGE = 4096, SIZE = REGION * 2 };
    struct gameos_readback copy = {0}, bad;
    BYTE *base, *right, *dst, *src;
    DWORD old;
    unsigned int i;

    CHECK((base = VirtualAlloc(NULL, 6 * REGION, MEM_RESERVE | MEM_COMMIT | flags, PAGE_READWRITE)));
    CHECK((src = VirtualAlloc(NULL, SIZE + PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    right = (BYTE *)(((UINT_PTR)base + 2 * REGION) & ~(UINT_PTR)(REGION - 1));
    dst = right - PAGE;
    copy.address = (UINT_PTR)dst;
    copy.source = (UINT_PTR)src;
    copy.rows = SIZE / PAGE;
    copy.pitch = copy.row_bytes = PAGE;
    memset(src, 0x37, SIZE);
    memset(dst, 0xcb, SIZE);
    CHECK(capture(&copy));
    CHECK(VirtualProtect(right + SIZE, PAGE, PAGE_READONLY, &old));
    CHECK(!publish(&copy));
    CHECK(!memcmp(dst, src, SIZE));
    bad = copy;
    ++bad.rows;
    CHECK(publish(&bad));
    CHECK(!capture(&bad));

    memset(src, 0x55, SIZE);
    for (i = 0; i < 3; ++i)
    {
        BYTE *page = i ? right + (i - 1) * REGION : dst;
        CHECK(capture(&copy));
        CHECK(VirtualFree(page, PAGE, MEM_DECOMMIT));
        CHECK(VirtualAlloc(page, PAGE, MEM_COMMIT, PAGE_READWRITE) == page);
        page[0] = 0x41;
        CHECK(publish(&copy));
        CHECK(page[0] == 0x41 && dst[SIZE - 1] == 0x37);
    }
    CHECK(capture(&copy));
    CHECK(!publish(&copy));
    CHECK(!memcmp(dst, src, SIZE));
    CHECK(VirtualFree(src, 0, MEM_RELEASE));
    CHECK(VirtualFree(base, 0, MEM_RELEASE));
    return 0;
}

int main(void)
{
    call = (graphics_call)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    CHECK(call);
    CHECK(!test(0));
    CHECK(!test(MEM_WRITE_WATCH));
    CHECK(!test_packed(0));
    CHECK(!test_packed(MEM_WRITE_WATCH));
    CHECK(!test_unaligned(0));
    CHECK(!test_unaligned(MEM_WRITE_WATCH));
    puts("readback publication passed");
    return 0;
}
