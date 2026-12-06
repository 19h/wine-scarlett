/* Check that an unaligned GameOS memory lease retains its physical frames. */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wine/gameos_memory.h"

#define FRAME_BYTES (64u * 1024u)
#define POOL_FRAMES 262144u
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

static LONG alias_call(graphics_call call, ULONG operation, struct gameos_physical_alias *alias)
{
    return call(operation, alias, sizeof(*alias), NULL, 0);
}

static int test_writer_mappings(graphics_call call, BYTE *mapping, BYTE *other, ULONG_PTR *pfn)
{
    struct
    {
        UINT64 generation;
        UINT32 frame_count;
        UINT32 frames[2];
    } input = {0, 1, {*pfn / 16}};
    struct
    {
        UINT64 generation;
        UINT32 mapping_count;
        UINT32 page_size;
        struct gameos_physical_mapping mappings[3];
    } output = {0};
    const ULONG input_size = offsetof(struct gameos_physical_mapping_query, frames) + sizeof(UINT32);
    const ULONG header_size = offsetof(struct gameos_physical_mappings, mappings);
    const ULONG output_size = header_size + 2 * sizeof(*output.mappings);
    unsigned int other_index;
    UINT64 generation;

    output.mappings[2].address = 0x1234;
    CHECK(call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size, &output, header_size) == STATUS_BUFFER_TOO_SMALL);
    CHECK(!output.generation && output.mapping_count == 2 && output.page_size == 4096);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size, &output, output_size));
    CHECK(output.generation && output.mapping_count == 2 && output.mappings[2].address == 0x1234);
    other_index = output.mappings[1].address == (UINT_PTR)other;
    CHECK(output.mappings[1 - other_index].address == (UINT_PTR)mapping);
    CHECK(output.mappings[other_index].address == (UINT_PTR)other);
    CHECK(output.mappings[0].frame == input.frames[0] && output.mappings[1].frame == input.frames[0]);
    CHECK(output.mappings[0].pages == 0xffff && output.mappings[1].pages == 0xffff);
    input.generation = output.generation;
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size, &output, header_size));
    CHECK(output.generation == input.generation && !output.mapping_count);

    CHECK(VirtualFree(other + 4096, 4096, MEM_DECOMMIT));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size, &output, output_size));
    CHECK(output.generation != input.generation && output.mapping_count == 2);
    CHECK(output.mappings[other_index].pages == 0xfffd && output.mappings[1 - other_index].pages == 0xffff);
    generation = output.generation;
    CHECK(MapUserPhysicalPages(other, 1, pfn));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size, &output, output_size));
    CHECK(output.generation != generation && output.mapping_count == 2 && output.mappings[other_index].pages == 0xffff);

    input.generation = output.generation;
    CHECK(MapUserPhysicalPages(other, 1, NULL));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size, &output, output_size));
    CHECK(output.generation != input.generation && output.mapping_count == 1
            && output.mappings[0].address == (UINT_PTR)mapping);
    CHECK(MapUserPhysicalPages(other, 1, pfn));
    input.frame_count = 2;
    input.frames[1] = input.frames[0];
    CHECK(call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &input, input_size + sizeof(UINT32), &output, output_size)
            == STATUS_INVALID_PARAMETER);
    return 0;
}

