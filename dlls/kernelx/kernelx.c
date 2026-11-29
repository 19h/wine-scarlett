/*
 * Xbox One ERA kernel compatibility library (kernelx.dll)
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
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winnt.h"
#include "winreg.h"
#include "winerror.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(kernelx);

#define PAGE_SIZE_4KB (1ull << 12)
#define PAGE_SIZE_64K (1ull << 16)
#define PAGE_SIZE_2MB (1ull << 21)
#define PAGE_SIZE_4MB (1ull << 22)

#define ERA_MEM_MASK  (MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN | MEM_WRITE_WATCH | MEM_RESET_UNDO)
#define ERA_PAGE_MASK (PAGE_NOACCESS | PAGE_READONLY | PAGE_READWRITE | PAGE_GUARD)

#define ERA_PHYS_SIZE  0x400000000ull /* 16 GiB */
#define ERA_PHYS_PAGES (ERA_PHYS_SIZE >> 16)
#define ERA_ESRAM_SIZE 0x2000000ull   /* 32 MiB */

typedef enum _CONSOLE_TYPE
{
    CONSOLE_TYPE_UNKNOWN = 0,
    CONSOLE_TYPE_XBOX_ONE = 1,
    CONSOLE_TYPE_XBOX_ONE_S = 2,
    CONSOLE_TYPE_XBOX_ONE_X = 3,
    CONSOLE_TYPE_XBOX_ONE_X_DEVKIT = 4,
} CONSOLE_TYPE;

typedef struct _SYSTEMOSVERSIONINFO
{
    BYTE MajorVersion;
    BYTE MinorVersion;
    WORD BuildNumber;
    WORD Revision;
} SYSTEMOSVERSIONINFO;

typedef struct _PROCESSOR_SCHEDULING_STATISTICS
{
    ULONGLONG RunningTime;
    ULONGLONG IdleTime;
    ULONGLONG GlobalTime;
} PROCESSOR_SCHEDULING_STATISTICS;

typedef struct _TITLEMEMORYSTATUS
{
    DWORD     dwLength;
    DWORD     dwReserved;
    ULONGLONG ullTotalMem;
    ULONGLONG ullAvailMem;
    ULONGLONG ullLegacyUsed;
    ULONGLONG ullLegacyPeak;
    ULONGLONG ullLegacyAvail;
    ULONGLONG ullTitleUsed;
    ULONGLONG ullTitleAvail;
    ULONGLONG ullLegacyPageTableUsed;
    ULONGLONG ullTitlePageTableUsed;
} TITLEMEMORYSTATUS;

typedef struct _TOOLINGMEMORYSTATUS
{
    DWORD     dwLength;
    DWORD     dwReserved;
    ULONGLONG ullTotalMem;
    ULONGLONG ullAvailMem;
    ULONGLONG ulPeakUsage;
    ULONGLONG ullPageTableUsage;
} TOOLINGMEMORYSTATUS;

typedef void *(WINAPI *XMEMALLOC_ROUTINE)( SIZE_T size, ULONGLONG attr );
typedef void  (WINAPI *XMEMFREE_ROUTINE)( void *addr, ULONGLONG attr );

/* ------------------------------------------------------------------
 * General ERA APIs
 * ------------------------------------------------------------------ */

static DWORD win32_from_hr( HRESULT hr )
{
    if (SUCCEEDED( hr )) return ERROR_SUCCESS;
    return (HRESULT_FACILITY( hr ) == FACILITY_WIN32) ? (DWORD)HRESULT_CODE( hr ) : (DWORD)hr;
}

CONSOLE_TYPE WINAPI GetConsoleType(void)
{
    return CONSOLE_TYPE_XBOX_ONE_X;
}

