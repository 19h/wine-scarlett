/*
 * Xbox Storage / DirectStorage API (xcrdapi.dll)
 * Matches official Scarlett GDKX dstorage_xs.h ABI (IDStorageFactoryX2,
 * IDStorageQueueX2, IDStorageFileX, IDStorageStatusArrayX).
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
#include "zlib.h"
#include "wine/debug.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(xcrdapi);

/* Z_SOLO custom allocators for Wine's in-tree libs/zlib */
static voidpf ds_zalloc( voidpf opaque, uInt items, uInt size )
{
    return HeapAlloc( GetProcessHeap(), 0, (SIZE_T)items * size );
}

static void ds_zfree( voidpf opaque, voidpf addr )
{
    if (addr) HeapFree( GetProcessHeap(), 0, addr );
}

/* Official Scarlett dstorage_xs.h structures (#pragma pack(push, 16)) */
#pragma pack(push, 16)
typedef struct DSTORAGE_QUEUE_DESC_XS
{
    UINT64      SourceType;
    UINT16      Capacity;
    INT8        Priority;
    const CHAR *Name;
} DSTORAGE_QUEUE_DESC_XS;

typedef struct DSTORAGE_QUEUE_DESC1_XS
{
    UINT64      SourceType;
    UINT16      Capacity;
    INT8        Priority;
    const CHAR *Name;
    UINT64      Options;
} DSTORAGE_QUEUE_DESC1_XS;

typedef struct DSTORAGE_QUEUE_INFO_XS
{
    DSTORAGE_QUEUE_DESC_XS Desc;
    UINT16                 EmptySlotCount;
    UINT16                 RequestCountUntilAutoSubmit;
} DSTORAGE_QUEUE_INFO_XS;

typedef struct DSTORAGE_QUEUE_INFO1_XS
{
    DSTORAGE_QUEUE_DESC1_XS Desc;
    UINT16                  EmptySlotCount;
    UINT16                  RequestCountUntilAutoSubmit;
} DSTORAGE_QUEUE_INFO1_XS;

struct ds_file;

typedef struct DSTORAGE_REQUEST_XS
{
    UINT64 Options; /* bit0=ZlibDecompress, [4:1]=BcpackMode, [20:5]=SwizzleMode, bit21=DstPhys, bit22=SourceType(0=File,1=Mem), bit23=SrcPhys */
    union {
        void *Destination;
        struct {
            ULONG_PTR *DestinationPageArray;
            UINT16     DestinationPageOffset;
        };
    };
    UINT32 DestinationSize;
    union {
        struct {
            struct ds_file *File;
            UINT64          FileOffset;
        };
        void *Source;
        struct {
            ULONG_PTR *SourcePageArray;
            UINT16     SourcePageOffset;
        };
    };
    UINT32      SourceSize;
    UINT32      IntermediateSize;
    UINT64      CancellationTag;
    const CHAR *Name;
} DSTORAGE_REQUEST_XS;
#pragma pack(pop)

/* ------------------------------------------------------------------
 * IDStorageFileX (5 slots: QI, AddRef, Release, Close, GetHandle)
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

static HANDLE WINAPI ds_file_GetHandle( struct ds_file *f )
{
    HANDLE dup = INVALID_HANDLE_VALUE;
    if (f->handle == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    if (!DuplicateHandle( GetCurrentProcess(), f->handle, GetCurrentProcess(),
                          &dup, GENERIC_READ, FALSE, 0 ))
        return INVALID_HANDLE_VALUE;
    return dup;
}

static const void * const ds_file_vtbl[] =
{
    ds_file_QI,
    ds_file_AddRef,
    ds_file_Release,
    ds_file_Close,
    ds_file_GetHandle,
};

/* ------------------------------------------------------------------
 * IDStorageStatusArrayX (5 slots: QI, AddRef, Release, IsComplete, GetHResult)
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
    if (!InterlockedCompareExchange( &s->completed[index], 0, 0 ))
        return E_PENDING;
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
 * IDStorageQueueX2 (14 slots, worker-thread-backed async file/mem reader)
 * ------------------------------------------------------------------ */