static int test_mixed_tiles(graphics_call call, ULONG_PTR *pfn, BOOL indexed)
{
    struct gameos_physical_alias_index index = {0};
    void *proof = indexed ? &index : NULL;
    ULONG proof_size = indexed ? sizeof(index) : 0;
    struct
    {
        UINT32 frame_size, frame_count, flags, reserved;
        struct gameos_physical_tile tiles[2];
    } snapshot = {0};
    struct
    {
        UINT64 mapping_generation, protection_generation;
        UINT32 count, flags;
        struct gameos_physical_alias_check checks[2];
    } batch = {.count = 2};
    struct gameos_physical_alias lease = {0}, legacy, full;
    struct gameos_physical_allocation allocation = {.frame = *pfn / 16};
    BYTE *view;

    CHECK((view = VirtualAlloc(NULL, 2 * FRAME_BYTES, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    lease.address = (UINT_PTR)(view + FRAME_BYTES - 64);
    lease.size = 128;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES, &lease, sizeof(lease), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.flags == GAMEOS_PHYSICAL_TILES_RESERVED && !snapshot.tiles[0].frame && !snapshot.tiles[1].frame);
    CHECK(MapUserPhysicalPages(view, 1, pfn));
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease) == STATUS_NOT_MAPPED_VIEW);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    legacy = lease;
    CHECK(alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &legacy) == STATUS_NOT_MAPPED_VIEW);
    CHECK(call(GAMEOS_ACQUIRE_PHYSICAL_TILES, &lease, sizeof(lease), &snapshot,
            offsetof(struct gameos_physical_tiles, tiles)) == STATUS_BUFFER_TOO_SMALL);
    CHECK(snapshot.frame_size == FRAME_BYTES && snapshot.frame_count == 2 && !lease.cookie);
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES, &lease, sizeof(lease), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.flags == GAMEOS_PHYSICAL_TILES_RESERVED);
    CHECK(snapshot.tiles[0].frame == allocation.frame && snapshot.tiles[0].pages == 0xffff
            && snapshot.tiles[0].allocation);
    CHECK(!snapshot.tiles[1].frame && !snapshot.tiles[1].pages && !snapshot.tiles[1].allocation);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_ALLOCATIONS, &allocation, sizeof(allocation), NULL, 0)
            && allocation.allocation == snapshot.tiles[0].allocation);
    full = (struct gameos_physical_alias){.address = (UINT_PTR)view, .size = 64};
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &full));
    batch.checks[0].cookie = lease.cookie;
    batch.checks[1].cookie = full.cookie;
    CHECK(call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch) - 1, NULL, 0) == STATUS_INVALID_PARAMETER);
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), proof, proof_size));
    CHECK(batch.mapping_generation && batch.flags == GAMEOS_PHYSICAL_ALIASES_TRACK_HOLES);
    CHECK(!indexed || index.generation == batch.mapping_generation);
    CHECK(!batch.checks[0].status && !batch.checks[1].status);
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), proof, proof_size));
    CHECK(batch.flags == (GAMEOS_PHYSICAL_ALIASES_TRACK_HOLES | GAMEOS_PHYSICAL_ALIASES_UNCHANGED));

    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));
    CHECK(VirtualAlloc(view + FRAME_BYTES, 4096, MEM_COMMIT, PAGE_READWRITE) == view + FRAME_BYTES);
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), proof, proof_size));
    CHECK(!(batch.flags & GAMEOS_PHYSICAL_ALIASES_UNCHANGED) && !batch.mapping_generation);
    CHECK(batch.checks[0].status == STATUS_NOT_MAPPED_VIEW && !batch.checks[1].status);
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease) == STATUS_NOT_MAPPED_VIEW);
    CHECK(VirtualFree(view + FRAME_BYTES, 4096, MEM_DECOMMIT));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), proof, proof_size));
    CHECK(batch.mapping_generation && !batch.checks[0].status && !batch.checks[1].status);
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));
    CHECK(MapUserPhysicalPages(view + FRAME_BYTES, 1, pfn + 1));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), proof, proof_size));
    CHECK(!(batch.flags & GAMEOS_PHYSICAL_ALIASES_UNCHANGED));
    CHECK(batch.checks[0].status == STATUS_NOT_MAPPED_VIEW && !batch.checks[1].status);
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease) == STATUS_NOT_MAPPED_VIEW);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &full));
    CHECK(VirtualFree(view + FRAME_BYTES - 4096, 4096, MEM_DECOMMIT));
    lease = (struct gameos_physical_alias){.address = (UINT_PTR)(view + FRAME_BYTES - 8192), .size = 8256};
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES, &lease, sizeof(lease), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.tiles[0].frame == allocation.frame && snapshot.tiles[0].pages == 0x7fff
            && snapshot.tiles[0].allocation == allocation.allocation);
    CHECK(snapshot.tiles[1].frame == pfn[1] / 16 && snapshot.tiles[1].pages == 0xffff);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    CHECK(MapUserPhysicalPages(view, 2, NULL) && VirtualFree(view, 0, MEM_RELEASE));
    return 0;
}

