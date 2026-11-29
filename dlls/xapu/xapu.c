/*
 * Xbox Audio Processing Unit client (xapu.dll)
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

WINE_DEFAULT_DEBUG_CHANNEL(xapu);

#define XAPU_RING_CAP 256

struct xapu_result
{
    uint32_t data[16];
};

struct xapu_session
{
    CRITICAL_SECTION   cs;
    uint32_t           head;
    uint32_t           tail;
    uint32_t           count;
    struct xapu_result ring[XAPU_RING_CAP];
};

HRESULT WINAPI XApuConnect( const void *config, void *notify, struct xapu_session **out )
{
    struct xapu_session *s;
    TRACE( "(%p, %p, %p)\n", config, notify, out );
    if (!out) return E_POINTER;
    s = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s) );
    if (!s) return E_OUTOFMEMORY;
    InitializeCriticalSection( &s->cs );
    *out = s;
    return S_OK;
}

HRESULT WINAPI XApuDisconnect( struct xapu_session *s )
{
    TRACE( "(%p)\n", s );
    if (!s) return S_OK;
    DeleteCriticalSection( &s->cs );
    HeapFree( GetProcessHeap(), 0, s );
    return S_OK;
}

HRESULT WINAPI XApuEnqueueCommand( struct xapu_session *s, const void *cmd, uint32_t flags )
{
    TRACE( "(%p, %p, %#x)\n", s, cmd, flags );
    if (!s || !cmd) return E_INVALIDARG;
    EnterCriticalSection( &s->cs );
    if (s->count < XAPU_RING_CAP)
    {
        struct xapu_result *r = &s->ring[s->tail];
        memset( r, 0, sizeof(*r) );
        /* Echo first two dwords (command type / cookie) as completed result */
        memcpy( r->data, cmd, 8 );
        s->tail = (s->tail + 1) % XAPU_RING_CAP;
        s->count++;
    }
    LeaveCriticalSection( &s->cs );
    return S_OK;
}

uint32_t WINAPI XApuGetResultCount( struct xapu_session *s )
{
    uint32_t cnt;
    if (!s) return 0;
    EnterCriticalSection( &s->cs );
    cnt = s->count;
    LeaveCriticalSection( &s->cs );
    return cnt;
}

HRESULT WINAPI XApuDequeueResult( struct xapu_session *s, void *out_result )
{
    if (!s || !out_result) return E_INVALIDARG;
    EnterCriticalSection( &s->cs );
    if (s->count == 0)
    {
        LeaveCriticalSection( &s->cs );
        return HRESULT_FROM_WIN32( ERROR_NO_MORE_ITEMS );
    }
    memcpy( out_result, s->ring[s->head].data, 16 );
    s->head = (s->head + 1) % XAPU_RING_CAP;
    s->count--;
    LeaveCriticalSection( &s->cs );
    return S_OK;
}

HRESULT WINAPI XApuGetUtilization( struct xapu_session *s, void *util )
{
    if (util) memset( util, 0, 32 );
    return S_OK;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
