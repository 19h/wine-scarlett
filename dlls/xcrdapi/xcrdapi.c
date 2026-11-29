/*
 * Xbox Storage / DirectStorage API (xcrdapi.dll)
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
#include <stdbool.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "guiddef.h"
#include "wine/debug.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(xcrdapi);

/* ------------------------------------------------------------------
 * IDStorageFileX
 * ------------------------------------------------------------------ */

struct ds_file
{
    const void *lpVtbl;
    LONG        ref;
    HANDLE      handle;
};

static HRESULT WINAPI ds_file_QI( struct ds_file *f, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    *out = f;
    InterlockedIncrement( &f->ref );
    return S_OK;
}

static ULONG WINAPI ds_file_AddRef( struct ds_file *f )
{
    return InterlockedIncrement( &f->ref );
}

static ULONG WINAPI ds_file_Release( struct ds_file *f )
{
    ULONG r = InterlockedDecrement( &f->ref );
    if (!r)
    {
        if (f->handle != INVALID_HANDLE_VALUE) CloseHandle( f->handle );
        HeapFree( GetProcessHeap(), 0, f );
    }
    return r;
}

static void WINAPI ds_file_Close( struct ds_file *f )
{
    if (f->handle != INVALID_HANDLE_VALUE)
    {
        CloseHandle( f->handle );
        f->handle = INVALID_HANDLE_VALUE;
    }
}

static HRESULT WINAPI ds_file_GetFileInformation( struct ds_file *f, BY_HANDLE_FILE_INFORMATION *info )
{
    if (!info) return E_POINTER;
    if (f->handle == INVALID_HANDLE_VALUE) return E_HANDLE;
    if (!GetFileInformationByHandle( f->handle, info ))
        return HRESULT_FROM_WIN32( GetLastError() );
    return S_OK;
}

static const void * const ds_file_vtbl[] =
{
    ds_file_QI,
    ds_file_AddRef,
    ds_file_Release,
    ds_file_Close,
    ds_file_GetFileInformation,
};

/* ------------------------------------------------------------------
 * IDStorageStatusArrayX
 * ------------------------------------------------------------------ */

struct ds_status_array
{
    const void *lpVtbl;
    LONG        ref;
    UINT32      capacity;
    HRESULT    *results;
    LONG       *completed;
};

static HRESULT WINAPI ds_status_QI( struct ds_status_array *s, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    *out = s;
    InterlockedIncrement( &s->ref );
    return S_OK;
}

static ULONG WINAPI ds_status_AddRef( struct ds_status_array *s )
{
    return InterlockedIncrement( &s->ref );
}

static ULONG WINAPI ds_status_Release( struct ds_status_array *s )
{
    ULONG r = InterlockedDecrement( &s->ref );
    if (!r)
    {
        HeapFree( GetProcessHeap(), 0, s->results );
        HeapFree( GetProcessHeap(), 0, s->completed );
        HeapFree( GetProcessHeap(), 0, s );
    }
    return r;
}

static bool WINAPI ds_status_IsComplete( struct ds_status_array *s, UINT32 index )
{
    if (index >= s->capacity) return true;
    return InterlockedCompareExchange( &s->completed[index], 0, 0 ) != 0;
}

static HRESULT WINAPI ds_status_GetHResult( struct ds_status_array *s, UINT32 index )
{
    if (index >= s->capacity) return E_INVALIDARG;
    return s->results[index];
}

static const void * const ds_status_vtbl[] =
{
    ds_status_QI,
    ds_status_AddRef,
    ds_status_Release,
    ds_status_IsComplete,
    ds_status_GetHResult,
};

/* ------------------------------------------------------------------
 * IDStorageQueueX (worker-thread-backed async file reader)
 * ------------------------------------------------------------------ */

/* Standard DirectStorage DSTORAGE_REQUEST layout (memory/file source) */
typedef struct ds_request_raw
{
    uint64_t options;
    struct {
        struct ds_file *file;
        uint64_t        offset;
        uint32_t        size;
    } source;
    void    *destination;
    uint32_t dst_size;
    uint64_t cancellation_tag;
    const char *name;
} ds_request_raw;

enum ds_item_kind { DS_ITEM_READ = 1, DS_ITEM_STATUS = 2, DS_ITEM_EVENT = 3 };

