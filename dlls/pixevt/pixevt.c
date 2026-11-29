/*
 * Xbox ERA PIX event/capture shim (pixevt.dll)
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

WINE_DEFAULT_DEBUG_CHANNEL(pixevt);

HRESULT WINAPI ConfigureL2IPMCs( UINT a, UINT b, UINT c, UINT d ) { return S_OK; }
HRESULT WINAPI ConfigureNBPMCs( UINT a, UINT b, UINT c, UINT d )  { return S_OK; }
HRESULT WINAPI ConfigurePMCs( UINT a, UINT b, UINT c, UINT d )    { return S_OK; }
HRESULT WINAPI PIXBeginCapture( DWORD flags, const void *params ) { return S_OK; }
HRESULT WINAPI PIXEndCapture( BOOL discard )                      { return S_OK; }
UINT64  WINAPI PIXEventsReplaceBlock( BOOL get_earliest )         { return 0; }
DWORD   WINAPI PIXGetCaptureState(void)                           { return 0; }
void    WINAPI PIXReportCounter( const WCHAR *name, float val )   {}
UINT64  WINAPI GetCaptureControlState(void)                       { return 0; }
UINT64  WINAPI RegisterForCaptureControl(void)                    { return 0; }
UINT64  WINAPI SetCaptureCallgraphState(void)                     { return 0; }
UINT64  WINAPI SetCaptureFunctionDetailsState(void)               { return 0; }
UINT64  WINAPI SetCaptureFunctionSummaryState(void)               { return 0; }
UINT64  WINAPI SetCaptureInstructionTraceState(void)              { return 0; }
UINT64  WINAPI UnregisterForCaptureControl(void)                  { return 0; }

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