static int test_mapping_proof(graphics_call call)
{
    struct gameos_physical_mapping_index index = {0};
    struct { UINT64 generation; UINT32 frame_count, frame; } query = {0, 1, 0};
    struct
    {
        UINT64 generation;
        UINT32 mapping_count, page_size;
        struct gameos_physical_mapping maps[2];
    } snapshot;
    struct gameos_physical_alias lease;
    ULONG_PTR count = 3, frames[3];
    UINT64 generation;
    unsigned int i;
    BYTE *data, *other;

    CHECK((data = VirtualAlloc(NULL, 2 * FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((other = VirtualAlloc(NULL, FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE)));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 3);
    CHECK(MapUserPhysicalPages(data, 2, frames));
    /* Frame 1 is leased, but only frame 0 belongs to the validated set. */
    lease = (struct gameos_physical_alias){.address = (UINT_PTR)data, .size = 2 * FRAME_BYTES};
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease));
    query.frame = frames[0] / 16;
    index.frames[query.frame / 64] = 1ull << (query.frame % 64);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, sizeof(query), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.mapping_count == 1);
    index.generation = snapshot.generation;
    for (i = 0; i < 64; ++i)
    {
        CHECK(MapUserPhysicalPages(other, 1, &frames[1 + i % 2]));
        CHECK(!call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)));
        CHECK(generation > index.generation);
        index.generation = generation;
    }

    CHECK(MapUserPhysicalPages(other, 1, &frames[0]));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, sizeof(query), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.mapping_count == 2);
    index.generation = snapshot.generation;
    CHECK(VirtualFree(other + 4096, 4096, MEM_DECOMMIT));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, sizeof(query), &snapshot, sizeof(snapshot)));
    index.generation = snapshot.generation;
    CHECK(MapUserPhysicalPages(other, 1, &frames[1]));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, sizeof(query), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.mapping_count == 1);
    index.generation = snapshot.generation;

    for (i = 0; i < 8192; ++i)
        CHECK(MapUserPhysicalPages(other, 1, &frames[2 - i % 2]));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, sizeof(query), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.mapping_count == 1);
    index.generation = snapshot.generation;
    CHECK(!call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)));
    count = 1;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(VirtualFree(other, 0, MEM_RELEASE) && VirtualFree(data, 0, MEM_RELEASE));
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    count = 2;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames + 1));
    puts("Physical mapping proof preserved unrelated remaps and rejected tracked changes and history overflow");
    return 0;
}

static LONG mapping_generation(graphics_call call, UINT64 *generation)
{
    struct gameos_physical_mapping_query query = {0};
    struct gameos_physical_mappings result;
    LONG status;

    if (!(status = call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, offsetof(struct gameos_physical_mapping_query, frames),
            &result, sizeof(result))))
        *generation = result.generation;
    return status;
}

static int test_watch_layout(graphics_call call)
{
    struct gameos_physical_mapping_index index = {0};
    struct gameos_physical_alias lease;
    ULONG_PTR count = 3, frames[3];
    UINT64 generation;
    unsigned int i;
    BYTE *data, *alias;

    CHECK((data = VirtualAlloc(NULL, 3 * FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((alias = VirtualAlloc(NULL, FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE)));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 3);
    CHECK(MapUserPhysicalPages(data, 3, frames));
    CHECK(MapUserPhysicalPages(alias, 1, frames));
    lease = (struct gameos_physical_alias){.address = (UINT_PTR)data, .size = 3 * FRAME_BYTES};
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease));
    for (i = 0; i < 2; ++i)
    {
        UINT32 frame = frames[i] / 16;
        index.frames[frame / 64] |= 1ull << (frame % 64);
    }

    CHECK(!mapping_generation(call, &index.generation));
    CHECK(MapUserPhysicalPages(alias, 1, frames + 1));
    CHECK(!call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)));
    CHECK(generation > index.generation);
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);

    CHECK(!mapping_generation(call, &index.generation));
    CHECK(MapUserPhysicalPages(alias, 1, NULL));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!mapping_generation(call, &index.generation));
    CHECK(MapUserPhysicalPages(alias, 1, frames));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);

    CHECK(!mapping_generation(call, &index.generation));
    CHECK(MapUserPhysicalPages(alias, 1, frames + 2));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(MapUserPhysicalPages(alias, 1, frames));
    CHECK(!mapping_generation(call, &index.generation));
    CHECK(VirtualFree(alias + 4096, 4096, MEM_DECOMMIT));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!mapping_generation(call, &index.generation));
    CHECK(MapUserPhysicalPages(alias, 1, frames + 1));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);

    CHECK(!mapping_generation(call, &index.generation));
    for (i = 0; i < 4097; ++i)
        CHECK(MapUserPhysicalPages(alias, 1, frames + i % 2));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(!mapping_generation(call, &index.generation));
    count = 1;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &index, sizeof(index), &generation, sizeof(generation)) == STATUS_RETRY);
    CHECK(VirtualFree(alias, 0, MEM_RELEASE) && VirtualFree(data, 0, MEM_RELEASE));
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    count = 2;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames + 1));
    puts("Watch layout survived full covered replacements and rejected visibility changes and history overflow.");
    return 0;
}

