/*
 * Xbox GameOS Memory Manager (xmem.dll)
 *
 * Copyright 2026 Wine GameOS contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winnt.h"
#include "winternl.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(xmem);

#define XMEM_GRAPHICS_FLAG         0x02
#define XMEM_32BIT_ADDRESS_FLAG    0x04
#define XMEM_2MB_ALIGN             0x40

typedef void *(WINAPI *PFN_XMEM_ALLOC)( SIZE_T size, ULONGLONG attributes );
typedef void  (WINAPI *PFN_XMEM_FREE)( void *addr, ULONGLONG attributes );

typedef struct _XMEM_WORKING_SET_STATISTICS
{
    ULONGLONG GameLimit;
    ULONGLONG GameUsed;
    ULONGLONG ToolsLimit;
    ULONGLONG ToolsUsed;
    UINT32    StackUsed;
    UINT32    GameAllocatedPhysicalPageCount;
    ULONGLONG GpuOptimalBandwidthLimit;
    ULONGLONG GpuOptimalBandwidthUsed;
    ULONGLONG ToolsGpuOptimalBandwidthLimit;
    ULONGLONG ToolsGpuOptimalBandwidthUsed;
    UINT32    KernelPoolUsed;
    UINT32    KernelPoolLimit;
    UINT32    DirectStorageUsed;
    UINT32    FramePreserveBufferSize;
    ULONGLONG GameUsedPeak;
    UINT32    GpuPageTableSize;
    UINT32    CpuPageTableSize;
    ULONGLONG reserved1[2];
} XMEM_WORKING_SET_STATISTICS;

typedef struct _XMEM_FREE_PAGE_STATS
{
    ULONGLONG StandbyPages;
    ULONGLONG FreePagesStd4K;
    ULONGLONG FreePagesStd64K;
    ULONGLONG FreePagesStd2MB;
    ULONGLONG FreePagesGpuOpt4K;
    ULONGLONG FreePagesGpuOpt64K;
    ULONGLONG FreePagesGpuOpt2MB;
} XMEM_FREE_PAGE_STATS;

static CRITICAL_SECTION xmem_cs;
static CRITICAL_SECTION_DEBUG xmem_cs_debug =
{
    0, 0, &xmem_cs,
    { &xmem_cs_debug.ProcessLocksList, &xmem_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": xmem_cs") }
};
static CRITICAL_SECTION xmem_cs = { &xmem_cs_debug, -1, 0, 0, 0, 0 };

static HANDLE title_partition_handle;
static ULONG  title_partition_id = 1;
static HANDLE phys_section_handle;
static HANDLE title_heap_handle;
static PFN_XMEM_ALLOC custom_alloc_hook;
static PFN_XMEM_FREE  custom_free_hook;
static SIZE_T alloc_hysteresis = 0x100000;

static HANDLE get_title_partition( ULONG *out_id )
{
    EnterCriticalSection( &xmem_cs );
    if (!title_partition_handle)
    {
        static const WCHAR part_nameW[] = L"\\??\\MemoryPartitionXboxTitle";
        static const WCHAR fallbackW[]  = L"\\KernelObjects\\MemoryPartition0";
        UNICODE_STRING ustr;
        OBJECT_ATTRIBUTES attr;
        NTSTATUS st;

        RtlInitUnicodeString( &ustr, part_nameW );
        InitializeObjectAttributes( &attr, &ustr, OBJ_CASE_INSENSITIVE, 0, NULL );
        st = NtOpenPartition( &title_partition_handle, MAXIMUM_ALLOWED, &attr );
        if (st != STATUS_SUCCESS)
        {
            RtlInitUnicodeString( &ustr, fallbackW );
            InitializeObjectAttributes( &attr, &ustr, OBJ_CASE_INSENSITIVE, 0, NULL );
            st = NtOpenPartition( &title_partition_handle, MAXIMUM_ALLOWED, &attr );
            title_partition_id = 0;
        }
        else
        {
            title_partition_id = 1;
        }
    }
    if (out_id) *out_id = title_partition_id;
    LeaveCriticalSection( &xmem_cs );
    return title_partition_handle;
}

static HANDLE get_phys_section(void)
{
    EnterCriticalSection( &xmem_cs );
    if (!phys_section_handle)
    {
        LARGE_INTEGER max_size;
        MEM_EXTENDED_PARAMETER param;
        HANDLE part = get_title_partition( NULL );
        NTSTATUS st;

        max_size.QuadPart = 16ull << 30;
        memset( &param, 0, sizeof(param) );
        param.Type = MemExtendedParameterPartitionHandle;
        param.Handle = part;

        st = NtCreateSectionEx( &phys_section_handle, SECTION_ALL_ACCESS, NULL, &max_size,
                                PAGE_READWRITE, SEC_RESERVE | SEC_USER_PHYSICAL | SEC_64K_PAGES,
                                NULL, part ? &param : NULL, part ? 1 : 0 );
        if (st != STATUS_SUCCESS)
            WARN( "NtCreateSectionEx physical section failed: %#lx\n", st );
    }
    LeaveCriticalSection( &xmem_cs );
    return phys_section_handle;
}

static HANDLE get_title_heap(void)
{
    EnterCriticalSection( &xmem_cs );
    if (!title_heap_handle)
        title_heap_handle = HeapCreate( 0, 0x100000, 0 );
    LeaveCriticalSection( &xmem_cs );
    return title_heap_handle ? title_heap_handle : GetProcessHeap();
}

/* Strip Scarlett-only allocation/protection bits that standard Win32 VirtualAlloc2 rejects */
static DWORD sanitize_alloc_type( DWORD alloc_type )
{
    DWORD out = alloc_type & (MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN | MEM_WRITE_WATCH |
                              MEM_PHYSICAL | MEM_RESET | MEM_LARGE_PAGES | MEM_4MB_PAGES |
                              MEM_RESERVE_PLACEHOLDER | MEM_REPLACE_PLACEHOLDER |
                              MEM_64K_PAGES | MEM_GRAPHICS | MEM_TITLE);
    if (!(out & (MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_RESERVE_PLACEHOLDER)))
        out |= MEM_COMMIT | MEM_RESERVE;
    if ((out & MEM_PHYSICAL) && (out & MEM_COMMIT))
        out &= ~MEM_PHYSICAL;
    return out;
}

