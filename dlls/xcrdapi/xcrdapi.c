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
#include "winternl.h"
#include "winerror.h"
#include "guiddef.h"
#include "zlib.h"
#include "wine/debug.h"
#include "wine/list.h"
#include "wine/gameos_memory.h"
#include "bcpack.h"

WINE_DEFAULT_DEBUG_CHANNEL(xcrdapi);

typedef void *(WINAPI *PFN_XMEM_VALLOC)( void *base, SIZE_T size, DWORD alloc_type, ULONGLONG xmem_flags, DWORD protect );
typedef void *(WINAPI *PFN_XMEM_MAP_PHYS)( void *addr, ULONG_PTR num_pages, ULONG_PTR *page_array );

static PFN_XMEM_VALLOC   pfn_xmem_valloc;
static PFN_XMEM_MAP_PHYS pfn_xmem_map_phys;
static LONG              g_xmem_resolved;

static bool resolve_xmem_phys( void )
{
    if (InterlockedCompareExchange( &g_xmem_resolved, 1, 0 ) == 0)
    {
        HMODULE hm = GetModuleHandleW( L"xmem.dll" );
        if (!hm) hm = LoadLibraryW( L"xmem.dll" );
        if (hm)
        {
            pfn_xmem_valloc   = (PFN_XMEM_VALLOC)GetProcAddress( hm, "XMemVirtualAlloc" );
            pfn_xmem_map_phys = (PFN_XMEM_MAP_PHYS)GetProcAddress( hm, "XMemMapPhysicalPages" );
        }
        InterlockedExchange( &g_xmem_resolved, 2 );
    }
    else
    {
        while (InterlockedCompareExchange( &g_xmem_resolved, 2, 2 ) != 2)
            SwitchToThread();
    }
    return pfn_xmem_valloc != NULL && pfn_xmem_map_phys != NULL;
}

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

#define DS_NUM_WORKERS       4u
#define DS_PHYS_WIN_PAGES    512u /* 32 MiB reusable physical mapping window per worker */
#define DS_PHYS_PAGE_SIZE    65536u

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
    UINT16                  dst_page_off;
    UINT32                  dst_size;
    UINT32                  intermediate_size;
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
    UINT32                   pending_count;
    UINT32                   in_flight_reads;
    LONG                     queued_count;
    HANDLE                   workers[DS_NUM_WORKERS];
    HANDLE                   error_event;
    BOOL                     barrier_active;
    BOOL                     closing;
    HRESULT                  batch_hr;
};

struct ds_worker_ctx
{
    void  *phys_win;
    SIZE_T phys_win_pages;
    BYTE  *src_scratch;
    SIZE_T src_scratch_cap;
    BYTE  *mid_scratch;
    SIZE_T mid_scratch_cap;
    BYTE  *dst_scratch;
    SIZE_T dst_scratch_cap;
    HANDLE io_event;
    z_stream inflate_stream;
};

static BYTE *ensure_scratch( BYTE **buf, SIZE_T *cap, SIZE_T need )
{
    BYTE *p;
    SIZE_T new_cap;
    if (!need) need = 1;
    if (*buf && *cap >= need) return *buf;
    new_cap = need;
    if (new_cap < 65536u) new_cap = 65536u;
    if (*buf) HeapFree( GetProcessHeap(), 0, *buf );
    p = HeapAlloc( GetProcessHeap(), 0, new_cap );
    *buf = p;
    *cap = p ? new_cap : 0;
    return p;
}

static int ds_inflate_stream( z_stream *stream, int window_bits, const BYTE *src, UINT32 src_len,
        BYTE *dst, UINT32 dst_cap, UINT32 *out_written )
{
    int status;

    if (stream->state) status = inflateReset2( stream, window_bits );
    else
    {
        stream->zalloc = ds_zalloc;
        stream->zfree = ds_zfree;
        status = inflateInit2( stream, window_bits );
    }
    if (status != Z_OK) return status;

    stream->next_in = (Bytef *)src;
    stream->avail_in = src_len;
    stream->next_out = dst;
    stream->avail_out = dst_cap;
    status = inflate( stream, Z_FINISH );
    if (out_written) *out_written = (UINT32)stream->total_out;
    return status;
}

