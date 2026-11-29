/*
 * Xbox Game Runtime XTaskQueue & XAsync engine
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

#include "xgameruntime_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(xgameruntime);

/* ------------------------------------------------------------------
 * XTaskQueue implementation
 * ------------------------------------------------------------------ */

struct xtask_item
{
    struct list        entry;
    XTaskQueueCallback callback;
    void              *context;
    ULONGLONG          due_tick;
};

struct xtask_port
{
    XTaskQueueDispatchMode mode;
    CRITICAL_SECTION       cs;
    CONDITION_VARIABLE     cv;
    struct list            items;
    BOOL                   terminated;
};

struct XTaskQueueObject
{
    LONG              ref;
    struct xtask_port work;
    struct xtask_port completion;
    BOOL              terminated;
};

static CRITICAL_SECTION g_proc_queue_cs;
static CRITICAL_SECTION_DEBUG g_proc_queue_cs_debug =
{
    0, 0, &g_proc_queue_cs,
    { &g_proc_queue_cs_debug.ProcessLocksList, &g_proc_queue_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": g_proc_queue_cs") }
};
static CRITICAL_SECTION g_proc_queue_cs = { &g_proc_queue_cs_debug, -1, 0, 0, 0, 0 };
static XTaskQueueHandle g_process_queue;
static DWORD g_time_sensitive_tls = TLS_OUT_OF_INDEXES;

struct tp_dispatch_ctx
{
    XTaskQueueHandle   queue;
    XTaskQueueCallback callback;
    void              *context;
    uint32_t           delay_ms;
};

static void init_port( struct xtask_port *p, XTaskQueueDispatchMode mode )
{
    p->mode = mode;
    InitializeCriticalSection( &p->cs );
    InitializeConditionVariable( &p->cv );
    list_init( &p->items );
    p->terminated = FALSE;
}

static void destroy_port( struct xtask_port *p )
{
    struct xtask_item *item, *next;
    LIST_FOR_EACH_ENTRY_SAFE( item, next, &p->items, struct xtask_item, entry )
    {
        list_remove( &item->entry );
        HeapFree( GetProcessHeap(), 0, item );
    }
    DeleteCriticalSection( &p->cs );
}

static void task_queue_release( XTaskQueueHandle q )
{
    if (!q) return;
    if (InterlockedDecrement( &q->ref ) == 0)
    {
        destroy_port( &q->work );
        destroy_port( &q->completion );
        HeapFree( GetProcessHeap(), 0, q );
    }
}

static DWORD WINAPI tp_worker_proc( void *param )
{
    struct tp_dispatch_ctx *ctx = param;
    if (ctx->delay_ms) Sleep( ctx->delay_ms );
    if (ctx->callback) ctx->callback( ctx->context, ctx->queue ? ctx->queue->terminated : FALSE );
    task_queue_release( ctx->queue );
    HeapFree( GetProcessHeap(), 0, ctx );
    return 0;
}

static HRESULT queue_create_internal( XTaskQueueDispatchMode work_mode,
                                      XTaskQueueDispatchMode comp_mode,
                                      XTaskQueueHandle *out )
{
    struct XTaskQueueObject *q;
    if (!out) return E_POINTER;
    q = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*q) );
    if (!q) return E_OUTOFMEMORY;
    q->ref = 1;
    init_port( &q->work, work_mode );
    init_port( &q->completion, comp_mode );
    *out = q;
    return S_OK;
}

static XTaskQueueHandle get_or_create_process_queue(void)
{
    EnterCriticalSection( &g_proc_queue_cs );
    if (!g_process_queue)
        queue_create_internal( XTaskQueueDispatchMode_ThreadPool, XTaskQueueDispatchMode_ThreadPool, &g_process_queue );
    if (g_process_queue) InterlockedIncrement( &g_process_queue->ref );
    LeaveCriticalSection( &g_proc_queue_cs );
    return g_process_queue;
}