static DWORD sanitize_protect( DWORD prot )
{
    DWORD base = prot & 0xff;
    DWORD extra = prot & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE);
    if (!base) base = PAGE_READWRITE;
    return base | extra;
}

/***********************************************************************
 *           XMemVirtualAlloc   (xmem.@)
 */
void * WINAPI XMemVirtualAlloc( void *base, SIZE_T size, DWORD alloc_type,
                                ULONGLONG xmem_flags, DWORD protect )
{
    void *addr = base;
    SIZE_T region_size = size;
    DWORD clean_type = sanitize_alloc_type( alloc_type );
    DWORD clean_prot = sanitize_protect( protect );
    MEM_ADDRESS_REQUIREMENTS requirements = {0};
    MEM_EXTENDED_PARAMETER params[2] = {0};
    ULONG param_count = 0;
    NTSTATUS status;

    TRACE( "(%p, %#Ix, %#lx, %#I64x, %#lx)\n", base, size, alloc_type, xmem_flags, protect );

    if (!base)
    {
        if (sizeof(void *) == 8)
        {
            unsigned int width_code = (xmem_flags >> 12) & 7;

            if ((xmem_flags & XMEM_GRAPHICS_FLAG) && (xmem_flags & XMEM_32BIT_ADDRESS_FLAG))
            {
                requirements.LowestStartingAddress = (void *)(ULONG_PTR)(1ull << 31);
                requirements.HighestEndingAddress = (void *)(ULONG_PTR)((1ull << 32) - 1);
            }
            else if (xmem_flags & XMEM_GRAPHICS_FLAG)
            {
                requirements.LowestStartingAddress = (void *)(ULONG_PTR)(1ull << 32);
                requirements.HighestEndingAddress = (void *)(ULONG_PTR)((1ull << 40) - 1);
            }
            else if (width_code)
            {
                unsigned int width = 47 - width_code;

                requirements.LowestStartingAddress = (void *)(ULONG_PTR)(1ull << (width == 40 ? 32 : 40));
                requirements.HighestEndingAddress = (void *)(ULONG_PTR)((1ull << width) - 1);
            }
        }
        /* On Scarlett the shared large-page bit requests 64 KiB with MEM_PHYSICAL,
         * and 2 MiB otherwise. */
        if ((xmem_flags & XMEM_2MB_ALIGN) || (clean_type & MEM_RESERVE_PLACEHOLDER)
                || (alloc_type & (MEM_LARGE_PAGES | MEM_PHYSICAL)) == MEM_LARGE_PAGES)
            requirements.Alignment = 1u << 21;

        if (requirements.HighestEndingAddress || requirements.Alignment)
        {
            params[param_count].Type = MemExtendedParameterAddressRequirements;
            params[param_count++].Pointer = &requirements;
        }
    }

    if (clean_type & MEM_PHYSICAL)
    {
        HANDLE sec = get_phys_section();
        if (sec)
        {
            params[param_count].Type = MemExtendedParameterUserPhysicalHandle;
            params[param_count++].Handle = sec;
        }
    }

    status = NtAllocateVirtualMemoryEx( GetCurrentProcess(), &addr, &region_size,
                                        clean_type, clean_prot,
                                        param_count ? params : NULL, param_count );
    if (status != STATUS_SUCCESS)
    {
        /* Fallback without MEM_LARGE_PAGES / MEM_4MB_PAGES if alignment didn't match */
        DWORD fallback_type = clean_type & ~(MEM_LARGE_PAGES | MEM_4MB_PAGES);
        addr = base;
        region_size = size;
        status = NtAllocateVirtualMemoryEx( GetCurrentProcess(), &addr, &region_size,
                                            fallback_type, clean_prot,
                                            param_count ? params : NULL, param_count );
    }
    if (status != STATUS_SUCCESS)
    {
        SetLastError( RtlNtStatusToDosError( status ) );
        return NULL;
    }
    TRACE( "allocated %p, size %#Ix, flags %#I64x\n", addr, region_size, xmem_flags );
    return addr;
}

