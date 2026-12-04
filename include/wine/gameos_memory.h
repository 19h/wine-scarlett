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

/* The alias maps the original physical frames independently of subsequent VA changes.
 * The host buffer must be destroyed before its owner releases the cookie. */
struct gameos_physical_alias
{
    UINT64 address;
    UINT64 size;
    UINT64 base;
    UINT64 mapped_size;
    UINT64 offset;
    UINT64 cookie;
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
