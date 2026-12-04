/* Check that an unaligned GameOS memory lease retains its physical frames. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "wine/gameos_memory.h"

#define FRAME_BYTES (64u * 1024u)
#define POOL_FRAMES 262144u
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

static LONG alias_call(graphics_call call, ULONG operation, struct gameos_physical_alias *alias)
{
    return call(operation, alias, sizeof(*alias), NULL, 0);
}

int main(void)
{
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    ULONG_PTR pfns[3], *fill, count, reused;
    struct gameos_physical_alias lease, second;
    BYTE *mapping, *old, *other;

    CHECK(call);
    mapping = VirtualAlloc(NULL, 2 * FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE);
    other = VirtualAlloc(NULL, FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE);
    CHECK(mapping && other);
    count = 3;
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3 && !(pfns[0] % 16));
    CHECK(MapUserPhysicalPages(mapping, 2, pfns));
    CHECK(MapUserPhysicalPages(other, 1, pfns));
    other[FRAME_BYTES - 64] = 0xa5;
    mapping[FRAME_BYTES + 63] = 0x5a;

    lease = (struct gameos_physical_alias){.address = (UINT_PTR)(mapping + FRAME_BYTES - 64), .size = 128};
    second = lease;
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease));
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &second));
    CHECK(lease.cookie && lease.cookie != second.cookie && lease.mapped_size == 2 * FRAME_BYTES);
    CHECK(lease.offset == FRAME_BYTES - 64 && second.offset == lease.offset);
    old = (BYTE *)(UINT_PTR)(lease.base + lease.offset);
    CHECK(old[0] == 0xa5 && old[127] == 0x5a);
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));

    CHECK(MapUserPhysicalPages(mapping, 1, &pfns[2]));
    CHECK(MapUserPhysicalPages(other, 1, NULL));
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));
    CHECK(old[0] == 0xa5 && old[127] == 0x5a);

    /* Exhaust the memfd allocator's frame IDs without mapping or touching their bytes. */
    count = POOL_FRAMES - 1 - 3;
    CHECK((fill = malloc(count * sizeof(*fill))));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, fill) && count == POOL_FRAMES - 1 - 3);
    count = 1;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 1);
    CHECK(old[0] == 0xa5 && old[127] == 0x5a);
    count = 1;
    CHECK(!AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && !count);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    old = (BYTE *)(UINT_PTR)(second.base + second.offset);
    CHECK(old[0] == 0xa5 && old[127] == 0x5a);
    count = 1;
    CHECK(!AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && !count);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &second));
    count = 1;
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && count == 1 && reused == pfns[0]);
    CHECK(MapUserPhysicalPages(other, 1, &reused));
    CHECK(!other[FRAME_BYTES - 64]);
    CHECK(mapping[FRAME_BYTES + 63] == 0x5a);
    free(fill);
    puts("Unaligned cross-frame aliases survived remap and deferred PFN reuse until both releases");
    return 0;
}