/***********************************************************************
 *           XMemVirtualQuery   (xmem.@)
 */
SIZE_T WINAPI XMemVirtualQuery( HANDLE process, const void *addr, void *buf )
{
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T ret = VirtualQueryEx( process ? process : GetCurrentProcess(), addr, &mbi, sizeof(mbi) );
    if (ret && buf)
        memcpy( buf, &mbi, sizeof(mbi) );
    return ret;
}

/***********************************************************************
 *           XMemAllocDefault   (xmem.@)
 */
void * WINAPI XMemAllocDefault( SIZE_T size, ULONGLONG attributes )
{
    HANDLE heap = get_title_heap();
    ULONG align_code = (ULONG)((attributes >> 24) & 0x1f);
    SIZE_T align = 16;
    void *raw, *aligned;

    TRACE( "(%#Ix, %#I64x)\n", size, attributes );

    if (!size) size = 1;
    if (align_code >= 4 && align_code <= 16)
        align = (SIZE_T)1 << align_code;
    if (align < 16) align = 16;

    if (align <= 16)
    {
        void *p = HeapAlloc( heap, 0, size );
        return p;
    }

    /* Aligned heap allocation storing original pointer right before returned address */
    raw = HeapAlloc( heap, 0, size + align + sizeof(void *) );
    if (!raw) return NULL;
    aligned = (void *)(((ULONG_PTR)raw + sizeof(void *) + align - 1) & ~(align - 1));
    ((void **)aligned)[-1] = raw;
    return aligned;
}

/***********************************************************************
 *           XMemFreeDefault   (xmem.@)
 */
void WINAPI XMemFreeDefault( void *addr, ULONGLONG attributes )
{
    HANDLE heap = get_title_heap();
    ULONG align_code = (ULONG)((attributes >> 24) & 0x1f);
    SIZE_T align = (align_code >= 4 && align_code <= 16) ? ((SIZE_T)1 << align_code) : 16;

    TRACE( "(%p, %#I64x)\n", addr, attributes );
    if (!addr) return;
    if (align > 16)
        addr = ((void **)addr)[-1];
    HeapFree( heap, 0, addr );
}

/***********************************************************************
 *           XMemAlloc   (xmem.@)
 */
void * WINAPI XMemAlloc( SIZE_T size, ULONGLONG attributes )
{
    PFN_XMEM_ALLOC hook = custom_alloc_hook;
    if (hook) return hook( size, attributes );
    return XMemAllocDefault( size, attributes );
}

