/*
 * Xbox Series X|S Direct3D 12 Phase-1 Shim (d3d12_xs.dll)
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

#define COBJMACROS
#include "initguid.h"
#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "d3d12.h"
#include "dxgi1_2.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

/* Additional Xbox-only exported GUIDs */
const GUID IID_ID3D12XboxDmaCommandList =
    { 0x87e45f93, 0xa8f1, 0x4b12, { 0x91,0x45,0x2e,0x8c,0x42,0x76,0x91,0x01 } };
const GUID IID_IGraphicsUnknown =
    { 0x00000000, 0x0000, 0x0000, { 0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46 } };
const GUID WKPDID_D3DDebugObjectNameW =
    { 0x4cca5fd8, 0x921f, 0x42c8, { 0x85,0x66,0x70,0xca,0xf2,0xa9,0xb7,0x41 } };

typedef HRESULT (WINAPI *PFN_D3D12CreateDevice)( IUnknown *, D3D_FEATURE_LEVEL, REFIID, void ** );
typedef HRESULT (WINAPI *PFN_D3D12SerializeRootSignature)( const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob ** );
typedef HRESULT (WINAPI *PFN_D3D12SerializeVersionedRootSignature)( const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **, ID3DBlob ** );
typedef HRESULT (WINAPI *PFN_D3D12CreateRootSignatureDeserializer)( const void *, SIZE_T, REFIID, void ** );
typedef HRESULT (WINAPI *PFN_D3D12CreateVersionedRootSignatureDeserializer)( const void *, SIZE_T, REFIID, void ** );
typedef HRESULT (WINAPI *PFN_D3D12GetDebugInterface)( REFIID, void ** );

static HMODULE g_d3d12_mod;
static DWORD g_debug_flags;

static HMODULE load_host_d3d12(void)
{
    if (!g_d3d12_mod) g_d3d12_mod = LoadLibraryW( L"d3d12.dll" );
    return g_d3d12_mod;
}

/* Simple ID3DBlob implementation for D3D10CreateBlob and fallback serialization */
struct xs_blob
{
    const void *lpVtbl;
    LONG        ref;
    SIZE_T      size;
    BYTE       *data;
};

static HRESULT WINAPI blob_QI( struct xs_blob *b, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    *out = b;
    InterlockedIncrement( &b->ref );
    return S_OK;
}

static ULONG WINAPI blob_AddRef( struct xs_blob *b ) { return InterlockedIncrement( &b->ref ); }

static ULONG WINAPI blob_Release( struct xs_blob *b )
{
    ULONG r = InterlockedDecrement( &b->ref );
    if (!r) { HeapFree( GetProcessHeap(), 0, b->data ); HeapFree( GetProcessHeap(), 0, b ); }
    return r;
}

static void * WINAPI blob_GetBufferPointer( struct xs_blob *b ) { return b->data; }
static SIZE_T WINAPI blob_GetBufferSize( struct xs_blob *b )    { return b->size; }

static const void * const xs_blob_vtbl[] =
{
    blob_QI, blob_AddRef, blob_Release, blob_GetBufferPointer, blob_GetBufferSize
};

HRESULT WINAPI D3D10CreateBlob( SIZE_T num_bytes, ID3DBlob **out )
{
    struct xs_blob *b;
    if (!out) return E_POINTER;
    b = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*b) );
    if (!b) return E_OUTOFMEMORY;
    b->lpVtbl = xs_blob_vtbl;
    b->ref = 1;
    b->size = num_bytes;
    if (num_bytes)
    {
        b->data = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, num_bytes );
        if (!b->data) { HeapFree( GetProcessHeap(), 0, b ); return E_OUTOFMEMORY; }
    }
    *out = (ID3DBlob *)b;
    return S_OK;
}

