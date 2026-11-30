/*
 * Xbox Audio Co-Processor HAL & APU Heap (AcpHal.dll)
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
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(acphal);

/* Contiguous APU virtual arena mapped 1:1 to 32-bit APU addresses [0x00100000, ...) */
#define APU_BASE_ADDR 0x00100000u

struct apu_block
{
    UINT32 offset;
    UINT32 size;
    BOOL   in_use;
};

#define MAX_APU_BLOCKS 4096

static CRITICAL_SECTION apu_cs;
static CRITICAL_SECTION_DEBUG apu_cs_debug =
{
    0, 0, &apu_cs,
    { &apu_cs_debug.ProcessLocksList, &apu_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": apu_cs") }
};
static CRITICAL_SECTION apu_cs = { &apu_cs_debug, -1, 0, 0, 0, 0 };

static BYTE  *apu_arena;
static UINT32 apu_arena_size;
static UINT32 apu_bump_offset;
static struct apu_block apu_blocks[MAX_APU_BLOCKS];
static UINT32 apu_block_count;

static HRESULT ensure_apu_heap_locked( UINT32 min_size )
{
    if (apu_arena) return S_OK;
    if (min_size < 64u * 1024 * 1024) min_size = 64u * 1024 * 1024;
    if (min_size > 512u * 1024 * 1024) min_size = 512u * 1024 * 1024;
    apu_arena = VirtualAlloc( NULL, min_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE );
    if (!apu_arena) return E_OUTOFMEMORY;
    apu_arena_size = min_size;
    apu_bump_offset = 0;
    apu_block_count = 0;
    return S_OK;
}

HRESULT WINAPI ApuCreateHeap( UINT32 cached_size, UINT32 noncached_size )
{
    UINT32 total = cached_size + noncached_size;
    HRESULT hr;

    TRACE( "(cached=%#x, noncached=%#x)\n", cached_size, noncached_size );
    EnterCriticalSection( &apu_cs );
    hr = ensure_apu_heap_locked( total ? total : 64u * 1024 * 1024 );
    LeaveCriticalSection( &apu_cs );
    return hr;
}

HRESULT WINAPI ApuAlloc( void **out_va, void **out_apu_unused, UINT32 size, UINT32 align, UINT32 flags )
{
    UINT32 aligned_off, alloc_sz, i;
    HRESULT hr;

    TRACE( "(%p, %p, size=%#x, align=%#x, flags=%#x)\n", out_va, out_apu_unused, size, align, flags );
    if (!out_va) return E_POINTER;
    *out_va = NULL;
    if (align < 64) align = 64;
    if (align & (align - 1)) align = 64;
    alloc_sz = size ? ((size + 63u) & ~63u) : 64u;

    EnterCriticalSection( &apu_cs );
    hr = ensure_apu_heap_locked( 64u * 1024 * 1024 );
    if (FAILED( hr ))
    {
        LeaveCriticalSection( &apu_cs );
        return hr;
    }

    /* Try reusing a freed block first */
    for (i = 0; i < apu_block_count; i++)
    {
        if (!apu_blocks[i].in_use && apu_blocks[i].size >= alloc_sz &&
            (apu_blocks[i].offset & (align - 1)) == 0)
        {
            apu_blocks[i].in_use = TRUE;
            *out_va = apu_arena + apu_blocks[i].offset;
            if (out_apu_unused) *(UINT32 *)out_apu_unused = APU_BASE_ADDR + apu_blocks[i].offset;
            LeaveCriticalSection( &apu_cs );
            return S_OK;
        }
    }

    aligned_off = (apu_bump_offset + align - 1) & ~(align - 1);
    if (aligned_off + alloc_sz > apu_arena_size || apu_block_count >= MAX_APU_BLOCKS)
    {
        LeaveCriticalSection( &apu_cs );
        return E_OUTOFMEMORY;
    }

    apu_blocks[apu_block_count].offset = aligned_off;
    apu_blocks[apu_block_count].size = alloc_sz;
    apu_blocks[apu_block_count].in_use = TRUE;
    apu_block_count++;
    apu_bump_offset = aligned_off + alloc_sz;

    *out_va = apu_arena + aligned_off;
    if (out_apu_unused) *(UINT32 *)out_apu_unused = APU_BASE_ADDR + aligned_off;
    LeaveCriticalSection( &apu_cs );
    return S_OK;
}