void WINAPI GetSystemOSVersion( SYSTEMOSVERSIONINFO *info )
{
    OSVERSIONINFOW vi;
    DWORD ubr = 0, sz = sizeof(ubr);

    if (!info) return;
    memset( &vi, 0, sizeof(vi) );
    vi.dwOSVersionInfoSize = sizeof(vi);
    GetVersionExW( &vi );
    info->MajorVersion = (BYTE)vi.dwMajorVersion;
    info->MinorVersion = (BYTE)vi.dwMinorVersion;
    info->BuildNumber = (WORD)vi.dwBuildNumber;
    if (RegGetValueW( HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                      L"UBR", RRF_RT_REG_DWORD, NULL, &ubr, &sz ) != ERROR_SUCCESS)
        ubr = 0;
    info->Revision = (WORD)ubr;
}

void WINAPI QueryProcessorSchedulingStatistics( PROCESSOR_SCHEDULING_STATISTICS *stats )
{
    LARGE_INTEGER freq, cnt;
    FILETIME idle, kern, user;

    if (!stats) return;
    QueryPerformanceFrequency( &freq );
    QueryPerformanceCounter( &cnt );
    stats->GlobalTime = (ULONGLONG)(cnt.QuadPart * 10000000ull / (freq.QuadPart ? freq.QuadPart : 1));
    if (GetSystemTimes( &idle, &kern, &user ))
    {
        ULARGE_INTEGER i64 = { { idle.dwLowDateTime, idle.dwHighDateTime } };
        ULARGE_INTEGER k64 = { { kern.dwLowDateTime, kern.dwHighDateTime } };
        ULARGE_INTEGER u64 = { { user.dwLowDateTime, user.dwHighDateTime } };
        stats->RunningTime = (k64.QuadPart - i64.QuadPart) + u64.QuadPart;
        stats->IdleTime = i64.QuadPart;
    }
    else
    {
        stats->RunningTime = 0;
        stats->IdleTime = 0;
    }
}

BOOL WINAPI SetThreadpoolAffinityMask( PTP_POOL pool, DWORD_PTR mask )
{
    return TRUE;
}

BOOL WINAPI SetThreadName( HANDLE thread, const WCHAR *name )
{
    HRESULT hr = SetThreadDescription( thread, name );
    SetLastError( win32_from_hr( hr ) );
    return SUCCEEDED( hr );
}

BOOL WINAPI GetThreadName( HANDLE thread, WCHAR *buf, SIZE_T buf_len, SIZE_T *ret_len )
{
    WCHAR *desc = NULL;
    HRESULT hr;
    SIZE_T len;

    if (!ret_len) { SetLastError( ERROR_INVALID_PARAMETER ); return FALSE; }
    hr = GetThreadDescription( thread, &desc );
    if (FAILED( hr )) { *ret_len = 0; SetLastError( win32_from_hr( hr ) ); return FALSE; }
    len = desc ? lstrlenW( desc ) : 0;
    *ret_len = len;
    if (!buf || len >= buf_len)
    {
        LocalFree( desc );
        SetLastError( ERROR_INSUFFICIENT_BUFFER );
        return FALSE;
    }
    if (len) memcpy( buf, desc, len * sizeof(WCHAR) );
    buf[len] = 0;
    LocalFree( desc );
    SetLastError( ERROR_SUCCESS );
    return TRUE;
}

BOOL WINAPI TitleMemoryStatus( TITLEMEMORYSTATUS *buf )
{
    MEMORYSTATUSEX ms;
    if (!buf || buf->dwLength < sizeof(*buf))
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx( &ms );
    buf->ullTotalMem = min( ms.ullTotalPhys, (ULONGLONG)(8ull << 30) );
    buf->ullAvailMem = min( ms.ullAvailPhys, buf->ullTotalMem );
    buf->ullTitleUsed = buf->ullTotalMem - buf->ullAvailMem;
    buf->ullTitleAvail = buf->ullAvailMem;
    buf->ullLegacyUsed = 0;
    buf->ullLegacyPeak = 0;
    buf->ullLegacyAvail = buf->ullAvailMem;
    buf->ullLegacyPageTableUsed = 0;
    buf->ullTitlePageTableUsed = 0;
    return TRUE;
}

