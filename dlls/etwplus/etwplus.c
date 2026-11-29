/*
 * Xbox ERA ETW+ telemetry shim (etwplus.dll)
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
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "evntprov.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(etwplus);

ULONG WINAPI EtxEventWrite( void *event_desc, void *provider_desc, REGHANDLE handle,
                            ULONG user_data_count, EVENT_DATA_DESCRIPTOR *user_data )
{
    return ERROR_SUCCESS;
}

void WINAPI EtxFillCommonFields_v7( EVENT_DATA_DESCRIPTOR *event_data, BYTE *scratch, SIZE_T scratch_size )
{
    if (event_data) memset( event_data, 0, sizeof(*event_data) );
}

ULONG WINAPI EtxRegister( void *provider_desc, REGHANDLE *handle )
{
    TRACE( "(%p, %p)\n", provider_desc, handle );
    if (handle) *handle = 1;
    return ERROR_SUCCESS;
}

void WINAPI EtxResumeUploading(void) {}
void WINAPI EtxSuspendUploading(void) {}

ULONG WINAPI EtxUnregister( void *provider_desc, REGHANDLE handle )
{
    return ERROR_SUCCESS;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