static HRESULT queue_submit_internal( XTaskQueueHandle q, XTaskQueuePort port_id,
                                      uint32_t delay_ms, void *context, XTaskQueueCallback cb )
{
    struct xtask_port *p;
    BOOL release_q = FALSE;

    if (!cb) return E_INVALIDARG;
    if (!q)
    {
        q = get_or_create_process_queue();
        if (!q) return E_OUTOFMEMORY;
        release_q = TRUE;
    }

    p = (port_id == XTaskQueuePort_Work) ? &q->work : &q->completion;
    if (p->terminated || q->terminated)
    {
        if (release_q) task_queue_release( q );
        return HRESULT_FROM_WIN32( ERROR_CANCELLED );
    }

    if (p->mode == XTaskQueueDispatchMode_Manual)
    {
        struct xtask_item *item = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item) );
        if (!item)
        {
            if (release_q) task_queue_release( q );
            return E_OUTOFMEMORY;
        }
        item->callback = cb;
        item->context = context;
        item->due_tick = GetTickCount64() + delay_ms;
        EnterCriticalSection( &p->cs );
        list_add_tail( &p->items, &item->entry );
        WakeConditionVariable( &p->cv );
        LeaveCriticalSection( &p->cs );
        if (release_q) task_queue_release( q );
        return S_OK;
    }

    if (p->mode == XTaskQueueDispatchMode_Immediate && delay_ms == 0)
    {
        cb( context, FALSE );
        if (release_q) task_queue_release( q );
        return S_OK;
    }

    /* ThreadPool / SerializedThreadPool / Inline / Delayed */
    {
        struct tp_dispatch_ctx *d = HeapAlloc( GetProcessHeap(), 0, sizeof(*d) );
        if (!d)
        {
            if (release_q) task_queue_release( q );
            return E_OUTOFMEMORY;
        }
        InterlockedIncrement( &q->ref );
        d->queue = q;
        d->callback = cb;
        d->context = context;
        d->delay_ms = delay_ms;
        if (!QueueUserWorkItem( tp_worker_proc, d, WT_EXECUTEDEFAULT ))
        {
            task_queue_release( q );
            HeapFree( GetProcessHeap(), 0, d );
            if (release_q) task_queue_release( q );
            return HRESULT_FROM_WIN32( GetLastError() );
        }
    }

    if (release_q) task_queue_release( q );
    return S_OK;
}

static bool queue_dispatch_internal( XTaskQueueHandle q, XTaskQueuePort port_id, uint32_t timeout_ms )
{
    struct xtask_port *p;
    struct xtask_item *item = NULL;
    ULONGLONG now, deadline;

    if (!q) return false;
    p = (port_id == XTaskQueuePort_Work) ? &q->work : &q->completion;
    deadline = (timeout_ms == INFINITE) ? ~0ull : (GetTickCount64() + timeout_ms);

    EnterCriticalSection( &p->cs );
    for (;;)
    {
        struct xtask_item *cur;
        now = GetTickCount64();
        LIST_FOR_EACH_ENTRY( cur, &p->items, struct xtask_item, entry )
        {
            if (cur->due_tick <= now)
            {
                list_remove( &cur->entry );
                item = cur;
                break;
            }
        }
        if (item || p->terminated || timeout_ms == 0 || now >= deadline)
            break;
        SleepConditionVariableCS( &p->cv, &p->cs,
                                  (timeout_ms == INFINITE) ? 50 : (DWORD)min( deadline - now, (ULONGLONG)50 ) );
    }
    LeaveCriticalSection( &p->cs );

    if (!item) return false;
    if (item->callback) item->callback( item->context, p->terminated );
    HeapFree( GetProcessHeap(), 0, item );
    return true;
}

/* ------------------------------------------------------------------
 * XAsync state machine (stored via pointer in XAsyncBlock::internal[0])
 * ------------------------------------------------------------------ */

struct xasync_state
{
    CRITICAL_SECTION cs;
    HANDLE           done_event;
    XAsyncBlock     *block;
    XAsyncProvider   provider;
    void            *provider_ctx;
    const void      *identity;
    const char      *identity_name;
    HRESULT          status;
    size_t           result_size;
    BOOL             completed;
    BOOL             canceled;
    BOOL             cleaned;
    LONG             ref;
};

static struct xasync_state *get_async_state( XAsyncBlock *async )
{
    struct xasync_state *st;
    if (!async) return NULL;
    memcpy( &st, async->internal, sizeof(st) );
    return st;
}