BOOL WINAPI JobTitleMemoryStatus( TITLEMEMORYSTATUS *buf )
{
    return TitleMemoryStatus( buf );
}

BOOL WINAPI ToolingMemoryStatus( TOOLINGMEMORYSTATUS *buf )
{
    if (!buf || buf->dwLength < sizeof(*buf))
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    buf->ullTotalMem = 0;
    buf->ullAvailMem = 0;
    buf->ulPeakUsage = 0;
    buf->ullPageTableUsage = 0;
    return TRUE;
}

/* ------------------------------------------------------------------
 * ERA Mappable Virtual Memory + 16 GiB Physical Pool + 32 MiB ESRAM
 * ------------------------------------------------------------------ */

struct mappable_entry
{
    ULONG_PTR base;
    SIZE_T    size;
    BOOL      is_4mb;
};

#define MAX_MAPPABLES 4096

static SRWLOCK mappable_lock = SRWLOCK_INIT;
static struct mappable_entry mappables[MAX_MAPPABLES];
static ULONG mappable_count;

static SRWLOCK phys_lock = SRWLOCK_INIT;
static BYTE phys_bitmap[ERA_PHYS_PAGES / 8];
static HANDLE phys_section;
static HANDLE esram_section;

static HANDLE get_phys_section(void)
{
    HANDLE s = InterlockedCompareExchangePointer( &phys_section, NULL, NULL );
    if (!s)
    {
        HANDLE created = CreateFileMapping2( INVALID_HANDLE_VALUE, NULL, FILE_MAP_READ | FILE_MAP_WRITE,
                                             PAGE_READWRITE, SEC_RESERVE, ERA_PHYS_SIZE, NULL, NULL, 0 );
        if (InterlockedCompareExchangePointer( &phys_section, created, NULL ) != NULL && created)
            CloseHandle( created );
        s = phys_section;
    }
    return s;
}

static HANDLE get_esram_section(void)
{
    HANDLE s = InterlockedCompareExchangePointer( &esram_section, NULL, NULL );
    if (!s)
    {
        HANDLE created = CreateFileMapping2( INVALID_HANDLE_VALUE, NULL, FILE_MAP_READ | FILE_MAP_WRITE,
                                             PAGE_READWRITE, SEC_RESERVE, ERA_ESRAM_SIZE, NULL, NULL, 0 );
        if (InterlockedCompareExchangePointer( &esram_section, created, NULL ) != NULL && created)
            CloseHandle( created );
        s = esram_section;
    }
    return s;
}

static BOOL query_mappable_locked( const void *addr, struct mappable_entry *out )
{
    ULONG_PTR p = (ULONG_PTR)addr;
    ULONG i;
    for (i = 0; i < mappable_count; i++)
    {
        if (p >= mappables[i].base && p < mappables[i].base + mappables[i].size)
        {
            if (out) *out = mappables[i];
            return TRUE;
        }
    }
    return FALSE;
}