/* Xbox IGraphicsUnknown-compatible wrapper object (inline m_Flags + m_RefCount at +0x08 / +0x0C) */
struct xs_device_wrapper
{
    const void   *lpVtbl;
    UINT32        m_Flags;     /* +0x08: xbox::IGraphicsUnknown flags */
    LONG          m_RefCount;  /* +0x0C: xbox::IGraphicsUnknown inline refcount */
    ID3D12Device *inner;       /* +0x10: optional real Wine vkd3d D3D12 device */
};

static HRESULT WINAPI xs_dev_QI( struct xs_device_wrapper *d, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (d->inner && SUCCEEDED( ID3D12Device_QueryInterface( d->inner, riid, out ) ))
        return S_OK;
    *out = d;
    InterlockedIncrement( &d->m_RefCount );
    return S_OK;
}

static ULONG WINAPI xs_dev_AddRef( struct xs_device_wrapper *d )
{
    return InterlockedIncrement( &d->m_RefCount );
}

static ULONG WINAPI xs_dev_Release( struct xs_device_wrapper *d )
{
    ULONG r = InterlockedDecrement( &d->m_RefCount );
    if (!r)
    {
        if (d->inner) ID3D12Device_Release( d->inner );
        HeapFree( GetProcessHeap(), 0, d );
    }
    return r;
}

static HRESULT WINAPI xs_dev_stub_ok( struct xs_device_wrapper *d )
{
    return S_OK;
}

/* 128-slot vtable for Phase-1 Scarlett ID3D12Device bringup */
static const void * const xs_device_vtbl[128] =
{
    xs_dev_QI, xs_dev_AddRef, xs_dev_Release,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
    xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok, xs_dev_stub_ok,
};

HRESULT WINAPI D3D12ConfigureVirtualMemoryX( const void *config )
{
    TRACE( "(%p)\n", config );
    return S_OK;
}

HRESULT WINAPI D3D12CreateDevice( IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID riid, void **out )
{
    HMODULE mod = load_host_d3d12();
    PFN_D3D12CreateDevice fn = mod ? (PFN_D3D12CreateDevice)GetProcAddress( mod, "D3D12CreateDevice" ) : NULL;
    TRACE( "(%p, %#x, %s, %p)\n", adapter, level, debugstr_guid(riid), out );
    if (fn) return fn( adapter, level, riid, out );
    return E_NOINTERFACE;
}

HRESULT WINAPI D3D12XboxCreateDevice( IUnknown *adapter, const void *params, REFIID riid, void **out )
{
    struct xs_device_wrapper *w;
    ID3D12Device *inner = NULL;
    HMODULE mod;
    PFN_D3D12CreateDevice fn;

    TRACE( "(adapter=%p, params=%p, riid=%s, out=%p)\n", adapter, params, debugstr_guid(riid), out );
    if (!out) return E_POINTER;

    mod = load_host_d3d12();
    fn = mod ? (PFN_D3D12CreateDevice)GetProcAddress( mod, "D3D12CreateDevice" ) : NULL;
    if (fn) fn( adapter, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device, (void **)&inner );

    w = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*w) );
    if (!w) { if (inner) ID3D12Device_Release( inner ); return E_OUTOFMEMORY; }
    w->lpVtbl = xs_device_vtbl;
    w->m_Flags = 0;
    w->m_RefCount = 1;
    w->inner = inner;
    *out = w;
    return S_OK;
}

HRESULT WINAPI D3D12SerializeRootSignature( const D3D12_ROOT_SIGNATURE_DESC *desc,
                                            D3D_ROOT_SIGNATURE_VERSION ver,
                                            ID3DBlob **blob, ID3DBlob **err_blob )
{
    HMODULE mod = load_host_d3d12();
    PFN_D3D12SerializeRootSignature fn = mod ? (PFN_D3D12SerializeRootSignature)GetProcAddress( mod, "D3D12SerializeRootSignature" ) : NULL;
    if (fn) return fn( desc, ver, blob, err_blob );
    if (err_blob) *err_blob = NULL;
    return D3D10CreateBlob( 64, blob );
}