static void set_async_state( XAsyncBlock *async, struct xasync_state *st )
{
    memset( async->internal, 0, sizeof(async->internal) );
    memcpy( async->internal, &st, sizeof(st) );
}

static void async_state_release( struct xasync_state *st )
{
    if (!st) return;
    if (InterlockedDecrement( &st->ref ) == 0)
    {
        if (st->provider && !st->cleaned)
        {
            XAsyncProviderData data = { st->block, 0, NULL, st->provider_ctx };
            st->cleaned = TRUE;
            st->provider( XAsyncOp_Cleanup, &data );
        }
        if (st->done_event) CloseHandle( st->done_event );
        DeleteCriticalSection( &st->cs );
        HeapFree( GetProcessHeap(), 0, st );
    }
}

static void CALLBACK async_completion_cb( void *context, bool canceled )
{
    struct xasync_state *st = context;
    XAsyncBlock *async = st->block;
    if (async && async->callback)
        async->callback( async );
    async_state_release( st );
}

static void CALLBACK async_work_cb( void *context, bool canceled )
{
    struct xasync_state *st = context;
    XAsyncProviderData data;
    HRESULT hr;

    if (canceled || st->canceled)
    {
        xasync_complete_internal( st->block, E_ABORT, 0 );
        async_state_release( st );
        return;
    }

    data.async = st->block;
    data.bufferSize = 0;
    data.buffer = NULL;
    data.context = st->provider_ctx;
    hr = st->provider ? st->provider( XAsyncOp_DoWork, &data ) : S_OK;
    if (hr != E_PENDING && !st->completed)
        xasync_complete_internal( st->block, hr, 0 );
    async_state_release( st );
}

HRESULT xasync_begin_internal( XAsyncBlock *async, void *context, const void *identity,
                               const char *identity_name, XAsyncProvider provider )
{
    struct xasync_state *st;
    XAsyncProviderData data;
    HRESULT hr;

    if (!async || !provider) return E_INVALIDARG;
    st = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*st) );
    if (!st) return E_OUTOFMEMORY;

    InitializeCriticalSection( &st->cs );
    st->done_event = CreateEventW( NULL, TRUE, FALSE, NULL );
    st->block = async;
    st->provider = provider;
    st->provider_ctx = context;
    st->identity = identity;
    st->identity_name = identity_name;
    st->status = E_PENDING;
    st->ref = 1;
    set_async_state( async, st );

    data.async = async;
    data.bufferSize = 0;
    data.buffer = NULL;
    data.context = context;
    hr = provider( XAsyncOp_Begin, &data );
    if (FAILED( hr ))
    {
        set_async_state( async, NULL );
        async_state_release( st );
    }
    return hr;
}

HRESULT xasync_schedule_internal( XAsyncBlock *async, uint32_t delay_ms )
{
    struct xasync_state *st = get_async_state( async );
    HRESULT hr;
    if (!st) return E_INVALIDARG;
    InterlockedIncrement( &st->ref );
    hr = queue_submit_internal( async->queue, XTaskQueuePort_Work, delay_ms, st, async_work_cb );
    if (FAILED( hr )) async_state_release( st );
    return hr;
}

void xasync_complete_internal( XAsyncBlock *async, HRESULT result, size_t required_size )
{
    struct xasync_state *st = get_async_state( async );
    if (!st) return;

    EnterCriticalSection( &st->cs );
    if (st->completed)
    {
        LeaveCriticalSection( &st->cs );
        return;
    }
    st->status = result;
    st->result_size = required_size;
    st->completed = TRUE;
    if (st->done_event) SetEvent( st->done_event );
    LeaveCriticalSection( &st->cs );

    if (async->callback)
    {
        InterlockedIncrement( &st->ref );
        if (FAILED( queue_submit_internal( async->queue, XTaskQueuePort_Completion, 0, st, async_completion_cb ) ))
            async_state_release( st );
    }
}

HRESULT xasync_get_status_internal( XAsyncBlock *async, bool wait )
{
    struct xasync_state *st = get_async_state( async );
    if (!st) return E_INVALIDARG;
    if (wait && !st->completed && st->done_event)
        WaitForSingleObject( st->done_event, INFINITE );
    return st->completed ? st->status : E_PENDING;
}