static int test_alias_index(graphics_call call)
{
    const SIZE_T region = 2 * 1024 * 1024;
    struct gameos_physical_alias_index index = {0};
    struct
    {
        UINT64 mapping_generation, protection_generation;
        UINT32 count, flags;
        struct gameos_physical_alias_check check;
    } batch = {.count = 1};
    struct gameos_physical_alias lease;
    ULONG_PTR count = 3, frames[3];
    UINT64 generation;
    UINT_PTR boundary;
    BYTE *data, *other, *window, *unrelated;

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 3);
    CHECK(!test_mixed_tiles(call, frames, TRUE));
    CHECK((data = VirtualAlloc(NULL, 3 * region, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((other = VirtualAlloc(NULL, 4 * region, MEM_RESERVE, PAGE_READWRITE)));
    boundary = ((UINT_PTR)data + 2 * region - 1) & ~(region - 1);
    window = (BYTE *)boundary - FRAME_BYTES;
    unrelated = (BYTE *)(((UINT_PTR)other + 2 * region - 1) & ~(region - 1));
    CHECK(MapUserPhysicalPages(window, 2, frames));
    lease = (struct gameos_physical_alias){.address = boundary - 32, .size = 128};
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease));
    batch.check.cookie = lease.cookie;
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), &index, sizeof(index)));
    CHECK(index.generation && batch.mapping_generation == index.generation && !batch.check.status);

    generation = index.generation;
    CHECK(MapUserPhysicalPages(unrelated, 1, &frames[0]));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), &index, sizeof(index)));
    CHECK(index.generation > generation && index.generation == batch.mapping_generation);
    CHECK(batch.flags == GAMEOS_PHYSICAL_ALIASES_UNCHANGED);

    /* A different address in the lease's second region triggers exact
     * validation. Replacing the next frame changes the lease itself. */
    CHECK(MapUserPhysicalPages(window + 2 * FRAME_BYTES, 1, &frames[2]));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), &index, sizeof(index)));
    CHECK(!batch.flags && !batch.check.status && index.generation);
    CHECK(MapUserPhysicalPages(window + FRAME_BYTES, 1, &frames[2]));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), &index, sizeof(index)));
    CHECK(batch.check.status == STATUS_NOT_MAPPED_VIEW && !index.generation);
    CHECK(MapUserPhysicalPages(window + FRAME_BYTES, 1, &frames[1]));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), &index, sizeof(index)));
    CHECK(!batch.check.status && index.generation);
    count = 1;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, &frames[1]));
    CHECK(!call(GAMEOS_CHECK_PHYSICAL_ALIASES, &batch, sizeof(batch), &index, sizeof(index)));
    CHECK(batch.check.status == STATUS_NOT_MAPPED_VIEW && !index.generation);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    CHECK(VirtualFree(data, 0, MEM_RELEASE) && VirtualFree(other, 0, MEM_RELEASE));
    count = 2;
    frames[1] = frames[2];
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    puts("Indexed lease validation followed region boundaries, hole commitment and allocation free");
    return 0;
}