struct ds_queue_item
{
    struct list             entry;
    enum ds_item_kind       kind;
    struct ds_file         *file;
    uint64_t                offset;
    uint32_t                size;
    void                   *dst;
    uint32_t                dst_size;
    struct ds_status_array *status_arr;
    UINT32                  status_idx;
    HANDLE                  event;
};

struct ds_queue
{
    const void        *lpVtbl;
    LONG               ref;
    CRITICAL_SECTION   cs;
    CONDITION_VARIABLE cv;
    struct list        pending;
    struct list        submitted;
    HANDLE             worker;
    HANDLE             error_event;
    BOOL               closing;
};

static DWORD WINAPI ds_queue_worker( void *param )
{
    struct ds_queue *q = param;
    for (;;)
    {
        struct ds_queue_item *item = NULL;
        EnterCriticalSection( &q->cs );
        while (list_empty( &q->submitted ) && !q->closing)
            SleepConditionVariableCS( &q->cv, &q->cs, 50 );
        if (!list_empty( &q->submitted ))
        {
            item = LIST_ENTRY( list_head( &q->submitted ), struct ds_queue_item, entry );
            list_remove( &item->entry );
        }
        else if (q->closing)
        {
            LeaveCriticalSection( &q->cs );
            break;
        }
        LeaveCriticalSection( &q->cs );

        if (!item) continue;
        if (item->kind == DS_ITEM_READ && item->file && item->file->handle != INVALID_HANDLE_VALUE && item->dst)
        {
            OVERLAPPED ov;
            DWORD rd = 0;
            memset( &ov, 0, sizeof(ov) );
            ov.Offset = (DWORD)(item->offset & 0xffffffffu);
            ov.OffsetHigh = (DWORD)(item->offset >> 32);
            ReadFile( item->file->handle, item->dst, item->size, &rd, &ov );
            ds_file_Release( item->file );
        }
        else if (item->kind == DS_ITEM_STATUS && item->status_arr)
        {
            if (item->status_idx < item->status_arr->capacity)
            {
                item->status_arr->results[item->status_idx] = S_OK;
                InterlockedExchange( &item->status_arr->completed[item->status_idx], 1 );
            }
            ds_status_Release( item->status_arr );
        }
        else if (item->kind == DS_ITEM_EVENT && item->event)
        {
            SetEvent( item->event );
        }
        HeapFree( GetProcessHeap(), 0, item );
    }
    return 0;
}

static HRESULT WINAPI ds_queue_QI( struct ds_queue *q, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    *out = q;
    InterlockedIncrement( &q->ref );
    return S_OK;
}

static ULONG WINAPI ds_queue_AddRef( struct ds_queue *q )
{
    return InterlockedIncrement( &q->ref );
}

static void WINAPI ds_queue_Close( struct ds_queue *q )
{
    EnterCriticalSection( &q->cs );
    q->closing = TRUE;
    WakeAllConditionVariable( &q->cv );
    LeaveCriticalSection( &q->cs );
    if (q->worker)
    {
        WaitForSingleObject( q->worker, 2000 );
        CloseHandle( q->worker );
        q->worker = NULL;
    }
}

static ULONG WINAPI ds_queue_Release( struct ds_queue *q )
{
    ULONG r = InterlockedDecrement( &q->ref );
    if (!r)
    {
        ds_queue_Close( q );
        if (q->error_event) CloseHandle( q->error_event );
        DeleteCriticalSection( &q->cs );
        HeapFree( GetProcessHeap(), 0, q );
    }
    return r;
}