HRESULT xasync_get_result_size_internal( XAsyncBlock *async, size_t *buf_size )
{
    struct xasync_state *st = get_async_state( async );
    if (!st || !buf_size) return E_INVALIDARG;
    if (!st->completed) return E_PENDING;
    *buf_size = st->result_size;
    return st->status;
}

HRESULT xasync_get_result_internal( XAsyncBlock *async, const void *identity, size_t buf_size,
                                    void *buf, size_t *buf_used )
{
    struct xasync_state *st = get_async_state( async );
    HRESULT hr;

    if (!st) return E_INVALIDARG;
    if (identity && st->identity && identity != st->identity) return E_INVALIDARG;
    if (!st->completed) return E_PENDING;
    if (FAILED( st->status )) return st->status;

    if (buf_used) *buf_used = st->result_size;
    if (st->result_size == 0) return S_OK;
    if (!buf) return E_INVALIDARG;
    if (buf_size < st->result_size) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );

    {
        XAsyncProviderData data = { async, buf_size, buf, st->provider_ctx };
        hr = st->provider ? st->provider( XAsyncOp_GetResult, &data ) : S_OK;
    }
    return hr;
}

/* Helper for simple immediate async completions with an optional payload copy */
struct immediate_payload
{
    HRESULT result;
    size_t  size;
    BYTE    data[1];
};

static HRESULT CALLBACK immediate_provider( XAsyncOp op, const XAsyncProviderData *data )
{
    struct immediate_payload *p = data->context;
    switch (op)
    {
    case XAsyncOp_Begin:
        return xasync_schedule_internal( data->async, 0 );
    case XAsyncOp_DoWork:
        xasync_complete_internal( data->async, p->result, p->size );
        return S_OK;
    case XAsyncOp_GetResult:
        if (p->size && data->buffer) memcpy( data->buffer, p->data, p->size );
        return S_OK;
    case XAsyncOp_Cleanup:
        HeapFree( GetProcessHeap(), 0, p );
        return S_OK;
    default:
        return S_OK;
    }
}

HRESULT xasync_complete_immediate( XAsyncBlock *async, const void *identity, const char *name,
                                   HRESULT result, const void *payload, size_t payload_size )
{
    struct immediate_payload *p = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY,
                                             sizeof(*p) + payload_size );
    if (!p) return E_OUTOFMEMORY;
    p->result = result;
    p->size = payload_size;
    if (payload && payload_size) memcpy( p->data, payload, payload_size );
    return xasync_begin_internal( async, p, identity, name, immediate_provider );
}