void * WINAPI EraVirtualAllocEx( HANDLE process, void *addr, SIZE_T size, DWORD alloc_type, DWORD protect )
{
    MEM_ADDRESS_REQUIREMENTS addr_req;
    MEM_EXTENDED_PARAMETER ext;
    struct mappable_entry m = { 0 };
    BOOL is_mappable = FALSE;
    SIZE_T page_sz = PAGE_SIZE_4KB;

    memset( &addr_req, 0, sizeof(addr_req) );
    memset( &ext, 0, sizeof(ext) );
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &addr_req;

    if (alloc_type & (MEM_RESERVE | MEM_TOP_DOWN))
    {
        is_mappable = !!(alloc_type & (MEM_LARGE_PAGES | MEM_4MB_PAGES));
        if (!addr)
        {
            if (alloc_type & MEM_4MB_PAGES) addr_req.Alignment = PAGE_SIZE_4MB;
            if (alloc_type & MEM_GRAPHICS)
            {
                addr_req.LowestStartingAddress = (void *)0x100000000ull;
                addr_req.HighestEndingAddress = (void *)0xFFFFFFFFFFull;
            }
            else if (alloc_type & MEM_TITLE)
            {
                addr_req.LowestStartingAddress = (void *)0x40000000000ull;
                addr_req.HighestEndingAddress = (void *)0x7FFFFFFFFFFull;
            }
            else
            {
                addr_req.LowestStartingAddress = (void *)0x20000000000ull;
                addr_req.HighestEndingAddress = (void *)0x3FFFFFFFFFFull;
            }
        }
    }
    else if (addr && (alloc_type & MEM_COMMIT))
    {
        AcquireSRWLockShared( &mappable_lock );
        is_mappable = query_mappable_locked( addr, &m );
        ReleaseSRWLockShared( &mappable_lock );
    }

    if (!is_mappable)
    {
        void *res = VirtualAlloc2( process, addr, size, alloc_type & ERA_MEM_MASK, protect & ERA_PAGE_MASK,
                                   addr_req.LowestStartingAddress ? &ext : NULL,
                                   addr_req.LowestStartingAddress ? 1 : 0 );
        if (!res && addr_req.LowestStartingAddress)
            res = VirtualAlloc2( process, addr, size, alloc_type & ERA_MEM_MASK, protect & ERA_PAGE_MASK, NULL, 0 );
        return res;
    }

    page_sz = ((alloc_type & MEM_4MB_PAGES) || m.is_4mb) ? PAGE_SIZE_4MB : PAGE_SIZE_64K;
    size = (size + page_sz - 1) & ~(page_sz - 1);
    addr = (void *)((ULONG_PTR)addr & ~(page_sz - 1));

    if (alloc_type & (MEM_RESERVE | MEM_TOP_DOWN))
    {
        addr = VirtualAlloc2( process, addr, size,
                              MEM_RESERVE | MEM_RESERVE_PLACEHOLDER | (alloc_type & MEM_TOP_DOWN),
                              PAGE_NOACCESS,
                              addr_req.LowestStartingAddress ? &ext : NULL,
                              addr_req.LowestStartingAddress ? 1 : 0 );
        if (!addr && addr_req.LowestStartingAddress)
            addr = VirtualAlloc2( process, NULL, size,
                                  MEM_RESERVE | MEM_RESERVE_PLACEHOLDER | (alloc_type & MEM_TOP_DOWN),
                                  PAGE_NOACCESS, NULL, 0 );
        if (addr)
        {
            SIZE_T off;
            for (off = page_sz; off < size; off += page_sz)
                VirtualFreeEx( process, (BYTE *)addr + off, page_sz, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER );

            AcquireSRWLockExclusive( &mappable_lock );
            if (mappable_count < MAX_MAPPABLES)
            {
                mappables[mappable_count].base = (ULONG_PTR)addr;
                mappables[mappable_count].size = size;
                mappables[mappable_count].is_4mb = !!(alloc_type & MEM_4MB_PAGES);
                mappable_count++;
            }
            ReleaseSRWLockExclusive( &mappable_lock );
        }
    }

    if (addr && (alloc_type & MEM_COMMIT))
    {
        HANDLE hmap = CreateFileMapping2( INVALID_HANDLE_VALUE, NULL, FILE_MAP_READ | FILE_MAP_WRITE,
                                          PAGE_READWRITE, SEC_RESERVE, size, NULL, NULL, 0 );
        SIZE_T off;
        if (!hmap) { SetLastError( ERROR_OUTOFMEMORY ); return NULL; }
        for (off = 0; off < size; off += page_sz)
        {
            void *p = (BYTE *)addr + off;
            MapViewOfFile3( hmap, process, p, off, page_sz, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0 );
            VirtualAlloc2( process, p, page_sz, MEM_COMMIT, protect & ERA_PAGE_MASK, NULL, 0 );
        }
        CloseHandle( hmap );
    }

    return addr;
}

void * WINAPI EraVirtualAlloc( void *addr, SIZE_T size, DWORD alloc_type, DWORD protect )
{
    return EraVirtualAllocEx( GetCurrentProcess(), addr, size, alloc_type, protect );
}