static void WINAPI ds_queue_EnqueueRequest( struct ds_queue *q, const ds_request_raw *req )
{
    struct ds_queue_item *item;
    if (!req) return;
    item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
    if (!item) return;
    item->kind = DS_ITEM_READ;
    item->file = req->source.file;
    if (item->file) ds_file_AddRef( item->file );
    item->offset = req->source.offset;
    item->size = req->source.size;
    item->dst = req->destination;
    item->dst_size = req->dst_size;

    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_EnqueueStatus( struct ds_queue *q, struct ds_status_array *s, UINT32 index )
{
    struct ds_queue_item *item;
    if (!s) return;
    item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
    if (!item) return;
    item->kind = DS_ITEM_STATUS;
    item->status_arr = s;
    ds_status_AddRef( s );
    item->status_idx = index;
    if (index < s->capacity) InterlockedExchange( &s->completed[index], 0 );

    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_EnqueueSignal( struct ds_queue *q, void *fence, uint64_t value )
{
    TRACE( "(fence=%p, value=%#I64x)\n", fence, value );
}

static void WINAPI ds_queue_EnqueueSetEvent( struct ds_queue *q, HANDLE ev )
{
    struct ds_queue_item *item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
    if (!item) return;
    item->kind = DS_ITEM_EVENT;
    item->event = ev;
    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_Submit( struct ds_queue *q )
{
    EnterCriticalSection( &q->cs );
    list_move_tail( &q->submitted, &q->pending );
    WakeConditionVariable( &q->cv );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_CancelRequestsWithTag( struct ds_queue *q, uint64_t mask, uint64_t val ) {}

static HANDLE WINAPI ds_queue_GetErrorEvent( struct ds_queue *q )
{
    return q->error_event;
}

static void WINAPI ds_queue_RetrieveErrorRecord( struct ds_queue *q, void *record )
{
    if (record) memset( record, 0, 128 );
}

static void WINAPI ds_queue_Query( struct ds_queue *q, void *info )
{
    if (info) memset( info, 0, 64 );
}

static const void * const ds_queue_vtbl[] =
{
    ds_queue_QI,
    ds_queue_AddRef,
    ds_queue_Release,
    ds_queue_EnqueueRequest,
    ds_queue_EnqueueStatus,
    ds_queue_EnqueueSignal,
    ds_queue_Submit,
    ds_queue_CancelRequestsWithTag,
    ds_queue_Close,
    ds_queue_GetErrorEvent,
    ds_queue_RetrieveErrorRecord,
    ds_queue_Query,
    ds_queue_EnqueueSetEvent,
};

/* ------------------------------------------------------------------
 * IDStorageFactoryX (slot +0x40 = SetStagingBufferSize confirmed!)
 * ------------------------------------------------------------------ */

struct ds_factory
{
    const void *lpVtbl;
    LONG        ref;
    UINT32      staging_size;
    UINT32      debug_flags;
    HANDLE      error_event;
};

static HRESULT WINAPI ds_factory_QI( struct ds_factory *f, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    *out = f;
    InterlockedIncrement( &f->ref );
    return S_OK;
}

static ULONG WINAPI ds_factory_AddRef( struct ds_factory *f )
{
    return InterlockedIncrement( &f->ref );
}

static ULONG WINAPI ds_factory_Release( struct ds_factory *f )
{
    return InterlockedDecrement( &f->ref );
}

static HRESULT WINAPI ds_factory_CreateQueue( struct ds_factory *f, const void *desc, REFIID riid, void **out )
{
    struct ds_queue *q;
    TRACE( "(desc=%p, riid=%s, out=%p)\n", desc, debugstr_guid(riid), out );
    if (!out) return E_POINTER;
    q = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*q) );
    if (!q) return E_OUTOFMEMORY;
    q->lpVtbl = ds_queue_vtbl;
    q->ref = 1;
    InitializeCriticalSection( &q->cs );
    InitializeConditionVariable( &q->cv );
    list_init( &q->pending );
    list_init( &q->submitted );
    q->error_event = CreateEventW( NULL, TRUE, FALSE, NULL );
    q->worker = CreateThread( NULL, 0, ds_queue_worker, q, 0, NULL );
    *out = q;
    return S_OK;
}

static HRESULT WINAPI ds_factory_OpenFile( struct ds_factory *f, const WCHAR *path, REFIID riid, void **out )
{
    struct ds_file *file;
    HANDLE h;

    TRACE( "(path=%s, out=%p)\n", debugstr_w(path), out );
    if (!path || !out) return E_INVALIDARG;
    h = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
    if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32( GetLastError() );

    file = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*file) );
    if (!file) { CloseHandle( h ); return E_OUTOFMEMORY; }
    file->lpVtbl = ds_file_vtbl;
    file->ref = 1;
    file->handle = h;
    *out = file;
    return S_OK;
}