enum ds_item_kind { DS_ITEM_READ = 1, DS_ITEM_STATUS = 2, DS_ITEM_SIGNAL = 3, DS_ITEM_EVENT = 4 };

struct ds_queue_item
{
    struct list             entry;
    enum ds_item_kind       kind;
    UINT64                  options;
    struct ds_file         *file;
    UINT64                  offset;
    void                   *src_mem;
    UINT32                  src_size;
    void                   *dst;
    UINT32                  dst_size;
    UINT64                  cancel_tag;
    struct ds_status_array *status_arr;
    UINT32                  status_idx;
    void                   *fence;
    UINT64                  fence_val;
    HANDLE                  event;
};

struct ds_queue
{
    const void              *lpVtbl;
    LONG                     ref;
    DSTORAGE_QUEUE_DESC1_XS  desc;
    CRITICAL_SECTION         cs;
    CONDITION_VARIABLE       cv;
    struct list              pending;
    struct list              submitted;
    LONG                     queued_count;
    HANDLE                   worker;
    HANDLE                   error_event;
    BOOL                     closing;
    HRESULT                  batch_hr;
};

static HRESULT execute_read_item( struct ds_queue_item *item )
{
    bool is_mem = !!((item->options >> 22) & 1u);
    bool is_zlib = !!(item->options & 1u);
    BYTE *tmp_buf = NULL;
    const BYTE *src_ptr = NULL;
    UINT32 src_len = item->src_size;
    HRESULT hr = S_OK;

    if (!item->dst || !item->dst_size)
        return S_OK;

    if (is_mem)
    {
        src_ptr = (const BYTE *)item->src_mem;
        if (!src_ptr) return E_INVALIDARG;
    }
    else
    {
        OVERLAPPED ov;
        DWORD rd = 0;
        BYTE *read_dst;
        if (!item->file || item->file->handle == INVALID_HANDLE_VALUE)
            return E_HANDLE;

        if (is_zlib)
        {
            tmp_buf = HeapAlloc( GetProcessHeap(), 0, src_len ? src_len : 1 );
            if (!tmp_buf) return E_OUTOFMEMORY;
            read_dst = tmp_buf;
        }
        else
        {
            read_dst = (BYTE *)item->dst;
            if (src_len > item->dst_size) src_len = item->dst_size;
        }

        memset( &ov, 0, sizeof(ov) );
        ov.Offset = (DWORD)(item->offset & 0xffffffffu);
        ov.OffsetHigh = (DWORD)(item->offset >> 32);
        if (!ReadFile( item->file->handle, read_dst, src_len, &rd, &ov ))
        {
            DWORD err = GetLastError();
            if (err != ERROR_HANDLE_EOF)
            {
                WARN( "ReadFile(off=%#I64x, sz=%u) failed err=%lu\n", item->offset, src_len, err );
                hr = HRESULT_FROM_WIN32( err );
            }
        }
        src_ptr = read_dst;
    }

    if (SUCCEEDED(hr))
    {
        if (is_zlib)
        {
            z_stream zs;
            int zr;
            memset( &zs, 0, sizeof(zs) );
            zs.zalloc = ds_zalloc;
            zs.zfree  = ds_zfree;
            zs.next_in = (Bytef *)src_ptr;
            zs.avail_in = src_len;
            zs.next_out = (Bytef *)item->dst;
            zs.avail_out = item->dst_size;
            zr = inflateInit( &zs );
            if (zr == Z_OK)
            {
                zr = inflate( &zs, Z_FINISH );
                inflateEnd( &zs );
            }
            if (zr != Z_STREAM_END && zr != Z_OK)
            {
                /* Retry raw deflate if RFC 1950 header absent */
                memset( &zs, 0, sizeof(zs) );
                zs.zalloc = ds_zalloc;
                zs.zfree  = ds_zfree;
                zs.next_in = (Bytef *)src_ptr;
                zs.avail_in = src_len;
                zs.next_out = (Bytef *)item->dst;
                zs.avail_out = item->dst_size;
                zr = inflateInit2( &zs, -MAX_WBITS );
                if (zr == Z_OK)
                {
                    zr = inflate( &zs, Z_FINISH );
                    inflateEnd( &zs );
                }
            }
            if (zr != Z_STREAM_END && zr != Z_OK)
                WARN( "DirectStorage zlib inflate failed zr=%d (src=%u dst=%u)\n", zr, src_len, item->dst_size );
        }
        else if (is_mem)
        {
            UINT32 copy_sz = src_len < item->dst_size ? src_len : item->dst_size;
            memcpy( item->dst, src_ptr, copy_sz );
        }
    }

    if (tmp_buf) HeapFree( GetProcessHeap(), 0, tmp_buf );
    return hr;
}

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
            InterlockedDecrement( &q->queued_count );
        }
        else if (q->closing)
        {
            LeaveCriticalSection( &q->cs );
            break;
        }
        LeaveCriticalSection( &q->cs );

        if (!item) continue;
        if (item->kind == DS_ITEM_READ)
        {
            HRESULT hr = execute_read_item( item );
            if (FAILED(hr) && SUCCEEDED(q->batch_hr)) q->batch_hr = hr;
            if (item->file) ds_file_Release( item->file );
        }
        else if (item->kind == DS_ITEM_STATUS && item->status_arr)
        {
            if (item->status_idx < item->status_arr->capacity)
            {
                item->status_arr->results[item->status_idx] = q->batch_hr;
                InterlockedExchange( &item->status_arr->completed[item->status_idx], 1 );
            }
            q->batch_hr = S_OK;
            ds_status_Release( item->status_arr );
        }
        else if (item->kind == DS_ITEM_SIGNAL && item->fence)
        {
            /* ID3D12Fence::Signal is slot 10 (+0x50) on both PC and Scarlett ID3D12Fence! */
            void *const *vt = *(void *const *const *)item->fence;
            if (vt && vt[10])
                ((HRESULT (WINAPI *)(void *, UINT64))vt[10])( item->fence, item->fence_val );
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

static void WINAPI ds_queue_EnqueueRequest( struct ds_queue *q, const DSTORAGE_REQUEST_XS *req )
{
    struct ds_queue_item *item;
    bool is_mem;
    if (!req) return;
    item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
    if (!item) return;

    is_mem = !!((req->Options >> 22) & 1u);
    item->kind = DS_ITEM_READ;
    item->options = req->Options;
    item->dst = req->Destination;
    item->dst_size = req->DestinationSize;
    item->src_size = req->SourceSize;
    item->cancel_tag = req->CancellationTag;
    if (is_mem)
    {
        item->src_mem = req->Source;
    }
    else
    {
        item->file = req->File;
        if (item->file) ds_file_AddRef( item->file );
        item->offset = req->FileOffset;
    }
    TRACE( "(opt=%#I64x, file=%p, off=%#I64x, src_sz=%u, dst=%p, dst_sz=%u, name=%s)\n",
           item->options, item->file, item->offset, item->src_size, item->dst, item->dst_size,
           req->Name ? debugstr_a(req->Name) : "NULL" );

    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    InterlockedIncrement( &q->queued_count );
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
    InterlockedIncrement( &q->queued_count );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_EnqueueSignal( struct ds_queue *q, void *fence, UINT64 value )
{
    struct ds_queue_item *item;
    TRACE( "(fence=%p, value=%#I64x)\n", fence, value );
    if (!fence) return;
    item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
    if (!item) return;
    item->kind = DS_ITEM_SIGNAL;
    item->fence = fence;
    item->fence_val = value;

    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    InterlockedIncrement( &q->queued_count );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_EnqueueSetEvent( struct ds_queue *q, HANDLE ev )
{
    struct ds_queue_item *item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
    if (!item) return;
    item->kind = DS_ITEM_EVENT;
    item->event = ev;
    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    InterlockedIncrement( &q->queued_count );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_Submit( struct ds_queue *q )
{
    EnterCriticalSection( &q->cs );
    list_move_tail( &q->submitted, &q->pending );
    WakeConditionVariable( &q->cv );
    LeaveCriticalSection( &q->cs );
}

static void WINAPI ds_queue_CancelRequestsWithTag( struct ds_queue *q, UINT64 mask, UINT64 val ) {}

static HANDLE WINAPI ds_queue_GetErrorEvent( struct ds_queue *q )
{
    return q->error_event;
}

static void WINAPI ds_queue_RetrieveErrorRecord( struct ds_queue *q, void *record )
{
    if (record) memset( record, 0, 640 );
}

static void WINAPI ds_queue_Query( struct ds_queue *q, DSTORAGE_QUEUE_INFO_XS *info )
{
    if (!info) return;
    memset( info, 0, sizeof(*info) );
    info->Desc.SourceType = q->desc.SourceType;
    info->Desc.Capacity   = q->desc.Capacity ? q->desc.Capacity : 0x800;
    info->Desc.Priority   = q->desc.Priority;
    info->Desc.Name       = q->desc.Name;
    {
        LONG used = InterlockedCompareExchange( &q->queued_count, 0, 0 );
        UINT32 cap = info->Desc.Capacity > 1 ? (UINT32)(info->Desc.Capacity - 1) : 1;
        info->EmptySlotCount = (used < (LONG)cap) ? (UINT16)(cap - used) : 1;
        info->RequestCountUntilAutoSubmit = (UINT16)(cap / 2);
    }
}

static void WINAPI ds_queue_Query1( struct ds_queue *q, DSTORAGE_QUEUE_INFO1_XS *info )
{
    if (!info) return;
    memset( info, 0, sizeof(*info) );
    info->Desc = q->desc;
    if (!info->Desc.Capacity) info->Desc.Capacity = 0x800;
    {
        LONG used = InterlockedCompareExchange( &q->queued_count, 0, 0 );
        UINT32 cap = info->Desc.Capacity > 1 ? (UINT32)(info->Desc.Capacity - 1) : 1;
        info->EmptySlotCount = (used < (LONG)cap) ? (UINT16)(cap - used) : 1;
        info->RequestCountUntilAutoSubmit = (UINT16)(cap / 2);
    }
}

static const void * const ds_queue_vtbl[14] =
{
    ds_queue_QI,                   /* [0]  +0x00 */
    ds_queue_AddRef,               /* [1]  +0x08 */
    ds_queue_Release,              /* [2]  +0x10 */
    ds_queue_EnqueueRequest,       /* [3]  +0x18 */
    ds_queue_EnqueueStatus,        /* [4]  +0x20 */
    ds_queue_EnqueueSignal,        /* [5]  +0x28 */
    ds_queue_Submit,               /* [6]  +0x30 */
    ds_queue_CancelRequestsWithTag,/* [7]  +0x38 */
    ds_queue_Close,                /* [8]  +0x40 */
    ds_queue_GetErrorEvent,        /* [9]  +0x48 */
    ds_queue_RetrieveErrorRecord,  /* [10] +0x50 */
    ds_queue_Query,                /* [11] +0x58 */
    ds_queue_EnqueueSetEvent,      /* [12] +0x60 (IDStorageQueueX1) */
    ds_queue_Query1,               /* [13] +0x68 (IDStorageQueueX2) */
};

/* ------------------------------------------------------------------
 * IDStorageFactoryX2 (exact 11-slot official dstorage_xs.h vtable!)
 * ------------------------------------------------------------------ */

struct ds_factory
{
    const void *lpVtbl;
    LONG        ref;
    UINT32      staging_size;
    UINT32      debug_flags;
    UINT64      cpu_affinity;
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

static HRESULT create_queue_common( const DSTORAGE_QUEUE_DESC1_XS *desc1, REFIID riid, void **out )
{
    struct ds_queue *q;
    if (!out) return E_POINTER;
    q = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*q) );
    if (!q) return E_OUTOFMEMORY;
    q->lpVtbl = ds_queue_vtbl;
    q->ref = 1;
    if (desc1) q->desc = *desc1;
    if (!q->desc.Capacity) q->desc.Capacity = 0x800;
    q->batch_hr = S_OK;
    InitializeCriticalSection( &q->cs );
    InitializeConditionVariable( &q->cv );
    list_init( &q->pending );
    list_init( &q->submitted );
    q->error_event = CreateEventW( NULL, TRUE, FALSE, NULL );
    q->worker = CreateThread( NULL, 0, ds_queue_worker, q, 0, NULL );
    *out = q;
    return S_OK;
}

static HRESULT WINAPI ds_factory_CreateQueue( struct ds_factory *f, const DSTORAGE_QUEUE_DESC_XS *desc,
                                              REFIID riid, void **out )
{
    DSTORAGE_QUEUE_DESC1_XS d1;
    TRACE( "(desc=%p, riid=%s, out=%p)\n", desc, debugstr_guid(riid), out );
    memset( &d1, 0, sizeof(d1) );
    if (desc)
    {
        d1.SourceType = desc->SourceType;
        d1.Capacity   = desc->Capacity;
        d1.Priority   = desc->Priority;
        d1.Name       = desc->Name;
    }
    return create_queue_common( &d1, riid, out );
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

static HRESULT WINAPI ds_factory_SetCpuAffinity( struct ds_factory *f, UINT64 affinity )
{
    TRACE( "(affinity=%#I64x)\n", affinity );
    f->cpu_affinity = affinity;
    return S_OK;
}

static void WINAPI ds_factory_SetDebugFlags( struct ds_factory *f, UINT32 flags )
{
    TRACE( "(flags=%#x)\n", flags );
    f->debug_flags = flags;
}

static HRESULT WINAPI ds_factory_SetStagingBufferSize( struct ds_factory *f, UINT32 size )
{
    TRACE( "(size=%#x)\n", size );
    f->staging_size = size;
    return S_OK;
}

static void WINAPI ds_factory_GetStats( struct ds_factory *f, void *stats )
{
    if (stats) memset( stats, 0, 256 );
}

static HRESULT WINAPI ds_factory_CreateQueue1( struct ds_factory *f, const DSTORAGE_QUEUE_DESC1_XS *desc,
                                               REFIID riid, void **out )
{
    TRACE( "(desc=%p, cap=%u, prio=%d, name=%s, riid=%s, out=%p)\n",
           desc, desc ? desc->Capacity : 0, desc ? desc->Priority : 0,
           (desc && desc->Name) ? debugstr_a(desc->Name) : "NULL",
           debugstr_guid(riid), out );
    return create_queue_common( desc, riid, out );
}

static const void * const ds_factory_vtbl[11] =
{
    ds_factory_QI,                   /* [0]  +0x00 */
    ds_factory_AddRef,               /* [1]  +0x08 */
    ds_factory_Release,              /* [2]  +0x10 */
    ds_factory_CreateQueue,          /* [3]  +0x18 */
    ds_factory_OpenFile,             /* [4]  +0x20 */
    ds_factory_CreateStatusArray,    /* [5]  +0x28 */
    ds_factory_SetCpuAffinity,       /* [6]  +0x30 */
    ds_factory_SetDebugFlags,        /* [7]  +0x38 */
    ds_factory_SetStagingBufferSize, /* [8]  +0x40 */
    ds_factory_GetStats,             /* [9]  +0x48 (IDStorageFactoryX1) */
    ds_factory_CreateQueue1,         /* [10] +0x50 (IDStorageFactoryX2) */
};

static struct ds_factory g_ds_factory = { ds_factory_vtbl, 1, 0x02000000, 0, 0 };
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
