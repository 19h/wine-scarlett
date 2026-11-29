/*
 * Xbox ERA toolhelpx compatibility library (toolhelpx.dll)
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

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(toolhelpx);

HRESULT WINAPI GetSourceLineFromAddress( ULONG disposition, DWORD frame_count, ULONG_PTR *addresses,
                                         void *callback, void *context )
{
    return E_NOTIMPL;
}

HRESULT WINAPI GetSymbolFromAddress( ULONG disposition, DWORD frame_count, ULONG_PTR *addresses,
                                     void *callback, void *context )
{
    return E_NOTIMPL;
}

BOOL WINAPI QuerySystemHardwareInfo(void)
{
    SetLastError( ERROR_CALL_NOT_IMPLEMENTED );
    return FALSE;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