static HRESULT WINAPI ds_factory_CreateStatusArray( struct ds_factory *f, UINT32 capacity,
                                                    const char *name, REFIID riid, void **out )
{
    struct ds_status_array *s;
    if (!out || !capacity) return E_INVALIDARG;
    s = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s) );
    if (!s) return E_OUTOFMEMORY;
    s->lpVtbl = ds_status_vtbl;
    s->ref = 1;
    s->capacity = capacity;
    s->results = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, capacity * sizeof(HRESULT) );
    s->completed = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, capacity * sizeof(LONG) );
    if (!s->results || !s->completed)
    {
        HeapFree( GetProcessHeap(), 0, s->results );
        HeapFree( GetProcessHeap(), 0, s->completed );
        HeapFree( GetProcessHeap(), 0, s );
        return E_OUTOFMEMORY;
    }
    *out = s;
    return S_OK;
}

static void WINAPI ds_factory_SetDebugFlags( struct ds_factory *f, UINT32 flags )
{
    f->debug_flags = flags;
}

static HANDLE WINAPI ds_factory_GetErrorEvent( struct ds_factory *f )
{
    if (!f->error_event) f->error_event = CreateEventW( NULL, TRUE, FALSE, NULL );
    return f->error_event;
}

static HRESULT WINAPI ds_factory_SetStagingBufferSize( struct ds_factory *f, UINT32 size )
{
    TRACE( "(size=%#x)\n", size );
    f->staging_size = size;
    return S_OK;
}

static HRESULT WINAPI ds_factory_GetStats( struct ds_factory *f, void *stats )
{
    if (stats) memset( stats, 0, 64 );
    return S_OK;
}

static const void * const ds_factory_vtbl[] =
{
    ds_factory_QI,                   /* +0x00 */
    ds_factory_AddRef,               /* +0x08 */
    ds_factory_Release,              /* +0x10 */
    ds_factory_CreateQueue,          /* +0x18 */
    ds_factory_OpenFile,             /* +0x20 */
    ds_factory_CreateStatusArray,    /* +0x28 */
    ds_factory_SetDebugFlags,        /* +0x30 */
    ds_factory_GetErrorEvent,        /* +0x38 */
    ds_factory_SetStagingBufferSize, /* +0x40 */
    ds_factory_GetStats,             /* +0x48 */
};

static struct ds_factory g_ds_factory = { ds_factory_vtbl, 1, 0x02000000, 0, NULL };
static BYTE *g_control_page;

HRESULT WINAPI DStorageGetFactory( REFIID riid, void **ppv )
{
    TRACE( "(%s, %p)\n", debugstr_guid(riid), ppv );
    if (!ppv) return E_POINTER;
    InterlockedIncrement( &g_ds_factory.ref );
    *ppv = &g_ds_factory;
    return S_OK;
}

void * WINAPI DStorageGetMappedControlPage(void)
{
    if (!g_control_page)
        g_control_page = VirtualAlloc( NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE );
    return g_control_page;
}

HRESULT WINAPI XCloudQueryFeatureBits( uint64_t *bits ) { if (bits) *bits = 0; return S_OK; }
HRESULT WINAPI XCloudSetFeatureBits( uint64_t bits ) { return S_OK; }
HRESULT WINAPI XCrdBuildPath( const WCHAR *a, const WCHAR *b, WCHAR *out, DWORD len ) { return E_NOTIMPL; }
HRESULT WINAPI XCrdCloseAdapter( HANDLE h ) { return S_OK; }
HRESULT WINAPI XCrdIsCorrupt( HANDLE h, BOOL *corrupt ) { if (corrupt) *corrupt = FALSE; return S_OK; }
HRESULT WINAPI XCrdMount( const WCHAR *path, void *opts, HANDLE *out ) { if (out) *out = (HANDLE)1; return S_OK; }
HRESULT WINAPI XCrdOpenAdapter( HANDLE *out ) { if (out) *out = (HANDLE)1; return S_OK; }
HRESULT WINAPI XCrdQueryXvdInformation( const WCHAR *path, void *info, DWORD size ) { if (info && size) memset( info, 0, size ); return S_OK; }
HRESULT WINAPI XCrdUnmount( HANDLE h ) { return S_OK; }

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
