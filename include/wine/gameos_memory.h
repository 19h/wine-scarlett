/* Private memory-query ABI shared by GameOS ntdll and d3d12_xs. */
#ifndef __WINE_GAMEOS_MEMORY_H
#define __WINE_GAMEOS_MEMORY_H

#include "windef.h"

#define GAMEOS_QUERY_WATCH_ALLOCATIONS 0x001500c8u
#define GAMEOS_NOTIFY_STORAGE_WRITE    0x001500ccu

struct gameos_watch_range
{
    UINT64 address;
    UINT64 size;
    UINT64 allocation_base;
};

#endif
