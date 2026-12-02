/* Private memory-query ABI shared by GameOS ntdll and d3d12_xs. */
#ifndef __WINE_GAMEOS_MEMORY_H
#define __WINE_GAMEOS_MEMORY_H

#include "windef.h"

#define GAMEOS_QUERY_WATCH_ALLOCATIONS 0x001500c8u
#define GAMEOS_NOTIFY_STORAGE_WRITE    0x001500ccu
#define GAMEOS_COLLECT_WRITE_WATCH     0x58530002u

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