static int test_frame_view(graphics_call call)
{
    struct
    {
        UINT32 frame_size, frame_count, flags, reserved;
        struct gameos_physical_tile tiles[3];
    } snapshot = {0};
    struct gameos_physical_alias lease, second, legacy, released;
    ULONG_PTR pfns[3], order[3], count = 3, reused, *fill;
    UINT64 allocation;
    BYTE *mapping, *other;
    const BYTE *first, *last;

    CHECK((mapping = VirtualAlloc(NULL, 3 * FRAME_BYTES, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    CHECK((other = VirtualAlloc(NULL, FRAME_BYTES, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3);
    order[0] = pfns[1];
    order[1] = 0;
    order[2] = pfns[0];
    CHECK(MapUserPhysicalPages(mapping, 3, order) && MapUserPhysicalPages(other, 1, pfns));
    mapping[FRAME_BYTES - 1] = 0xa5;
    mapping[2 * FRAME_BYTES] = 0x5a;

    lease = (struct gameos_physical_alias){.address = (UINT_PTR)(mapping + FRAME_BYTES - 8), .size = FRAME_BYTES + 16};
    CHECK(call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &snapshot,
            offsetof(struct gameos_physical_tiles, tiles)) == STATUS_BUFFER_TOO_SMALL);
    CHECK(snapshot.frame_count == 3 && !lease.base && !lease.cookie);
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.frame_size == FRAME_BYTES && snapshot.frame_count == 3 && lease.offset == FRAME_BYTES - 8);
    CHECK(snapshot.flags == GAMEOS_PHYSICAL_TILES_RESERVED && lease.mapped_size == (UINT64)POOL_FRAMES * FRAME_BYTES);
    CHECK(snapshot.tiles[0].frame == pfns[1] / 16 && !snapshot.tiles[1].frame && snapshot.tiles[2].frame == pfns[0] / 16);
    first = (const BYTE *)(UINT_PTR)lease.base + (SIZE_T)snapshot.tiles[0].frame * FRAME_BYTES;
    last = (const BYTE *)(UINT_PTR)lease.base + (SIZE_T)snapshot.tiles[2].frame * FRAME_BYTES;
    CHECK(first[FRAME_BYTES - 1] == 0xa5 && last[0] == 0x5a);

    second = (struct gameos_physical_alias){.address = (UINT_PTR)other, .size = 1};
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &second, sizeof(second), &snapshot, sizeof(snapshot)));
    CHECK(second.base == lease.base && second.cookie != lease.cookie && snapshot.tiles[0].frame == pfns[0] / 16);
    allocation = snapshot.tiles[0].allocation;
    legacy = (struct gameos_physical_alias){.address = (UINT_PTR)other, .size = 1};
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &legacy));
    CHECK(*(const BYTE *)(UINT_PTR)legacy.base == last[0]);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &legacy));
    released = legacy;
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &legacy));
    CHECK(legacy.cookie != released.cookie);
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &released) == STATUS_INVALID_PARAMETER);
    CHECK(alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &released) == STATUS_INVALID_PARAMETER);
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &legacy));
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &legacy));
    CHECK(MapUserPhysicalPages(mapping + 2 * FRAME_BYTES, 1, pfns + 2));
    mapping[2 * FRAME_BYTES] = 0x24;
    other[0] = 0x42;
    CHECK(last[0] == 0x42 && alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease) == STATUS_NOT_MAPPED_VIEW);
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &second));
    CHECK(MapUserPhysicalPages(other, 1, NULL));

    count = POOL_FRAMES - 1 - 3;
    CHECK((fill = malloc(count * sizeof(*fill))));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, fill) && count == POOL_FRAMES - 1 - 3);
    count = 1;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 1 && last[0] == 0x42);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease) && last[0] == 0x42);
    count = 1;
    CHECK(!AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && !count);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &second));
    count = 1;
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && count == 1 && reused == pfns[0]);
    CHECK(MapUserPhysicalPages(other, 1, &reused) && !other[0] && mapping[2 * FRAME_BYTES] == 0x24);
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &second, sizeof(second), &snapshot, sizeof(snapshot)));
    CHECK(second.base == lease.base && !last[0] && snapshot.tiles[0].allocation != allocation);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &second));

    CHECK(VirtualFree(other, 0, MEM_RELEASE) && VirtualFree(mapping, 0, MEM_RELEASE));
    count = 3;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3);
    count = POOL_FRAMES - 1 - 3;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, fill) && count == POOL_FRAMES - 1 - 3);
    free(fill);
    puts("Frame-indexed leases shared one CPU mapping and preserved retired bytes through the last pin.");
    return 0;
}