static bool ds_zlib_inflate( struct ds_worker_ctx *worker, const BYTE *src, UINT32 src_len,
        BYTE *dst, UINT32 dst_cap, UINT32 *out_written )
{
    z_stream *stream = &worker->inflate_stream;
    bool wrapped = src_len >= 2 && (src[0] & 15) == Z_DEFLATED && (src[0] >> 4) + 8 <= MAX_WBITS
            && ((src[0] << 8) | src[1]) % 31 == 0;
    int zr = Z_DATA_ERROR;

    if (wrapped) zr = ds_inflate_stream( stream, MAX_WBITS, src, src_len, dst, dst_cap, out_written );
    if (zr != Z_STREAM_END && zr != Z_OK)
    {
        /* Try raw DEFLATE if the wrapper is absent or fails validation. */
        zr = ds_inflate_stream( stream, -MAX_WBITS, src, src_len, dst, dst_cap, out_written );
    }
    if (zr != Z_STREAM_END && zr != Z_OK)
    {
        WARN( "DirectStorage zlib inflate failed zr=%d (src=%u dst_cap=%u)\n", zr, src_len, dst_cap );
        return false;
    }
    return true;
}

#define DS_MEM_64K_PAGES 0x20000000u

static bool ds_ptr_readable( const void *ptr, SIZE_T len )
{
    const BYTE *cur = (const BYTE *)ptr;
    const BYTE *end = cur + len;
    MEMORY_BASIC_INFORMATION mbi;
    if (!ptr || !len) return false;
    while (cur < end)
    {
        const BYTE *reg_end;
        if (VirtualQuery( cur, &mbi, sizeof(mbi) ) != sizeof(mbi) || !mbi.RegionSize)
            return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return false;
        reg_end = (const BYTE *)mbi.BaseAddress + mbi.RegionSize;
        if (reg_end <= cur) return false;
        cur = reg_end;
    }
    return true;
}

static HRESULT ds_read_file_all( HANDLE fh, UINT64 offset, BYTE *dst, UINT32 len, HANDLE io_event,
        UINT32 *written )
{
    UINT32 done = 0;
    while (done < len)
    {
        OVERLAPPED ov;
        DWORD rd = 0;
        UINT64 cur_off = offset + done;
        memset( &ov, 0, sizeof(ov) );
        ov.Offset = (DWORD)(cur_off & 0xffffffffu);
        ov.OffsetHigh = (DWORD)(cur_off >> 32);
        ov.hEvent = io_event;
        if (io_event) ResetEvent( io_event );
        if (!ReadFile( fh, dst + done, len - done, &rd, &ov ))
        {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING)
            {
                if (!GetOverlappedResult( fh, &ov, &rd, TRUE ))
                {
                    err = GetLastError();
                    if (err == ERROR_HANDLE_EOF) break;
                    WARN( "GetOverlappedResult(off=%#I64x, sz=%u) failed err=%lu\n", cur_off, len - done, err );
                    return HRESULT_FROM_WIN32( err );
                }
            }
            else
            {
                if (err == ERROR_HANDLE_EOF) break;
                WARN( "ReadFile(off=%#I64x, sz=%u) failed err=%lu\n", cur_off, len - done, err );
                return HRESULT_FROM_WIN32( err );
            }
        }
        if (!rd) break;
        done += rd;
    }
    if (written) *written = done;
    return S_OK;
}

static void notify_storage_write( const BYTE *ptr, SIZE_T size, BOOL is_page_dst )
{
    UINT64 args[3] = { (UINT_PTR)ptr, size, is_page_dst ? 1 : 0 };
    NtDirectGraphicsCall( GAMEOS_NOTIFY_STORAGE_WRITE, args, sizeof(args), NULL, 0 );
}

/* The worker owns this bounded list for the entire asynchronous read. The
 * addresses are stable until publication even if the guest remaps its views. */
static void begin_page_write( struct ds_worker_ctx *ctx, struct gameos_storage_write *write,
        const ULONG_PTR *pages, SIZE_T count, const struct ds_queue_item *item, bool raw_memory,
        BYTE **out, bool *scatter )
{
    const UINT32 stride = DS_PHYS_PAGE_SIZE / 4096;
    BYTE *scratch = NULL;
    bool contiguous = true;
    SIZE_T i;

    if (sizeof(void *) != 8 || count > ARRAY_SIZE(write->pages)) return;
    write->offset = item->dst_page_off;
    write->size = item->dst_size;
    for (i = 0; i < count; ++i)
    {
        write->pages[i] = pages[i];
        if (i && pages[i] != pages[i - 1] + stride) contiguous = false;
    }

    /* Settle on the destination before pinning. Large fragmented decodes
     * keep the XMem window instead of retaining a large buffer per worker. */
    if (!contiguous && !raw_memory)
    {
        if (write->size > 1024 * 1024) return;
        if (!(scratch = ensure_scratch( &ctx->dst_scratch, &ctx->dst_scratch_cap, write->size ))) return;
    }
    if (NtDirectGraphicsCall( GAMEOS_BEGIN_STORAGE_WRITE, write, sizeof(*write), NULL, 0 )) return;
    *scatter = !contiguous;
    *out = contiguous ? (BYTE *)(UINT_PTR)write->pages[0] + write->offset : scratch;
}

