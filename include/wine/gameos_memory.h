/* Private memory-query ABI shared by GameOS ntdll and d3d12_xs. */
#ifndef __WINE_GAMEOS_MEMORY_H
#define __WINE_GAMEOS_MEMORY_H

#include "windef.h"

#define GAMEOS_QUERY_WATCH_ALLOCATIONS 0x001500c8u
#define GAMEOS_NOTIFY_STORAGE_WRITE    0x001500ccu
#define GAMEOS_COLLECT_WRITE_WATCH     0x58530002u
#define GAMEOS_ACQUIRE_PHYSICAL_ALIAS  0x58530003u
#define GAMEOS_RELEASE_PHYSICAL_ALIAS  0x58530004u
#define GAMEOS_CHECK_PHYSICAL_ALIAS    0x58530005u
#define GAMEOS_QUERY_READABLE_RANGES   0x58530006u
#define GAMEOS_QUERY_WATCH_EXTENTS     0x58530007u
#define GAMEOS_ENABLE_PRIVATE_WATCH    0x58530008u
#define GAMEOS_QUERY_PRIVATE_WATCH     0x58530009u
/* Distinct from an aligned allocation base or zero (mixed/unknown). */
#define GAMEOS_WATCH_INACCESSIBLE      1u

struct gameos_read_range
{
    UINT64 address;
    UINT64 size;
    UINT64 readable; /* ~0 when regular VirtualQuery is required */
};

/* The alias retains the original physical frames through VA changes and guest
 * free. The host buffer must be destroyed before its owner releases the cookie. */
struct gameos_physical_alias
{
    UINT64 address;
    UINT64 size;
    UINT64 base;
    UINT64 mapped_size;
    UINT64 offset;
    UINT64 cookie;
};

/* Optional ACQUIRE_PHYSICAL_ALIAS output. Each entry identifies one backing
 * frame in virtual window order. The physical ID stays reserved for the
 * lease, and its byte offset in the physical pool is ID * frame_size.
 * A header-only output reports the required frame count without a lease. */
struct gameos_physical_frame_map
{
    UINT32 frame_size;
    UINT32 frame_count;
    UINT32 frames[];
};

struct gameos_watch_interval
{
    UINT64 start;
    UINT64 end;
    UINT32 first;
    UINT32 count;
};

struct gameos_watch_batch
{
    UINT32 requested;
    UINT32 completed;
    struct gameos_watch_interval intervals[64];
    UINT64 pages[2048];
};

struct gameos_watch_range
{
    UINT64 address;
    UINT64 size;
    UINT64 allocation_base;
};

#endif