static int test_refresh_frame_view(graphics_call call)
{
    enum { REGION = 2 * 1024 * 1024 };
    struct
    {
        UINT32 frame_size, frame_count, flags, reserved;
        struct gameos_physical_tile tiles[3];
    } snapshot = {0};
    struct
    {
        UINT64 retired_cookie;
        UINT32 count, reserved;
        struct gameos_physical_tile_change changes[3];
    } result = {0};
    const SIZE_T header = offsetof(struct gameos_physical_tile_changes, changes);
    BYTE *data, *view, *pool;
    struct gameos_physical_alias lease = {0}, retired = {0};
    ULONG_PTR count = 4, frames[4], permuted[2];
    UINT64 cookie;
    UINT32 i;

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 4);
    CHECK((data = VirtualAlloc(NULL, 3 * REGION, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    view = (BYTE *)(((UINT_PTR)data + 2 * REGION - 1) & ~(REGION - 1)) - FRAME_BYTES;
    CHECK(MapUserPhysicalPages(view, 2, frames));
    view[0] = 0x11;
    view[FRAME_BYTES] = 0x22;
    lease.address = (UINT_PTR)view;
    lease.size = 3 * FRAME_BYTES;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &snapshot, sizeof(snapshot)));
    CHECK(snapshot.tiles[0].frame == frames[0] / 16 && snapshot.tiles[1].frame == frames[1] / 16);
    CHECK(!snapshot.tiles[2].frame);
    cookie = lease.cookie;
    pool = (BYTE *)(UINT_PTR)lease.base;

    CHECK(VirtualAlloc(view + 2 * FRAME_BYTES, 4096, MEM_COMMIT, PAGE_READWRITE) == view + 2 * FRAME_BYTES);
    CHECK(call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result, sizeof(result))
            == STATUS_NOT_MAPPED_VIEW);
    CHECK(!result.count && !result.retired_cookie && lease.cookie == cookie);
    CHECK(VirtualFree(view + 2 * FRAME_BYTES, 4096, MEM_DECOMMIT));
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result, sizeof(result)));
    CHECK(!result.count && !result.retired_cookie);

    CHECK(MapUserPhysicalPages(view, 2, frames + 2));
    CHECK(call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result,
            header + sizeof(*result.changes)) == STATUS_BUFFER_TOO_SMALL);
    CHECK(!result.count && !result.retired_cookie && lease.cookie == cookie);
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease) == STATUS_NOT_MAPPED_VIEW);
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result, sizeof(result)));
    CHECK(result.count == 2 && result.retired_cookie && lease.cookie == cookie);
    for (i = 0; i < result.count; ++i)
        CHECK(result.changes[i].index == i && result.changes[i].tile.frame == frames[i + 2] / 16);
    retired.cookie = result.retired_cookie;
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));
    count = 2;
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 2);
    for (i = 0; i < count; ++i)
        CHECK(pool[frames[i] / 16 * FRAME_BYTES] == (i + 1) * 0x11);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &retired));
    for (i = 0; i < count; ++i)
        CHECK(!pool[frames[i] / 16 * FRAME_BYTES]);

    permuted[0] = frames[3];
    permuted[1] = frames[2];
    CHECK(MapUserPhysicalPages(view, 2, permuted));
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result, sizeof(result)));
    CHECK(result.count == 2 && result.retired_cookie && result.changes[0].tile.frame == frames[3] / 16);
    retired.cookie = result.retired_cookie;
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &retired));
    CHECK(VirtualFree(view + 4096, 4096, MEM_DECOMMIT));
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result, sizeof(result)));
    CHECK(result.count == 1 && !result.retired_cookie && result.changes[0].index == 0
            && result.changes[0].tile.frame == frames[3] / 16 && result.changes[0].tile.pages == 0xfffd);
    CHECK(MapUserPhysicalPages(view, 1, permuted));
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &result, sizeof(result)));
    CHECK(result.count == 1 && !result.retired_cookie && result.changes[0].tile.pages == 0xffff);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames + 2));
    puts("Verified sparse refresh across regions, transactional fallback, holes and retired pins");
    return 0;
}

static void mark_watch_frame(UINT64 *bits, ULONG_PTR pfn, BOOL present)
{
    UINT32 frame = pfn / 16;
    UINT64 bit = 1ull << (frame % 64);

    if (present) bits[frame / 64] |= bit;
    else bits[frame / 64] &= ~bit;
}