static void scatter_page_write( const struct gameos_storage_write *write, const BYTE *src )
{
    UINT32 i, offset = write->offset, remaining = write->size;

    for (i = 0; remaining; ++i)
    {
        UINT32 bytes = min( remaining, DS_PHYS_PAGE_SIZE - offset );

        memcpy( (BYTE *)(UINT_PTR)write->pages[i] + offset, src, bytes );
        src += bytes;
        remaining -= bytes;
        offset = 0;
    }
}

static HRESULT execute_read_item( struct ds_queue_item *item, struct ds_worker_ctx *wctx )
{
    static LONG warned_opts = 0;
    bool is_zlib     = !!(item->options & 1u);
    uint8_t bc_mode  = (uint8_t)((item->options >> 1) & 0xfu);
    bool is_page_dst = !!((item->options >> 21) & 1u);
    bool is_mem      = !!((item->options >> 22) & 1u);
    UINT64 known_mask = 1ull | (0xfull << 1) | (1ull << 21) | (1ull << 22);
    const BYTE *src_ptr = NULL;
    UINT32 src_len = item->src_size;
    BYTE *out_ptr = NULL;
    struct gameos_storage_write write;
    UINT32 written = is_zlib || bc_mode ? item->dst_size : min( src_len, item->dst_size );
    void *mapped_win = NULL;
    bool temp_win = false, scatter = false;
    ULONG_PTR stack_pages[64];
    ULONG_PTR *pages_copy = NULL;
    SIZE_T n_pages = 0;
    BYTE *fallback_out = NULL;
    HRESULT hr = S_OK;

    write.cookie = 0;
    if (!item->dst || !item->dst_size)
        return S_OK;

    if ((item->options & ~known_mask) && InterlockedCompareExchange( &warned_opts, 1, 0 ) == 0)
        WARN( "DirectStorage request has unhandled option bits: %#I64x\n", item->options );

    /* Resolve destination: either direct VA or 64 KiB physical page array (bit 21) */
    if (!is_page_dst)
    {
        out_ptr = (BYTE *)item->dst;
    }
    else
    {
        const ULONG_PTR *src_pages = (const ULONG_PTR *)item->dst;
        SIZE_T i;
        bool all_nonzero = true;

        if (!resolve_xmem_phys())
        {
            WARN( "PAGE_DESTINATION requested but xmem physical mapping unavailable!\n" );
            return E_FAIL;
        }
        n_pages = ((SIZE_T)item->dst_page_off + (SIZE_T)item->dst_size + DS_PHYS_PAGE_SIZE - 1u) / DS_PHYS_PAGE_SIZE;
        if (!n_pages) return S_OK;
        if (!ds_ptr_readable( src_pages, n_pages * sizeof(ULONG_PTR) ))
        {
            WARN( "PAGE_DESTINATION page list %p (%Iu pages) unreadable!\n", src_pages, n_pages );
            return E_INVALIDARG;
        }

        pages_copy = (n_pages <= ARRAY_SIZE(stack_pages))
                ? stack_pages
                : HeapAlloc( GetProcessHeap(), 0, n_pages * sizeof(ULONG_PTR) );
        if (!pages_copy) return E_OUTOFMEMORY;

        {
            UINT32 tries;
            for (tries = 0; tries < 25u; ++tries)
            {
                all_nonzero = true;
                for (i = 0; i < n_pages; ++i)
                {
                    pages_copy[i] = ((const volatile ULONG_PTR *)src_pages)[i];
                    if (pages_copy[i] == 0) all_nonzero = false;
                }
                if (all_nonzero) break;
                Sleep( 2 );
            }
        }

        if (all_nonzero)
            begin_page_write( wctx, &write, pages_copy, n_pages, item, is_mem && !is_zlib && !bc_mode,
                    &out_ptr, &scatter );
        if (all_nonzero && !write.cookie)
        {
            if (n_pages <= DS_PHYS_WIN_PAGES)
            {
                if (!wctx->phys_win)
                {
                    wctx->phys_win = pfn_xmem_valloc( NULL, (SIZE_T)DS_PHYS_WIN_PAGES * DS_PHYS_PAGE_SIZE,
                            MEM_RESERVE | MEM_PHYSICAL | DS_MEM_64K_PAGES, 0, PAGE_READWRITE );
                    if (wctx->phys_win) wctx->phys_win_pages = DS_PHYS_WIN_PAGES;
                }
                mapped_win = wctx->phys_win;
            }
            else
            {
                mapped_win = pfn_xmem_valloc( NULL, n_pages * DS_PHYS_PAGE_SIZE,
                        MEM_RESERVE | MEM_PHYSICAL | DS_MEM_64K_PAGES, 0, PAGE_READWRITE );
                temp_win = (mapped_win != NULL);
            }

            if (mapped_win && pfn_xmem_map_phys( mapped_win, n_pages, pages_copy ))
            {
                out_ptr = (BYTE *)mapped_win + item->dst_page_off;
            }
            else
            {
                if (temp_win && mapped_win) VirtualFree( mapped_win, 0, MEM_RELEASE );
                mapped_win = NULL;
                temp_win = false;
                all_nonzero = false;
            }
        }

        if (!out_ptr && !write.cookie)
        {
            fallback_out = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, item->dst_size );
            if (!fallback_out)
            {
                if (pages_copy != stack_pages) HeapFree( GetProcessHeap(), 0, pages_copy );
                return E_OUTOFMEMORY;
            }
            out_ptr = fallback_out;
        }
    }

    /* Read source (memory or file) */
    if (is_mem)
    {
        src_ptr = (const BYTE *)item->src_mem;
        if (!src_ptr) hr = E_INVALIDARG;
    }
    else
    {
        if (!item->file || item->file->handle == INVALID_HANDLE_VALUE)
        {
            hr = E_HANDLE;
        }
        else if (!is_zlib && !bc_mode)
        {
            UINT32 rd_len = src_len < item->dst_size ? src_len : item->dst_size;
            hr = ds_read_file_all( item->file->handle, item->offset, out_ptr, rd_len, wctx->io_event, &written );
            src_ptr = out_ptr;
        }
        else
        {
            BYTE *sbuf = ensure_scratch( &wctx->src_scratch, &wctx->src_scratch_cap, src_len );
            if (!sbuf) hr = E_OUTOFMEMORY;
            else
            {
                hr = ds_read_file_all( item->file->handle, item->offset, sbuf, src_len, wctx->io_event, NULL );
                src_ptr = sbuf;
            }
        }
    }

    /* Decompress / copy payload into out_ptr */
    if (SUCCEEDED(hr))
    {
        if (is_zlib && bc_mode)
        {
            UINT32 mid_cap = item->intermediate_size ? item->intermediate_size : item->dst_size;
            UINT32 mid_written = 0;
            BYTE *mid_buf;
            if (mid_cap < item->src_size) mid_cap = item->dst_size > item->src_size ? item->dst_size : item->src_size;
            mid_buf = ensure_scratch( &wctx->mid_scratch, &wctx->mid_scratch_cap, mid_cap );
            if (!mid_buf)
                hr = E_OUTOFMEMORY;
            else if (!ds_zlib_inflate( wctx, src_ptr, src_len, mid_buf, mid_cap, &mid_written ))
                hr = HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
            else if (!bcpack_decode( bc_mode, mid_buf, mid_written, out_ptr, item->dst_size ))
            {
                WARN( "DirectStorage Zlib+BCPack(BC%u) decode failed (mid=%u dst=%u)\n",
                      bc_mode, mid_written, item->dst_size );
                hr = HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
            }
        }
        else if (bc_mode)
        {
            if (!bcpack_decode( bc_mode, src_ptr, src_len, out_ptr, item->dst_size ))
            {
                WARN( "DirectStorage BCPack(BC%u) decode failed (src=%u dst=%u)\n",
                      bc_mode, src_len, item->dst_size );
                hr = HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
            }
        }
        else if (is_zlib)
        {
            if (!ds_zlib_inflate( wctx, src_ptr, src_len, out_ptr, item->dst_size, &written ))
                hr = HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
        }
        else if (is_mem && out_ptr)
        {
            UINT32 copy_sz = src_len < item->dst_size ? src_len : item->dst_size;
            memcpy( out_ptr, src_ptr, copy_sz );
        }
    }

    if (write.cookie)
    {
        /* Failed in-place reads may already have modified the destination.
         * Never publish unwritten bytes from a previous scratch use. */
        if (SUCCEEDED(hr)) write.size = written;
        else if (scatter) write.size = 0;
        /* Uncompressed memory is already a contiguous source. */
        if (scatter) scatter_page_write( &write, out_ptr ? out_ptr : src_ptr );
        if (NtDirectGraphicsCall( GAMEOS_END_STORAGE_WRITE, &write, sizeof(write), NULL, 0 ) && SUCCEEDED(hr))
            hr = E_FAIL;
    }
    else if (!fallback_out)
        notify_storage_write( out_ptr, !is_zlib && !bc_mode ? min( src_len, item->dst_size ) : item->dst_size, is_page_dst );

    /* Unmap or scatter-copy physical pages */
    if (is_page_dst)
    {
        if (mapped_win)
        {
            pfn_xmem_map_phys( mapped_win, n_pages, NULL );
            if (temp_win) VirtualFree( mapped_win, 0, MEM_RELEASE );
        }
        else if (fallback_out && SUCCEEDED(hr) && pages_copy)
        {
            void *one_page = wctx->phys_win;
            if (!one_page)
            {
                wctx->phys_win = pfn_xmem_valloc( NULL, (SIZE_T)DS_PHYS_WIN_PAGES * DS_PHYS_PAGE_SIZE,
                        MEM_RESERVE | MEM_PHYSICAL | DS_MEM_64K_PAGES, 0, PAGE_READWRITE );
                if (wctx->phys_win) wctx->phys_win_pages = DS_PHYS_WIN_PAGES;
                one_page = wctx->phys_win;
            }
            if (one_page)
            {
                SIZE_T i, rem = item->dst_size, src_off = 0, pg_off = item->dst_page_off;
                for (i = 0; i < n_pages && rem > 0; ++i)
                {
                    SIZE_T chunk = DS_PHYS_PAGE_SIZE - pg_off;
                    if (chunk > rem) chunk = rem;
                    if (pages_copy[i] && pfn_xmem_map_phys( one_page, 1, &pages_copy[i] ))
                    {
                        memcpy( (BYTE *)one_page + pg_off, fallback_out + src_off, chunk );
                        notify_storage_write( (BYTE *)one_page + pg_off, chunk, TRUE );
                        pfn_xmem_map_phys( one_page, 1, NULL );
                    }
                    src_off += chunk;
                    rem -= chunk;
                    pg_off = 0;
                }
            }
        }
        if (fallback_out) HeapFree( GetProcessHeap(), 0, fallback_out );
        if (pages_copy && pages_copy != stack_pages) HeapFree( GetProcessHeap(), 0, pages_copy );
    }

    return hr;
}