BOOL WINAPI EraVirtualFreeEx( HANDLE process, void *addr, SIZE_T size, DWORD free_type )
{
    struct mappable_entry m;
    BOOL found;

    AcquireSRWLockShared( &mappable_lock );
    found = query_mappable_locked( addr, &m );
    ReleaseSRWLockShared( &mappable_lock );

    if (found)
    {
        ULONG_PTR page_sz = m.is_4mb ? PAGE_SIZE_4MB : PAGE_SIZE_64K;
        ULONG_PTR base_page = (ULONG_PTR)addr & ~(page_sz - 1);
        ULONG_PTR last_page, p;
        BOOL status;
        ULONG i;

        if (free_type == MEM_RELEASE && ((ULONG_PTR)addr != m.base || size)) return FALSE;
        if (free_type == MEM_RELEASE || (free_type == MEM_DECOMMIT && !size))
            size = m.size - (base_page - m.base);
        last_page = ((ULONG_PTR)addr + size - 1) & ~(page_sz - 1);

        for (p = base_page; p <= last_page; p += page_sz)
            UnmapViewOfFile2( process, (void *)p, MEM_PRESERVE_PLACEHOLDER );
        if (free_type == MEM_DECOMMIT) return TRUE;

        VirtualFreeEx( process, addr, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS );
        AcquireSRWLockExclusive( &mappable_lock );
        status = VirtualFreeEx( process, addr, 0, MEM_RELEASE );
        if (status)
        {
            for (i = 0; i < mappable_count; i++)
            {
                if (mappables[i].base == m.base)
                {
                    mappables[i] = mappables[--mappable_count];
                    break;
                }
            }
        }
        ReleaseSRWLockExclusive( &mappable_lock );
        return status;
    }

    return VirtualFreeEx( process, addr, size, free_type );
}

BOOL WINAPI EraVirtualFree( void *addr, SIZE_T size, DWORD free_type )
{
    return EraVirtualFreeEx( GetCurrentProcess(), addr, size, free_type );
}

SIZE_T WINAPI EraVirtualQueryEx( HANDLE process, const void *addr, MEMORY_BASIC_INFORMATION *buf, SIZE_T len )
{
    return VirtualQueryEx( process, addr, buf, len );
}

SIZE_T WINAPI EraVirtualQuery( const void *addr, MEMORY_BASIC_INFORMATION *buf, SIZE_T len )
{
    return VirtualQuery( addr, buf, len );
}

BOOL WINAPI EraVirtualProtectEx( HANDLE process, void *addr, SIZE_T size, DWORD new_prot, DWORD *old_prot )
{
    DWORD dummy = 0;
    return VirtualProtectEx( process, addr, size, new_prot, old_prot ? old_prot : &dummy );
}

BOOL WINAPI EraVirtualProtect( void *addr, SIZE_T size, DWORD new_prot, DWORD *old_prot )
{
    return EraVirtualProtectEx( GetCurrentProcess(), addr, size, new_prot, old_prot );
}

BOOL WINAPI AllocateTitlePhysicalPages( HANDLE process, DWORD alloc_type, ULONG_PTR *num_pages, ULONG_PTR *pages )
{
    ULONG_PTR requested, allocated = 0, per_region, i, j;

    if (!num_pages || !pages ||
        (alloc_type & (MEM_LARGE_PAGES | MEM_4MB_PAGES)) == 0 ||
        ((alloc_type & MEM_4MB_PAGES) && (*num_pages & 63)))
    {
        if (num_pages) *num_pages = 0;
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }

    requested = *num_pages;
    per_region = (alloc_type & MEM_4MB_PAGES) ? 64 : 1;

    AcquireSRWLockExclusive( &phys_lock );
    for (i = 0; i + per_region <= ERA_PHYS_PAGES && allocated < requested; )
    {
        BOOL ok = TRUE;
        for (j = 0; j < per_region; j++)
            if (phys_bitmap[(i + j) >> 3] & (1u << ((i + j) & 7))) { ok = FALSE; break; }
        if (!ok) { i++; continue; }
        for (j = 0; j < per_region; j++)
        {
            phys_bitmap[(i + j) >> 3] |= (BYTE)(1u << ((i + j) & 7));
            pages[allocated++] = i + j;
        }
        i += per_region;
    }
    ReleaseSRWLockExclusive( &phys_lock );

    *num_pages = allocated;
    SetLastError( allocated ? ERROR_SUCCESS : ERROR_OUTOFMEMORY );
    return allocated > 0;
}