static int test_watch_coverage(graphics_call call)
{
    enum { REGION = 2 * 1024 * 1024 };
    struct
    {
        UINT64 frames[GAMEOS_PHYSICAL_MAX_FRAMES / 64];
        UINT32 recheck_count, reserved;
        UINT32 recheck_frames[GAMEOS_PHYSICAL_WATCH_RECHECK_MAX];
        struct gameos_watch_interval ranges[2];
    } coverage = {0};
    struct
    {
        UINT32 frame_size, frame_count, flags, reserved;
        struct gameos_physical_tile tiles[2];
    } tiles;
    struct
    {
        UINT64 retired_cookie;
        UINT32 count, reserved;
        struct gameos_physical_tile_change changes[2];
    } refresh;
    struct gameos_physical_mapping_index index = {0};
    const SIZE_T header = offsetof(struct gameos_physical_watch_coverage, ranges);
    struct gameos_physical_alias lease = {0}, retired = {0};
    struct gameos_physical_mapping_query query = {0};
    struct gameos_physical_mappings result;
    BYTE *data, *outside;
    ULONG_PTR count = 3, frames[3];
    UINT64 generation;
    UINT32 size = header + sizeof(*coverage.ranges);

    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 3);
    CHECK((data = VirtualAlloc(NULL, 4 * REGION, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    outside = data + 3 * REGION;
    CHECK(MapUserPhysicalPages(data, 2, frames));
    lease.address = (UINT_PTR)data;
    lease.size = 2 * FRAME_BYTES;
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &tiles, sizeof(tiles)));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, offsetof(struct gameos_physical_mapping_query, frames),
            &result, sizeof(result)));
    index.generation = result.generation;
    mark_watch_frame(coverage.frames, frames[0], TRUE);
    mark_watch_frame(coverage.frames, frames[1], TRUE);
    memcpy(index.frames, coverage.frames, sizeof(index.frames));
    coverage.ranges[0] = (struct gameos_watch_interval){(UINT_PTR)data, (UINT_PTR)data + 2 * FRAME_BYTES};

    CHECK(MapUserPhysicalPages(data, 1, frames + 2));
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &refresh, sizeof(refresh)));
    CHECK(refresh.count == 1 && refresh.retired_cookie);
    retired.cookie = refresh.retired_cookie;
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &retired));
    mark_watch_frame(index.frames, frames[0], FALSE);
    mark_watch_frame(index.frames, frames[2], TRUE);
    CHECK(!call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)));
    CHECK(index.generation > result.generation);
    memcpy(coverage.frames, index.frames, sizeof(index.frames));

    generation = index.generation;
    CHECK(MapUserPhysicalPages(outside, 1, frames + 1));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)) == STATUS_RETRY);
    CHECK(index.generation == generation);
    CHECK(MapUserPhysicalPages(outside, 1, NULL));
    CHECK(!call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)));

    mark_watch_frame(index.frames, frames[1], FALSE);
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)) == STATUS_RETRY);
    mark_watch_frame(index.frames, frames[1], TRUE);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    CHECK(MapUserPhysicalPages(outside, 1, frames + 1));
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &tiles, sizeof(tiles)));
    coverage.recheck_count = 1;
    coverage.recheck_frames[0] = frames[1] / 16;
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)) == STATUS_RETRY);
    CHECK(MapUserPhysicalPages(outside, 1, NULL));
    CHECK(!call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)));
    coverage.recheck_count = 0;

    CHECK(MapUserPhysicalPages(outside, 1, frames + 2));
    coverage.ranges[1] = (struct gameos_watch_interval){(UINT_PTR)outside, (UINT_PTR)outside + FRAME_BYTES};
    size += sizeof(*coverage.ranges);
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, offsetof(struct gameos_physical_mapping_query, frames),
            &result, sizeof(result)));
    index.generation = result.generation;
    CHECK(MapUserPhysicalPages(data, 1, frames));
    CHECK(!call(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &lease, sizeof(lease), &refresh, sizeof(refresh)));
    CHECK(refresh.count == 1 && refresh.retired_cookie);
    retired.cookie = refresh.retired_cookie;
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &retired));
    CHECK(MapUserPhysicalPages(outside, 1, NULL));
    mark_watch_frame(index.frames, frames[2], FALSE);
    mark_watch_frame(index.frames, frames[0], TRUE);
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)) == STATUS_RETRY);
    size -= sizeof(*coverage.ranges);
    memcpy(coverage.frames, index.frames, sizeof(index.frames));
    CHECK(!call(GAMEOS_QUERY_PHYSICAL_MAPPINGS, &query, offsetof(struct gameos_physical_mapping_query, frames),
            &result, sizeof(result)));
    index.generation = result.generation;
    CHECK(VirtualFree(data + 4096, 4096, MEM_DECOMMIT));
    CHECK(call(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, &coverage, size, &index, sizeof(index)) == STATUS_RETRY);

    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &lease));
    CHECK(VirtualFree(data, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    puts("Verified retained coverage and rejected added, dropped, reacquired and partially mapped aliases");
    return 0;
}

int main(int argc, char **argv)
{
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    ULONG_PTR pfns[3], *fill, count, reused;
    struct gameos_physical_alias lease, second, probe;
    UINT32 map_words[5] = {0, 0, 0, 0, 0x7e02c358};
    struct gameos_physical_frame_map *map = (void *)map_words;
    BYTE *mapping, *old, *other;

    CHECK(call);
    if (argc == 2 && !strcmp(argv[1], "--mapping-proof")) return test_mapping_proof(call);
    if (argc == 2 && !strcmp(argv[1], "--watch-layout")) return test_watch_layout(call);
    if (argc == 2 && !strcmp(argv[1], "--alias-index")) return test_alias_index(call);
    if (argc == 2 && !strcmp(argv[1], "--frame-view")) return test_frame_view(call);
    if (argc == 2 && !strcmp(argv[1], "--refresh-frame-view")) return test_refresh_frame_view(call);
    if (argc == 2 && !strcmp(argv[1], "--watch-coverage")) return test_watch_coverage(call);
    mapping = VirtualAlloc(NULL, 2 * FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE);
    other = VirtualAlloc(NULL, FRAME_BYTES, MEM_RESERVE, PAGE_READWRITE);
    CHECK(mapping && other);
    count = 3;
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3 && !(pfns[0] % 16));
    CHECK(!test_mixed_tiles(call, pfns, FALSE));
    CHECK(MapUserPhysicalPages(mapping, 2, pfns));
    CHECK(MapUserPhysicalPages(other, 1, pfns));
    other[FRAME_BYTES - 64] = 0xa5;
    mapping[FRAME_BYTES + 63] = 0x5a;

    lease = (struct gameos_physical_alias){.address = (UINT_PTR)(mapping + FRAME_BYTES - 64), .size = 128};
    second = lease;
    CHECK(call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), map, sizeof(*map)) == STATUS_BUFFER_TOO_SMALL);
    CHECK(map->frame_size == FRAME_BYTES && map->frame_count == 2 && !lease.base && !lease.cookie);
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &lease, sizeof(lease), map, sizeof(map_words) - sizeof(UINT32)));
    CHECK(map->frame_size == FRAME_BYTES && map->frame_count == 2);
    CHECK(map->frames[0] == pfns[0] / 16 && map->frames[1] == pfns[1] / 16 && map_words[4] == 0x7e02c358);
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &second));
    CHECK(lease.cookie && lease.cookie != second.cookie && lease.mapped_size == 2 * FRAME_BYTES);
    CHECK(lease.offset == FRAME_BYTES - 64 && second.offset == lease.offset);
    old = (BYTE *)(UINT_PTR)(lease.base + lease.offset);
    CHECK(old[0] == 0xa5 && old[127] == 0x5a);
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));
    CHECK(!test_writer_mappings(call, mapping, other, pfns));

    probe = (struct gameos_physical_alias){.address = (UINT_PTR)(other + FRAME_BYTES - 64), .size = 64};
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &probe, sizeof(probe), map, sizeof(*map) + sizeof(UINT32)));
    CHECK(map->frame_size == FRAME_BYTES && map->frame_count == 1 && map->frames[0] == pfns[0] / 16);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &probe));

    CHECK(MapUserPhysicalPages(mapping, 1, &pfns[2]));
    CHECK(MapUserPhysicalPages(other, 1, NULL));
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &lease));
    CHECK(old[0] == 0xa5 && old[127] == 0x5a);
    probe = (struct gameos_physical_alias){.address = lease.address, .size = lease.size};
    CHECK(!call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &probe, sizeof(probe), map, sizeof(map_words) - sizeof(UINT32)));
    CHECK(map->frame_size == FRAME_BYTES && map->frame_count == 2);
    CHECK(map->frames[0] == pfns[2] / 16 && map->frames[1] == pfns[1] / 16 && map_words[4] == 0x7e02c358);
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &probe));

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
    probe = (struct gameos_physical_alias){.address = (UINT_PTR)other, .size = 1};
    CHECK(!alias_call(call, GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &probe));
    CHECK(!alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &probe));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, &reused) && count == 1);
    CHECK(alias_call(call, GAMEOS_CHECK_PHYSICAL_ALIAS, &probe) == STATUS_NOT_MAPPED_VIEW);
    CHECK(MapUserPhysicalPages(other, 1, NULL));
    CHECK(!alias_call(call, GAMEOS_RELEASE_PHYSICAL_ALIAS, &probe));
    free(fill);
    puts("Pinned frame maps and writer aliases matched across remaps, decommit, free and PFN reuse");
    return 0;
}