HRESULT WINAPI ApuFree( void *va )
{
    UINT32 off, i;
    TRACE( "(%p)\n", va );
    if (!va) return S_OK;

    EnterCriticalSection( &apu_cs );
    if (apu_arena && (BYTE *)va >= apu_arena && (BYTE *)va < apu_arena + apu_arena_size)
    {
        off = (UINT32)((BYTE *)va - apu_arena);
        for (i = 0; i < apu_block_count; i++)
        {
            if (apu_blocks[i].offset == off)
            {
                apu_blocks[i].in_use = FALSE;
                break;
            }
        }
    }
    LeaveCriticalSection( &apu_cs );
    return S_OK;
}

BOOL WINAPI ApuIsVirtualAddressValid( const void *va, UINT32 align_or_size )
{
    BOOL valid = FALSE;
    EnterCriticalSection( &apu_cs );
    if (apu_arena && (const BYTE *)va >= apu_arena && (const BYTE *)va < apu_arena + apu_arena_size)
        valid = TRUE;
    LeaveCriticalSection( &apu_cs );
    return valid;
}

UINT32 WINAPI ApuMapVirtualAddress( const void *va )
{
    UINT32 apu_addr = 0;
    EnterCriticalSection( &apu_cs );
    if (apu_arena && (const BYTE *)va >= apu_arena && (const BYTE *)va < apu_arena + apu_arena_size)
        apu_addr = APU_BASE_ADDR + (UINT32)((const BYTE *)va - apu_arena);
    LeaveCriticalSection( &apu_cs );
    return apu_addr;
}

void * WINAPI ApuMapApuAddress( UINT32 apu_addr )
{
    void *va = NULL;
    EnterCriticalSection( &apu_cs );
    if (apu_arena && apu_addr >= APU_BASE_ADDR && (apu_addr - APU_BASE_ADDR) < apu_arena_size)
        va = apu_arena + (apu_addr - APU_BASE_ADDR);
    LeaveCriticalSection( &apu_cs );
    return va;
}

HRESULT WINAPI ApuHeapGetState( void *state, UINT32 flags )
{
    if (state) memset( state, 0, 32 );
    return S_OK;
}

/* IAcpHal stub COM object */
struct acphal_obj
{
    const void *lpVtbl;
    LONG        ref;
};

static HRESULT WINAPI acphal_ok( void *self ) { return S_OK; }
static ULONG WINAPI acphal_AddRef( struct acphal_obj *o ) { return InterlockedIncrement( &o->ref ); }
static ULONG WINAPI acphal_Release( struct acphal_obj *o )
{
    ULONG r = InterlockedDecrement( &o->ref );
    if (!r) HeapFree( GetProcessHeap(), 0, o );
    return r;
}

static const void * const acphal_vtbl[32] =
{
    acphal_ok, acphal_AddRef, acphal_Release,
    acphal_ok, acphal_ok, acphal_ok, acphal_ok, acphal_ok,
    acphal_ok, acphal_ok, acphal_ok, acphal_ok, acphal_ok,
    acphal_ok, acphal_ok, acphal_ok, acphal_ok, acphal_ok,
    acphal_ok, acphal_ok, acphal_ok, acphal_ok, acphal_ok,
    acphal_ok, acphal_ok, acphal_ok, acphal_ok, acphal_ok,
    acphal_ok, acphal_ok, acphal_ok, acphal_ok,
};