BOOL WINAPI FreeTitlePhysicalPages( HANDLE process, ULONG_PTR num_pages, ULONG_PTR *pages )
{
    ULONG_PTR i;
    if (num_pages && !pages) { SetLastError( ERROR_INVALID_PARAMETER ); return FALSE; }
    AcquireSRWLockExclusive( &phys_lock );
    for (i = 0; i < num_pages; i++)
        if (pages[i] < ERA_PHYS_PAGES)
            phys_bitmap[pages[i] >> 3] &= (BYTE)~(1u << (pages[i] & 7));
    ReleaseSRWLockExclusive( &phys_lock );
    SetLastError( ERROR_SUCCESS );
    return TRUE;
}

void * WINAPI MapTitlePhysicalPages( void *va, ULONG_PTR num_pages, DWORD alloc_type, DWORD protect, ULONG_PTR *pages )
{
    ULONG_PTR page_sz, step, i;
    HANDLE sec;
    MEMORY_BASIC_INFORMATION mbi;

    if (!pages || (alloc_type & (MEM_LARGE_PAGES | MEM_4MB_PAGES)) == 0 ||
        ((alloc_type & MEM_4MB_PAGES) && (num_pages & 63)))
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return NULL;
    }

    page_sz = (alloc_type & MEM_4MB_PAGES) ? PAGE_SIZE_4MB : PAGE_SIZE_64K;
    step = (alloc_type & MEM_4MB_PAGES) ? 64 : 1;
    if (va && ((ULONG_PTR)va & (page_sz - 1))) { SetLastError( ERROR_INVALID_PARAMETER ); return NULL; }

    if (!va || !VirtualQuery( va, &mbi, sizeof(mbi) ) || mbi.State == MEM_FREE)
    {
        va = EraVirtualAlloc( va, num_pages * PAGE_SIZE_64K, MEM_RESERVE | alloc_type, PAGE_NOACCESS );
        if (!va) return NULL;
    }

    sec = get_phys_section();
    for (i = 0; i < num_pages; i += step)
    {
        ULONG_PTR phys_off = PAGE_SIZE_64K * pages[i];
        void *page_va = (BYTE *)va + i * PAGE_SIZE_64K;
        UnmapViewOfFile2( GetCurrentProcess(), page_va, MEM_PRESERVE_PLACEHOLDER );
        MapViewOfFile3( sec, NULL, page_va, phys_off, page_sz, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0 );
        VirtualAlloc2( NULL, page_va, page_sz, MEM_COMMIT, protect & ERA_PAGE_MASK, NULL, 0 );
    }
    SetLastError( ERROR_SUCCESS );
    return va;
}