/***********************************************************************
 *           XMemFree   (xmem.@)
 */
void WINAPI XMemFree( void *addr, ULONGLONG attributes )
{
    PFN_XMEM_FREE hook = custom_free_hook;
    if (!addr) return;
    if (hook) { hook( addr, attributes ); return; }
    XMemFreeDefault( addr, attributes );
}

/***********************************************************************
 *           XMemSetAllocationHooks   (xmem.@)
 */
void WINAPI XMemSetAllocationHooks( PFN_XMEM_ALLOC alloc_fn, PFN_XMEM_FREE free_fn )
{
    TRACE( "(%p, %p)\n", alloc_fn, free_fn );
    custom_alloc_hook = alloc_fn;
    custom_free_hook = free_fn;
}

/***********************************************************************
 *           XMemAllocatePhysicalPages   (xmem.@)
 */
BOOL WINAPI XMemAllocatePhysicalPages( ULONGLONG xmem_flags, ULONG_PTR *num_pages, ULONG_PTR *page_array )
{
    HANDLE sec;
    UINT64 args[4];
    NTSTATUS status;

    TRACE( "(%#I64x, %p [%Iu], %p)\n", xmem_flags, num_pages, num_pages ? *num_pages : 0, page_array );
    if (!num_pages || !page_array)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    if (*num_pages == 0) return TRUE;

    sec = get_phys_section();
    if (!sec)
    {
        SetLastError( ERROR_NOT_ENOUGH_MEMORY );
        return FALSE;
    }

    args[0] = (UINT64)(ULONG_PTR)sec;
    args[1] = (UINT64)(ULONG_PTR)num_pages;
    args[2] = (UINT64)(ULONG_PTR)page_array;
    args[3] = xmem_flags;

    status = NtDirectGraphicsCall( 0x001500B8, args, sizeof(args), NULL, 0 );
    if (status != STATUS_SUCCESS)
    {
        SetLastError( RtlNtStatusToDosError( status ) );
        return FALSE;
    }
    return TRUE;
}

/***********************************************************************
 *           XMemFreePhysicalPages   (xmem.@)
 */
BOOL WINAPI XMemFreePhysicalPages( ULONG_PTR num_pages, ULONG_PTR *page_array )
{
    HANDLE sec;
    ULONG_PTR count = num_pages;
    UINT64 args[3];
    NTSTATUS status;

    TRACE( "(%Iu, %p)\n", num_pages, page_array );
    if (!num_pages) return TRUE;
    if (!page_array)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }

    sec = get_phys_section();
    if (!sec) return FALSE;

    args[0] = (UINT64)(ULONG_PTR)sec;
    args[1] = (UINT64)(ULONG_PTR)&count;
    args[2] = (UINT64)(ULONG_PTR)page_array;

    status = NtDirectGraphicsCall( 0x001500BC, args, sizeof(args), NULL, 0 );
    if (status != STATUS_SUCCESS)
    {
        SetLastError( RtlNtStatusToDosError( status ) );
        return FALSE;
    }
    return TRUE;
}

/***********************************************************************
 *           XMemMapPhysicalPages   (xmem.@)
 */
void * WINAPI XMemMapPhysicalPages( void *addr, ULONG_PTR num_pages, ULONG_PTR *page_array )
{
    NTSTATUS status;

    TRACE( "(%p, %Iu, %p)\n", addr, num_pages, page_array );
    if (!addr)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return NULL;
    }
    if (!num_pages) return addr;

    status = NtMapUserPhysicalPages( addr, num_pages, page_array );
    if (status != STATUS_SUCCESS)
    {
        SetLastError( RtlNtStatusToDosError( status ) );
        return NULL;
    }
    return addr;
}

/***********************************************************************
 *           XMemMapPhysicalPagesScatter   (xmem.@)
 */
BOOL WINAPI XMemMapPhysicalPagesScatter( void **addrs, ULONG_PTR num_pages, ULONG_PTR *page_array )
{
    NTSTATUS status;

    TRACE( "(%p, %Iu, %p)\n", addrs, num_pages, page_array );
    if (!addrs)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    if (!num_pages) return TRUE;

    status = NtMapUserPhysicalPagesScatter( addrs, num_pages, page_array );
    if (status != STATUS_SUCCESS)
    {
        SetLastError( RtlNtStatusToDosError( status ) );
        return FALSE;
    }
    return TRUE;
}