HRESULT WINAPI AcpHalCreate( void **out )
{
    struct acphal_obj *o;
    TRACE( "(%p)\n", out );
    if (!out) return E_POINTER;
    o = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*o) );
    if (!o) return E_OUTOFMEMORY;
    o->lpVtbl = acphal_vtbl;
    o->ref = 1;
    *out = o;
    return S_OK;
}

typedef struct SHAPE_CONTEXTS_XS
{
    UINT32  numSrcContexts;
    UINT32  numEqCompContexts;
    UINT32  numFiltVolContexts;
    UINT32  numDmaContexts;
    UINT32  numXmaContexts;
    UINT32  numPcmContexts;

    void   *srcContextArray;
    void   *eqCompContextArray;
    void   *filtVolContextArray;
    void   *dmaContextArray;
    void   *xmaContextArray;
    void   *pcmContextArray;

    UINT32  apuSrcContextArray;
    UINT32  apuEqCompContextArray;
    UINT32  apuFiltVolContextArray;
    UINT32  apuDmaContextArray;
    UINT32  apuXmaContextArray;
    UINT32  apuPcmContextArray;
} SHAPE_CONTEXTS_XS;

static void *shape_allocs[6];

static HRESULT alloc_shape_array( UINT32 count, UINT32 elem_size, void **out_va, UINT32 *out_apu, int slot )
{
    void *va = NULL;
    UINT32 apu = 0;
    HRESULT hr;
    if (shape_allocs[slot]) { ApuFree( shape_allocs[slot] ); shape_allocs[slot] = NULL; }
    *out_va = NULL;
    *out_apu = 0;
    if (!count) return S_OK;
    hr = ApuAlloc( &va, (void **)&apu, count * elem_size, 64, 0 );
    if (FAILED( hr )) return hr;
    memset( va, 0, count * elem_size );
    shape_allocs[slot] = va;
    *out_va = va;
    *out_apu = apu;
    return S_OK;
}

HRESULT WINAPI AcpHalAllocateShapeContexts( void *desc )
{
    SHAPE_CONTEXTS_XS *ctx = desc;
    HRESULT hr;

    TRACE( "(%p)\n", desc );
    if (!ctx) return E_INVALIDARG;

    TRACE( "  src=%u eq=%u filt=%u dma=%u xma=%u pcm=%u\n",
           ctx->numSrcContexts, ctx->numEqCompContexts, ctx->numFiltVolContexts,
           ctx->numDmaContexts, ctx->numXmaContexts, ctx->numPcmContexts );

    if (FAILED( hr = alloc_shape_array( ctx->numSrcContexts,     32, &ctx->srcContextArray,     &ctx->apuSrcContextArray,     0 ))) return hr;
    if (FAILED( hr = alloc_shape_array( ctx->numEqCompContexts, 160, &ctx->eqCompContextArray,  &ctx->apuEqCompContextArray,  1 ))) return hr;
    if (FAILED( hr = alloc_shape_array( ctx->numFiltVolContexts, 32, &ctx->filtVolContextArray, &ctx->apuFiltVolContextArray, 2 ))) return hr;
    if (FAILED( hr = alloc_shape_array( ctx->numDmaContexts,     16, &ctx->dmaContextArray,     &ctx->apuDmaContextArray,     3 ))) return hr;
    if (FAILED( hr = alloc_shape_array( ctx->numXmaContexts,     64, &ctx->xmaContextArray,     &ctx->apuXmaContextArray,     4 ))) return hr;
    if (FAILED( hr = alloc_shape_array( ctx->numPcmContexts,     32, &ctx->pcmContextArray,     &ctx->apuPcmContextArray,     5 ))) return hr;
    return S_OK;
}

HRESULT WINAPI AcpHalReleaseShapeContexts(void)
{
    int i;
    TRACE( "()\n" );
    for (i = 0; i < 6; i++)
    {
        if (shape_allocs[i])
        {
            ApuFree( shape_allocs[i] );
            shape_allocs[i] = NULL;
        }
    }
    return S_OK;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