HRESULT WINAPI MapTitleEsramPages( void *va, UINT num_pages, DWORD alloc_type, const UINT *pages )
{
    SIZE_T page_sz;
    UINT i;
    HANDLE sec;

    if (!va || (alloc_type & (MEM_LARGE_PAGES | MEM_4MB_PAGES)) == 0) return E_INVALIDARG;
    page_sz = (alloc_type & MEM_4MB_PAGES) ? PAGE_SIZE_4MB : PAGE_SIZE_64K;
    if ((ULONG_PTR)num_pages * page_sz > ERA_ESRAM_SIZE || ((ULONG_PTR)va & (page_sz - 1))) return E_INVALIDARG;

    if (!pages)
    {
        for (i = 0; i < num_pages; i++)
            UnmapViewOfFile2( GetCurrentProcess(), (BYTE *)va + (SIZE_T)i * page_sz, MEM_PRESERVE_PLACEHOLDER );
        return S_OK;
    }

    sec = get_esram_section();
    for (i = 0; i < num_pages; i++)
    {
        ULONG_PTR off = (ULONG_PTR)pages[i] * page_sz;
        void *p = (BYTE *)va + (SIZE_T)i * page_sz;
        if (off + page_sz > ERA_ESRAM_SIZE) return E_INVALIDARG;
        MapViewOfFile3( sec, NULL, p, off, page_sz, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0 );
        VirtualAlloc2( NULL, p, page_sz, MEM_COMMIT, PAGE_READWRITE, NULL, 0 );
    }
    return S_OK;
}

/* ------------------------------------------------------------------
 * ERA XMem allocator
 * ------------------------------------------------------------------ */

static XMEMALLOC_ROUTINE era_alloc_hook;
static XMEMFREE_ROUTINE  era_free_hook;

void * WINAPI XMemAllocDefault( SIZE_T size, ULONGLONG attr )
{
    ULONG mem_type = (ULONG)((attr >> 29) & 0xf);
    ULONG page_sz = (ULONG)((attr >> 14) & 0x3);
    ULONG align_bits = (ULONG)((attr >> 24) & 0x1f);

    if (mem_type != 0)
    {
        DWORD flags = MEM_COMMIT | MEM_RESERVE | ((page_sz == 2) ? MEM_4MB_PAGES : MEM_LARGE_PAGES);
        if (mem_type >= 1 && mem_type <= 6) flags |= MEM_GRAPHICS;
        return EraVirtualAlloc( NULL, size, flags, PAGE_READWRITE );
    }
    {
        SIZE_T align = (align_bits >= 4 && align_bits <= 16) ? ((SIZE_T)1 << align_bits) : 16;
        void *raw = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, size + align + sizeof(void *) );
        void *aligned;
        if (!raw) return NULL;
        aligned = (void *)(((ULONG_PTR)raw + sizeof(void *) + align - 1) & ~(align - 1));
        ((void **)aligned)[-1] = raw;
        return aligned;
    }
}

void WINAPI XMemFreeDefault( void *addr, ULONGLONG attr )
{
    ULONG mem_type = (ULONG)((attr >> 29) & 0xf);
    if (!addr) return;
    if (mem_type != 0)
    {
        EraVirtualFree( addr, 0, MEM_RELEASE );
        return;
    }
    HeapFree( GetProcessHeap(), 0, ((void **)addr)[-1] );
}

void * WINAPI XMemAlloc( SIZE_T size, ULONGLONG attr )
{
    return era_alloc_hook ? era_alloc_hook( size, attr ) : XMemAllocDefault( size, attr );
}

void WINAPI XMemFree( void *addr, ULONGLONG attr )
{
    if (era_free_hook) era_free_hook( addr, attr );
    else XMemFreeDefault( addr, attr );
}

void WINAPI XMemSetAllocationHooks( XMEMALLOC_ROUTINE alloc_fn, XMEMFREE_ROUTINE free_fn )
{
    era_alloc_hook = alloc_fn;
    era_free_hook = free_fn;
}

void WINAPI XMemCheckDefaultHeaps(void) {}
BOOL WINAPI XMemSetAllocationHysteresis( void ) { return TRUE; }
SIZE_T WINAPI XMemGetAllocationHysteresis( void ) { return 0x100000; }
BOOL WINAPI XMemPreallocateFreeSpace( void ) { return TRUE; }
BOOL WINAPI XMemGetAllocationStatistics( void ) { return TRUE; }
BOOL WINAPI XMemGetAuxiliaryTitleMemory( void ) { SetLastError( ERROR_CALL_NOT_IMPLEMENTED ); return FALSE; }
void WINAPI XMemReleaseAuxiliaryTitleMemory( void ) {}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