/***********************************************************************
 *           XMemGetWorkingSetStatistics   (xmem.@)
 */
BOOL WINAPI XMemGetWorkingSetStatistics( DWORD flags, XMEM_WORKING_SET_STATISTICS *stats )
{
    MEMORY_PARTITION_CONFIGURATION_INFORMATION cfg;
    HANDLE part, sec;
    UINT64 query_buf[2];
    ULONGLONG total_bytes = 13500ull * 1024 * 1024;
    ULONGLONG used_bytes = 256ull * 1024 * 1024;

    TRACE( "(%#lx, %p)\n", flags, stats );
    if (!stats)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    memset( stats, 0, sizeof(*stats) );

    part = get_title_partition( NULL );
    if (part)
    {
        memset( &cfg, 0, sizeof(cfg) );
        if (NtManagePartition( part, NULL, SystemMemoryPartitionInformation, &cfg, sizeof(cfg) ) == STATUS_SUCCESS)
        {
            total_bytes = (ULONGLONG)cfg.TotalNumberOfPages * 4096;
            used_bytes = (ULONGLONG)cfg.CommittedPages * 4096;
        }
    }

    stats->GameLimit = total_bytes;
    stats->GameUsed = used_bytes;
    stats->GameUsedPeak = used_bytes;
    stats->GpuOptimalBandwidthLimit = (total_bytes * 10) / 16;
    stats->GpuOptimalBandwidthUsed = used_bytes / 2;
    stats->KernelPoolLimit = 256 * 1024 * 1024;
    stats->KernelPoolUsed = 16 * 1024 * 1024;

    sec = get_phys_section();
    if (sec)
    {
        query_buf[0] = (UINT64)(ULONG_PTR)sec;
        query_buf[1] = 0;
        if (NtDirectGraphicsCall( 0x001500F0, query_buf, sizeof(query_buf), NULL, 0 ) == STATUS_SUCCESS)
            stats->GameAllocatedPhysicalPageCount = (UINT32)query_buf[1];
    }
    return TRUE;
}

/***********************************************************************
 *           XMemGetFreePageStatistics   (xmem.@)
 */
BOOL WINAPI XMemGetFreePageStatistics( XMEM_FREE_PAGE_STATS *stats )
{
    MEMORY_PARTITION_NODE_INFORMATION ni;
    MEMORY_PARTITION_NODE_PAGE_INFORMATION page_info[2];
    HANDLE part;

    TRACE( "(%p)\n", stats );
    if (!stats)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    memset( stats, 0, sizeof(*stats) );

    part = get_title_partition( NULL );
    if (part)
    {
        memset( &ni, 0, sizeof(ni) );
        memset( page_info, 0, sizeof(page_info) );
        ni.NumberOfNodes = 1;
        ni.NodePageInformation = page_info;
        if (NtManagePartition( part, NULL, SystemMemoryPartitionNodeInformation, &ni, sizeof(ni) ) == STATUS_SUCCESS)
        {
            stats->FreePagesStd4K = page_info[0].SmallFreePageCount;
            stats->FreePagesStd64K = page_info[0].MediumFreePageCount;
            stats->FreePagesStd2MB = page_info[0].LargeFreePageCount;
            stats->FreePagesGpuOpt4K = page_info[0].SmallFreePageCount / 2;
            stats->FreePagesGpuOpt64K = page_info[0].MediumFreePageCount / 2;
            stats->FreePagesGpuOpt2MB = page_info[0].LargeFreePageCount / 2;
            return TRUE;
        }
    }

    stats->FreePagesStd4K = 262144;
    stats->FreePagesStd64K = 16384;
    stats->FreePagesStd2MB = 512;
    return TRUE;
}

BOOL WINAPI XMemGetPartitionHandleAndId( ULONG type, HANDLE *handle, ULONG *id )
{
    ULONG pid = 0;
    HANDLE h = get_title_partition( &pid );
    TRACE( "(%lu, %p, %p)\n", type, handle, id );
    if (handle) *handle = h;
    if (id) *id = pid;
    return h != NULL;
}

BOOL WINAPI XMemIsToolsMemAvailable(void)
{
    return FALSE;
}