/* ------------------------------------------------------------------
 * COM vtable for record 0x145F41040 (XAsync + XTaskQueue + XThread)
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XAsyncGetStatus( void *self, XAsyncBlock *async, bool wait )
{
    return xasync_get_status_internal( async, wait );
}

static HRESULT WINAPI vt_XAsyncGetResultSize( void *self, XAsyncBlock *async, size_t *buf_size )
{
    return xasync_get_result_size_internal( async, buf_size );
}

static void WINAPI vt_XAsyncCancel( void *self, XAsyncBlock *async )
{
    struct xasync_state *st = get_async_state( async );
    if (!st) return;
    st->canceled = TRUE;
    if (st->provider)
    {
        XAsyncProviderData data = { async, 0, NULL, st->provider_ctx };
        st->provider( XAsyncOp_Cancel, &data );
    }
    xasync_complete_internal( async, E_ABORT, 0 );
}

static HRESULT CALLBACK run_work_provider( XAsyncOp op, const XAsyncProviderData *data )
{
    XAsyncWork work = (XAsyncWork)data->context;
    if (op == XAsyncOp_Begin) return xasync_schedule_internal( data->async, 0 );
    if (op == XAsyncOp_DoWork)
    {
        HRESULT hr = work ? work( data->async ) : S_OK;
        xasync_complete_internal( data->async, hr, 0 );
    }
    return S_OK;
}

static HRESULT WINAPI vt_XAsyncRun( void *self, XAsyncBlock *async, XAsyncWork work )
{
    return xasync_begin_internal( async, (void *)work, (const void *)work, "XAsyncRun", run_work_provider );
}

static HRESULT WINAPI vt_XAsyncBegin( void *self, XAsyncBlock *async, void *context,
                                      const void *identity, const char *identity_name, XAsyncProvider provider )
{
    return xasync_begin_internal( async, context, identity, identity_name, provider );
}

static HRESULT WINAPI vt_XAsyncBeginAlloc( void *self, XAsyncBlock *async, const void *identity,
                                           const char *identity_name, XAsyncProvider provider, size_t ctx_size )
{
    void *ctx = ctx_size ? HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, ctx_size ) : NULL;
    return xasync_begin_internal( async, ctx, identity, identity_name, provider );
}

static HRESULT WINAPI vt_XAsyncSchedule( void *self, XAsyncBlock *async, uint32_t delay_ms )
{
    return xasync_schedule_internal( async, delay_ms );
}

static void WINAPI vt_XAsyncComplete( void *self, XAsyncBlock *async, HRESULT result, size_t req_size )
{
    xasync_complete_internal( async, result, req_size );
}

static HRESULT WINAPI vt_XAsyncGetResult( void *self, XAsyncBlock *async, const void *identity,
                                          size_t buf_size, void *buf, size_t *buf_used )
{
    return xasync_get_result_internal( async, identity, buf_size, buf, buf_used );
}

static HRESULT WINAPI vt_XTaskQueueCreate( void *self, XTaskQueueDispatchMode work,
                                           XTaskQueueDispatchMode comp, XTaskQueueHandle *out )
{
    return queue_create_internal( work, comp, out );
}

static HRESULT WINAPI vt_XTaskQueueCreateComposite( void *self, XTaskQueuePortHandle work_port,
                                                    XTaskQueuePortHandle comp_port, XTaskQueueHandle *out )
{
    return queue_create_internal( XTaskQueueDispatchMode_ThreadPool, XTaskQueueDispatchMode_ThreadPool, out );
}

static HRESULT WINAPI vt_XTaskQueueGetPort( void *self, XTaskQueueHandle q, XTaskQueuePort port,
                                            XTaskQueuePortHandle *out )
{
    if (!q || !out) return E_INVALIDARG;
    *out = (XTaskQueuePortHandle)((port == XTaskQueuePort_Work) ? &q->work : &q->completion);
    return S_OK;
}

static HRESULT WINAPI vt_XTaskQueueDuplicateHandle( void *self, XTaskQueueHandle q, XTaskQueueHandle *out )
{
    if (!q || !out) return E_INVALIDARG;
    InterlockedIncrement( &q->ref );
    *out = q;
    return S_OK;
}

static bool WINAPI vt_XTaskQueueDispatch( void *self, XTaskQueueHandle q, XTaskQueuePort port, uint32_t timeout_ms )
{
    return queue_dispatch_internal( q, port, timeout_ms );
}

static void WINAPI vt_XTaskQueueCloseHandle( void *self, XTaskQueueHandle q )
{
    task_queue_release( q );
}

static HRESULT WINAPI vt_XTaskQueueSubmitCallback( void *self, XTaskQueueHandle q, XTaskQueuePort port,
                                                   void *ctx, XTaskQueueCallback cb )
{
    return queue_submit_internal( q, port, 0, ctx, cb );
}

static HRESULT WINAPI vt_XTaskQueueSubmitDelayedCallback( void *self, XTaskQueueHandle q, XTaskQueuePort port,
                                                          uint32_t delay_ms, void *ctx, XTaskQueueCallback cb )
{
    return queue_submit_internal( q, port, delay_ms, ctx, cb );
}

static HRESULT WINAPI vt_XTaskQueueRegisterMonitor( void *self, XTaskQueueHandle q, void *ctx,
                                                    XTaskQueueMonitorCallback cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static void WINAPI vt_XTaskQueueUnregisterMonitor( void *self, XTaskQueueHandle q, XTaskQueueRegistrationToken tok )
{
}

static HRESULT WINAPI vt_XTaskQueueTerminate( void *self, XTaskQueueHandle q, bool wait,
                                              void *ctx, XTaskQueueTerminatedCallback cb )
{
    if (!q) return E_INVALIDARG;
    q->terminated = TRUE;
    q->work.terminated = TRUE;
    q->completion.terminated = TRUE;
    WakeAllConditionVariable( &q->work.cv );
    WakeAllConditionVariable( &q->completion.cv );
    if (cb) cb( ctx );
    return S_OK;
}

static HRESULT WINAPI vt_XTaskQueueRegisterWaiter( void *self, XTaskQueueHandle q, XTaskQueuePort port,
                                                   HANDLE wait_handle, void *ctx, XTaskQueueCallback cb,
                                                   XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1000;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static void WINAPI vt_XTaskQueueUnregisterWaiter( void *self, XTaskQueueHandle q, XTaskQueueRegistrationToken tok )
{
}

static bool WINAPI vt_XTaskQueueGetCurrentProcessTaskQueue( void *self, XTaskQueueHandle *out )
{
    if (!out) return false;
    *out = get_or_create_process_queue();
    return *out != NULL;
}

static void WINAPI vt_XTaskQueueSetCurrentProcessTaskQueue( void *self, XTaskQueueHandle q )
{
    EnterCriticalSection( &g_proc_queue_cs );
    if (q) InterlockedIncrement( &q->ref );
    if (g_process_queue) task_queue_release( g_process_queue );
    g_process_queue = q;
    LeaveCriticalSection( &g_proc_queue_cs );
}

static bool WINAPI vt_XThreadIsTimeSensitive( void *self )
{
    if (g_time_sensitive_tls == TLS_OUT_OF_INDEXES) return false;
    return TlsGetValue( g_time_sensitive_tls ) != NULL;
}

static HRESULT WINAPI vt_XThreadSetTimeSensitive( void *self, bool sensitive )
{
    if (g_time_sensitive_tls == TLS_OUT_OF_INDEXES)
        g_time_sensitive_tls = TlsAlloc();
    if (g_time_sensitive_tls != TLS_OUT_OF_INDEXES)
        TlsSetValue( g_time_sensitive_tls, sensitive ? (void *)1 : NULL );
    return S_OK;
}

static void WINAPI vt_XThreadAssertNotTimeSensitive( void *self )
{
}

static const void * const async_vtable[] =
{
    xgri_QueryInterface,                       /* +0x00 */
    xgri_AddRef,                               /* +0x08 */
    xgri_Release,                              /* +0x10 */
    vt_XAsyncGetStatus,                        /* +0x18 */
    vt_XAsyncGetResultSize,                    /* +0x20 */
    vt_XAsyncCancel,                           /* +0x28 */
    vt_XAsyncRun,                              /* +0x30 */
    vt_XAsyncBegin,                            /* +0x38 */
    vt_XAsyncBeginAlloc,                       /* +0x40 */
    vt_XAsyncSchedule,                         /* +0x48 */
    vt_XAsyncComplete,                         /* +0x50 */
    vt_XAsyncGetResult,                        /* +0x58 */
    vt_XTaskQueueCreate,                       /* +0x60 */
    vt_XTaskQueueCreateComposite,              /* +0x68 */
    vt_XTaskQueueGetPort,                      /* +0x70 */
    vt_XTaskQueueDuplicateHandle,              /* +0x78 */
    vt_XTaskQueueDispatch,                     /* +0x80 */
    vt_XTaskQueueCloseHandle,                  /* +0x88 */
    vt_XTaskQueueSubmitCallback,               /* +0x90 */
    vt_XTaskQueueSubmitDelayedCallback,        /* +0x98 */
    vt_XTaskQueueRegisterMonitor,              /* +0xA0 */
    vt_XTaskQueueUnregisterMonitor,            /* +0xA8 */
    vt_XTaskQueueTerminate,                    /* +0xB0 */
    vt_XTaskQueueRegisterWaiter,               /* +0xB8 */
    vt_XTaskQueueUnregisterWaiter,             /* +0xC0 */
    vt_XTaskQueueGetCurrentProcessTaskQueue,   /* +0xC8 */
    vt_XTaskQueueSetCurrentProcessTaskQueue,   /* +0xD0 */
    vt_XThreadIsTimeSensitive,                 /* +0xD8 */
    vt_XThreadSetTimeSensitive,                /* +0xE0 */
    vt_XThreadAssertNotTimeSensitive,          /* +0xE8 */
    xgri_stub_ok,                              /* +0xF0 */
    xgri_stub_ok,                              /* +0xF8 */
};

xgri_iface g_iface_async = { async_vtable };
