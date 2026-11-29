/*
 * Xbox Series X|S Texture Address / Tiling Library (xg_xs.dll)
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

WINE_DEFAULT_DEBUG_CHANNEL(xg_xs);

struct xg_computer
{
    const void *lpVtbl;
    LONG        ref;
    UINT64      size_bytes;
    UINT64      base_align;
    UINT32      pitch_bytes;
};

static ULONG WINAPI xg_AddRef( struct xg_computer *c ) { return InterlockedIncrement( &c->ref ); }

static ULONG WINAPI xg_Release( struct xg_computer *c )
{
    ULONG r = InterlockedDecrement( &c->ref );
    if (!r) HeapFree( GetProcessHeap(), 0, c );
    return r;
}

static HRESULT WINAPI xg_GetResourceLayout( struct xg_computer *c, void *layout )
{
    if (layout)
    {
        memset( layout, 0, 128 );
        ((UINT64 *)layout)[0] = c->size_bytes;
        ((UINT64 *)layout)[1] = c->base_align;
    }
    return S_OK;
}

static UINT64 WINAPI xg_GetResourceSizeBytes( struct xg_computer *c )      { return c->size_bytes; }
static UINT64 WINAPI xg_GetResourceBaseAlignmentBytes( struct xg_computer *c ) { return c->base_align; }
static UINT32 WINAPI xg_GetMipLevelOffsetBytes( struct xg_computer *c, UINT32 plane, UINT32 mip ) { return 0; }
static UINT64 WINAPI xg_GetTexelElementOffsetBytes( struct xg_computer *c, UINT32 plane, UINT32 mip,
                                                    UINT64 x, UINT32 y, UINT32 z, UINT32 sample )
{
    return (y * (UINT64)c->pitch_bytes) + x * 4;
}
static HRESULT WINAPI xg_CopyIntoSubresource( struct xg_computer *c, void *dst, UINT32 plane, UINT32 sub,
                                              const void *src, UINT32 row_pitch, UINT32 slice_pitch )
{
    return S_OK;
}
static HRESULT WINAPI xg_CopyFromSubresource( struct xg_computer *c, void *dst, UINT32 plane, UINT32 sub,
                                              const void *src, UINT32 row_pitch, UINT32 slice_pitch )
{
    return S_OK;
}
static HRESULT WINAPI xg_stub_ok( struct xg_computer *c ) { return S_OK; }

static const void * const xg_computer_vtbl[24] =
{
    xg_AddRef,
    xg_Release,
    xg_GetResourceLayout,
    xg_GetResourceSizeBytes,
    xg_GetResourceBaseAlignmentBytes,
    xg_GetMipLevelOffsetBytes,
    xg_GetTexelElementOffsetBytes,
    xg_CopyIntoSubresource,
    xg_CopyFromSubresource,
    xg_stub_ok, xg_stub_ok, xg_stub_ok, xg_stub_ok, xg_stub_ok,
    xg_stub_ok, xg_stub_ok, xg_stub_ok, xg_stub_ok, xg_stub_ok,
    xg_stub_ok, xg_stub_ok, xg_stub_ok, xg_stub_ok, xg_stub_ok,
};

static HRESULT create_computer( void **out )
{
    struct xg_computer *c;
    if (!out) return E_POINTER;
    c = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c) );
    if (!c) return E_OUTOFMEMORY;
    c->lpVtbl = xg_computer_vtbl;
    c->ref = 1;
    c->size_bytes = 65536;
    c->base_align = 65536;
    c->pitch_bytes = 256;
    *out = c;
    return S_OK;
}

HRESULT WINAPI XGCreateTextureComputer( const void *desc, void **out )
{
    TRACE( "(%p, %p)\n", desc, out );
    return create_computer( out );
}

HRESULT WINAPI XGCreateTextureComputerFromDescriptor( const void *desc, void **out ) { return create_computer( out ); }
HRESULT WINAPI XGCreateTexture1DComputer( const void *desc, void **out ) { return create_computer( out ); }
HRESULT WINAPI XGCreateTexture2DComputer( const void *desc, void **out ) { return create_computer( out ); }
HRESULT WINAPI XGCreateTexture3DComputer( const void *desc, void **out ) { return create_computer( out ); }
HRESULT WINAPI XGCreateBVHComputer( const void *desc, void **out )       { return create_computer( out ); }

HRESULT WINAPI XGSuggestSwizzleMode( const void *desc, UINT32 *out_mode )
{
    TRACE( "(%p, %p)\n", desc, out_mode );
    if (out_mode) *out_mode = 0; /* XG_SWIZZLE_MODE_LINEAR */
    return S_OK;
}

UINT32 WINAPI XGComputeOptimalSwizzleMode( UINT32 a, UINT32 b, UINT32 c, UINT32 d, UINT32 e, UINT32 f, UINT32 g )
{
    return 0;
}

UINT32 WINAPI XGComputeOptimalDepthStencilSwizzleMode( UINT32 a, UINT32 b, UINT32 c, UINT32 d, UINT32 e, UINT32 f, UINT32 g )
{
    return 0;
}

HRESULT WINAPI XGComputeBufferLayout( const void *desc, void *layout )
{
    if (layout) { memset( layout, 0, 64 ); ((UINT64 *)layout)[0] = 65536; ((UINT64 *)layout)[1] = 256; }
    return S_OK;
}

HRESULT WINAPI XGComputeTexture1DLayout( const void *desc, void *layout ) { return XGComputeBufferLayout( desc, layout ); }
HRESULT WINAPI XGComputeTexture2DLayout( const void *desc, void *layout ) { return XGComputeBufferLayout( desc, layout ); }
HRESULT WINAPI XGComputeTexture3DLayout( const void *desc, void *layout ) { return XGComputeBufferLayout( desc, layout ); }

HRESULT WINAPI XGComputeTileShape( UINT32 a, UINT32 b, UINT32 c, UINT32 d, UINT32 e, UINT32 f, void *shape )
{
    if (shape) memset( shape, 0, 32 );
    return S_OK;
}

HRESULT WINAPI XGDecodeDCC( const void *a, void *b ) { return S_OK; }
HRESULT WINAPI XGEncodeDCC( const void *a, void *b ) { return S_OK; }
void    WINAPI XGEnableExclusiveLocking( BOOL enable ) {}
void    WINAPI XGEnterExclusiveLock(void) {}
void    WINAPI XGLeaveExclusiveLock(void) {}
HRESULT WINAPI XGInitializeLibrary( const void *opts ) { return S_OK; }
void    WINAPI XGTerminateLibrary(void) {}
void    WINAPI XGSetHardwareVersion( UINT32 ver ) {}
BOOL    WINAPI XGValidateDepthStencilSwizzleMode( UINT32 a, UINT32 b, UINT32 c, UINT32 d, UINT32 e, UINT32 f, UINT32 g ) { return TRUE; }
HRESULT WINAPI XGValidateDescriptor( const void *desc ) { return S_OK; }

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