BOOL WINAPI XMemTransferMemory( DWORD transfer_type, ULONGLONG transfer_size )
{
    TRACE( "(%#lx, %#I64x)\n", transfer_type, transfer_size );
    return TRUE;
}

HANDLE WINAPI XMemCreateWin32Heap( ULONGLONG flags, void *base_addr )
{
    TRACE( "(%#I64x, %p)\n", flags, base_addr );
    return HeapCreate( 0, 0, 0 );
}

HANDLE WINAPI XMemGetTitleHeap(void)
{
    return get_title_heap();
}

BOOL WINAPI XMemGetWin32HeapName( HANDLE heap, char *buf, SIZE_T *size )
{
    static const char name[] = "TitleHeap";
    if (buf && size && *size >= sizeof(name)) { memcpy( buf, name, sizeof(name) ); *size = sizeof(name); return TRUE; }
    return FALSE;
}

BOOL WINAPI XMemSetWin32HeapName( HANDLE heap, const char *buf, SIZE_T size )
{
    return TRUE;
}

BOOL WINAPI XMemGetWin32HeapStatistics( HANDLE heap, void *stats )
{
    if (stats) memset( stats, 0, 64 );
    return TRUE;
}

BOOL WINAPI XMemGetAllocationStatistics( DWORD mem_type, BOOL large_heap, void *stats )
{
    if (stats) memset( stats, 0, 64 );
    return TRUE;
}

SIZE_T WINAPI XMemGetAllocationHysteresis( DWORD mem_type, BOOL large_heap )
{
    return alloc_hysteresis;
}

BOOL WINAPI XMemSetAllocationHysteresis( DWORD mem_type, BOOL large_heap, SIZE_T new_size )
{
    alloc_hysteresis = new_size;
    return TRUE;
}

BOOL WINAPI XMemPreallocateFreeSpace( DWORD mem_type, BOOL large_heap )
{
    return TRUE;
}

BOOL WINAPI XMemGetPhysicalMemoryLayout( void *layout )
{
    if (layout) memset( layout, 0, 64 );
    return TRUE;
}

void WINAPI XMemDumpMemoryStats( char *buf, SIZE_T size )
{
    if (buf && size) buf[0] = 0;
}

UINT WINAPI XMemGetWriteWatch( DWORD flags, void *base, SIZE_T size, void **addrs, ULONG_PTR *count, DWORD *granularity )
{
    return GetWriteWatch( flags, base, size, addrs, count, granularity );
}

UINT WINAPI XMemResetWriteWatch( void *base, SIZE_T size )
{
    return ResetWriteWatch( base, size );
}

BOOL WINAPI XMemResumeWriteWatch(void)
{
    return TRUE;
}

BOOL WINAPI XMemHistoryData( void *buf, SIZE_T size )
{
    if (buf && size) memset( buf, 0, size );
    return TRUE;
}

ULONGLONG WINAPI XMemMakeTag( DWORD tag )
{
    return (ULONGLONG)tag;
}

void WINAPI XMemRegisterGraphicsMemoryConfiguration( void *config )
{
    TRACE( "(%p)\n", config );
}

void WINAPI XMemSetOption( void *option )
{
    TRACE( "(%p)\n", option );
}

void WINAPI XMemSetWin32HeapTrackingHooks( void *hook1, void *hook2 )
{
    TRACE( "(%p, %p)\n", hook1, hook2 );
}

void WINAPI XMemSetWinHttpHooks( void *hooks )
{
    TRACE( "(%p)\n", hooks );
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        HMODULE exe;
        DisableThreadLibraryCalls( inst );
        /* Honor optional __XMemAllocationHooks__ exported by title executable */
        exe = GetModuleHandleW( NULL );
        if (exe)
        {
            struct { PFN_XMEM_ALLOC alloc_fn; PFN_XMEM_FREE free_fn; } *hooks =
                (void *)GetProcAddress( exe, "__XMemAllocationHooks__" );
            if (hooks && hooks->alloc_fn && hooks->free_fn)
            {
                custom_alloc_hook = hooks->alloc_fn;
                custom_free_hook = hooks->free_fn;
                TRACE( "Installed title __XMemAllocationHooks__ (%p, %p)\n",
                       custom_alloc_hook, custom_free_hook );
            }
        }
    }
    return TRUE;
}