HRESULT WINAPI D3D12SerializeVersionedRootSignature( const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
                                                     ID3DBlob **blob, ID3DBlob **err_blob )
{
    HMODULE mod = load_host_d3d12();
    PFN_D3D12SerializeVersionedRootSignature fn =
        mod ? (PFN_D3D12SerializeVersionedRootSignature)GetProcAddress( mod, "D3D12SerializeVersionedRootSignature" ) : NULL;
    TRACE( "(%p, %p, %p)\n", desc, blob, err_blob );
    if (fn)
    {
        HRESULT hr = fn( desc, blob, err_blob );
        if (SUCCEEDED( hr )) return hr;
    }
    if (err_blob) *err_blob = NULL;
    return D3D10CreateBlob( 64, blob );
}

HRESULT WINAPI D3D12CreateRootSignatureDeserializer( const void *src, SIZE_T size, REFIID riid, void **out )
{
    HMODULE mod = load_host_d3d12();
    PFN_D3D12CreateRootSignatureDeserializer fn =
        mod ? (PFN_D3D12CreateRootSignatureDeserializer)GetProcAddress( mod, "D3D12CreateRootSignatureDeserializer" ) : NULL;
    if (fn) return fn( src, size, riid, out );
    return E_NOTIMPL;
}

HRESULT WINAPI D3D12CreateVersionedRootSignatureDeserializer( const void *src, SIZE_T size, REFIID riid, void **out )
{
    HMODULE mod = load_host_d3d12();
    PFN_D3D12CreateVersionedRootSignatureDeserializer fn =
        mod ? (PFN_D3D12CreateVersionedRootSignatureDeserializer)GetProcAddress( mod, "D3D12CreateVersionedRootSignatureDeserializer" ) : NULL;
    if (fn) return fn( src, size, riid, out );
    return E_NOTIMPL;
}

HRESULT WINAPI D3D12GetDebugInterface( REFIID riid, void **out )
{
    HMODULE mod = load_host_d3d12();
    PFN_D3D12GetDebugInterface fn = mod ? (PFN_D3D12GetDebugInterface)GetProcAddress( mod, "D3D12GetDebugInterface" ) : NULL;
    if (fn) return fn( riid, out );
    return E_NOINTERFACE;
}

void WINAPI D3D12ZeroMemoryX( void *dst, SIZE_T size )
{
    if (dst && size) memset( dst, 0, size );
}

SIZE_T WINAPI GetFrameBufferPreserveMemorySizeBytes(void) { return 0; }
HRESULT WINAPI PixGetPixieEntryPoints( void *out ) { return E_NOTIMPL; }
HRESULT WINAPI D3D12UploadCustomMicrocodeX( const void *data, SIZE_T size ) { return S_OK; }
void WINAPI D3D12XboxEnableMemoryProfiling( BOOL enable ) {}
DWORD WINAPI D3D12XboxGetProcessDebugFlags(void) { return g_debug_flags; }
void WINAPI D3D12XboxSetProcessDebugFlags( DWORD flags ) { g_debug_flags = flags; }
void WINAPI D3DFlushEntireCpuCache(void) {}
HRESULT WINAPI DXGIXGetFrameStatistics( UINT count, void *stats ) { if (stats && count) memset( stats, 0, count * 64 ); return S_OK; }
HRESULT WINAPI DXGIXPresentArray( UINT sync, UINT present_token, UINT flags, UINT count, const void *params, const void *rects ) { return S_OK; }
HRESULT WINAPI DXGIXSetFrameNotification( UINT flags, HANDLE ev ) { return S_OK; }
HRESULT WINAPI DXGIXSetVLineNotification( UINT flags, UINT vline, HANDLE ev ) { return S_OK; }
HRESULT WINAPI InternalDriverCallX( ULONG code, void *in_buf, ULONG in_len, void *out_buf, ULONG out_len ) { return S_OK; }

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