static DWORD WINAPI ds_queue_worker( void *param )
{
    struct ds_queue *q = param;
    struct ds_worker_ctx wctx;
    memset( &wctx, 0, sizeof(wctx) );
    wctx.io_event = CreateEventW( NULL, TRUE, FALSE, NULL );

    for (;;)
    {
        struct ds_queue_item *item = NULL;
        bool is_read = false;
        HRESULT barrier_hr = S_OK;

        EnterCriticalSection( &q->cs );
        for (;;)
        {
            if (q->barrier_active)
            {
                SleepConditionVariableCS( &q->cv, &q->cs, 50 );
                continue;
            }
            if (list_empty( &q->submitted ))
            {
                if (q->closing) break;
                SleepConditionVariableCS( &q->cv, &q->cs, 50 );
                continue;
            }
            item = LIST_ENTRY( list_head( &q->submitted ), struct ds_queue_item, entry );
            if (item->kind == DS_ITEM_READ)
            {
                list_remove( &item->entry );
                q->in_flight_reads++;
                InterlockedDecrement( &q->queued_count );
                is_read = true;
                break;
            }
            /* Barrier item (Status / Signal / Event): wait for all preceding reads to finish */
            if (q->in_flight_reads > 0)
            {
                item = NULL;
                SleepConditionVariableCS( &q->cv, &q->cs, 50 );
                continue;
            }
            list_remove( &item->entry );
            InterlockedDecrement( &q->queued_count );
            q->barrier_active = TRUE;
            barrier_hr = q->batch_hr;
            if (item->kind == DS_ITEM_STATUS) q->batch_hr = S_OK;
            is_read = false;
            break;
        }
        LeaveCriticalSection( &q->cs );

        if (!item) break;

        if (is_read)
        {
            HRESULT hr = execute_read_item( item, &wctx );
            if (item->file) ds_file_Release( item->file );
            HeapFree( GetProcessHeap(), 0, item );

            EnterCriticalSection( &q->cs );
            if (FAILED(hr) && SUCCEEDED(q->batch_hr)) q->batch_hr = hr;
            q->in_flight_reads--;
            if (q->in_flight_reads == 0)
                WakeAllConditionVariable( &q->cv );
            LeaveCriticalSection( &q->cs );
        }
        else
        {
            if (item->kind == DS_ITEM_STATUS && item->status_arr)
            {
                if (item->status_idx < item->status_arr->capacity)
                {
                    item->status_arr->results[item->status_idx] = barrier_hr;
                    InterlockedExchange( &item->status_arr->completed[item->status_idx], 1 );
                }
                ds_status_Release( item->status_arr );
            }
            else if (item->kind == DS_ITEM_SIGNAL && item->fence)
            {
                /* ID3D12Fence::Signal is slot 10 (+0x50) and Release is slot 2 (+0x10) */
                void *const *vt = *(void *const *const *)item->fence;
                if (vt && vt[10])
                    ((HRESULT (WINAPI *)(void *, UINT64))vt[10])( item->fence, item->fence_val );
                if (vt && vt[2])
                    ((ULONG (WINAPI *)(void *))vt[2])( item->fence );
            }
            else if (item->kind == DS_ITEM_EVENT && item->event)
            {
                SetEvent( item->event );
            }
            HeapFree( GetProcessHeap(), 0, item );

            EnterCriticalSection( &q->cs );
            q->barrier_active = FALSE;
            WakeAllConditionVariable( &q->cv );
            LeaveCriticalSection( &q->cs );
        }
    }

    if (wctx.io_event) CloseHandle( wctx.io_event );
    if (wctx.phys_win) VirtualFree( wctx.phys_win, 0, MEM_RELEASE );
    if (wctx.src_scratch) HeapFree( GetProcessHeap(), 0, wctx.src_scratch );
    if (wctx.mid_scratch) HeapFree( GetProcessHeap(), 0, wctx.mid_scratch );
    if (wctx.dst_scratch) HeapFree( GetProcessHeap(), 0, wctx.dst_scratch );
    if (wctx.inflate_stream.state) inflateEnd( &wctx.inflate_stream );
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
    UINT32 i;
    EnterCriticalSection( &q->cs );
    q->closing = TRUE;
    WakeAllConditionVariable( &q->cv );
    LeaveCriticalSection( &q->cs );
    for (i = 0; i < DS_NUM_WORKERS; ++i)
    {
        if (q->workers[i])
        {
            WaitForSingleObject( q->workers[i], 2000 );
            CloseHandle( q->workers[i] );
            q->workers[i] = NULL;
        }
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
    item->dst_page_off = req->DestinationPageOffset;
    item->dst_size = req->DestinationSize;
    item->src_size = req->SourceSize;
    item->intermediate_size = req->IntermediateSize;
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
    TRACE( "(opt=%#I64x, file=%p, off=%#I64x, src_sz=%u, dst=%p, pg_off=%u, dst_sz=%u, mid_sz=%u, name=%s)\n",
           item->options, item->file, item->offset, item->src_size, item->dst, item->dst_page_off,
           item->dst_size, item->intermediate_size, req->Name ? debugstr_a(req->Name) : "NULL" );

    EnterCriticalSection( &q->cs );
    list_add_tail( &q->pending, &item->entry );
    q->pending_count++;
    InterlockedIncrement( &q->queued_count );
    if (!(q->desc.Options & 1u)) /* AutoSubmit enabled unless bit 0 set */
    {
        UINT32 cap = q->desc.Capacity ? q->desc.Capacity : 0x800u;
        if (q->pending_count >= (cap / 2u))
        {
            list_move_tail( &q->submitted, &q->pending );
            q->pending_count = 0;
            WakeAllConditionVariable( &q->cv );
        }
    }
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
    {
        void *const *vt = *(void *const *const *)fence;
        if (vt && vt[1])
            ((ULONG (WINAPI *)(void *))vt[1])( fence );
    }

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
    q->pending_count = 0;
    WakeAllConditionVariable( &q->cv );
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
    UINT32 i;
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
    for (i = 0; i < DS_NUM_WORKERS; ++i)
        q->workers[i] = CreateThread( NULL, 0, ds_queue_worker, q, 0, NULL );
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
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL );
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
