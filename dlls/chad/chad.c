/*
 * Xbox Hardware Audio DSP client (chad.dll)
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

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(chad);

static LONG64 g_next_conn = 0x44535001;

HRESULT WINAPI XDspConnectWithMaximumStreamLimit( void *a1, void *a2, void *a3, void *a4,
                                                  uint32_t max_streams, HANDLE *out_conn )
{
    TRACE( "(%p, %p, %p, %p, %u, %p)\n", a1, a2, a3, a4, max_streams, out_conn );
    if (out_conn) *out_conn = (HANDLE)(ULONG_PTR)InterlockedIncrement64( &g_next_conn );
    return S_OK;
}

HRESULT WINAPI XDspConnect( void *a1, void *a2, void *a3, void *a4, HANDLE *out_conn )
{
    return XDspConnectWithMaximumStreamLimit( a1, a2, a3, a4, 1, out_conn );
}

HRESULT WINAPI XDspDisconnect( HANDLE conn )
{
    TRACE( "(%p)\n", conn );
    return S_OK;
}

HRESULT WINAPI XDspActivate( HANDLE conn, void *a2, void *a3, void *a4 )
{
    TRACE( "(%p, %p, %p, %p)\n", conn, a2, a3, a4 );
    return S_OK;
}

HRESULT WINAPI XDspDeactivate( HANDLE conn )
{
    TRACE( "(%p)\n", conn );
    return S_OK;
}

HRESULT WINAPI XDspSubmitCommand( HANDLE conn, const void *cmd )
{
    TRACE( "(%p, %p)\n", conn, cmd );
    return S_OK;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
