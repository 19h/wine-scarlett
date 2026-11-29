/*
 * Copyright (C) 2023 Mohamad Al-Jaf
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

#include "initguid.h"
#include "private.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(twinapi);

struct app_notify_reg
{
    struct list entry;
    void       *routine;
    void       *context;
    BOOL        constrained;
};

static CRITICAL_SECTION app_notify_cs;
static CRITICAL_SECTION_DEBUG app_notify_cs_debug =
{
    0, 0, &app_notify_cs,
    { &app_notify_cs_debug.ProcessLocksList, &app_notify_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": app_notify_cs") }
};
static CRITICAL_SECTION app_notify_cs = { &app_notify_cs_debug, -1, 0, 0, 0, 0 };
static struct list app_notify_list = LIST_INIT( app_notify_list );

/***********************************************************************
 *           RegisterAppConstrainedChangeNotification (twinapi.appcore.@)
 */
ULONG WINAPI RegisterAppConstrainedChangeNotification( PAPPCONSTRAIN_CHANGE_ROUTINE routine, void *context, PAPPCONSTRAIN_REGISTRATION *reg )
{
    struct app_notify_reg *entry;

    TRACE( "routine %p, context %p, reg %p.\n", routine, context, reg );
    if (!routine || !reg) return ERROR_INVALID_PARAMETER;

    entry = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*entry) );
    if (!entry) return ERROR_OUTOFMEMORY;
    entry->routine = routine;
    entry->context = context;
    entry->constrained = TRUE;

    EnterCriticalSection( &app_notify_cs );
    list_add_tail( &app_notify_list, &entry->entry );
    LeaveCriticalSection( &app_notify_cs );

    *reg = (PAPPCONSTRAIN_REGISTRATION)entry;
    return ERROR_SUCCESS;
}

/***********************************************************************
 *           RegisterAppStateChangeNotification (twinapi.appcore.@)
 */
ULONG WINAPI RegisterAppStateChangeNotification( PAPPSTATE_CHANGE_ROUTINE routine, void *context, PAPPSTATE_REGISTRATION *reg )
{
    struct app_notify_reg *entry;

    TRACE( "routine %p, context %p, reg %p.\n", routine, context, reg );
    if (!routine || !reg) return ERROR_INVALID_PARAMETER;

    entry = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*entry) );
    if (!entry) return ERROR_OUTOFMEMORY;
    entry->routine = routine;
    entry->context = context;
    entry->constrained = FALSE;

    EnterCriticalSection( &app_notify_cs );
    list_add_tail( &app_notify_list, &entry->entry );
    LeaveCriticalSection( &app_notify_cs );

    *reg = (PAPPSTATE_REGISTRATION)entry;
    return ERROR_SUCCESS;
}

/***********************************************************************
 *           UnregisterAppConstrainedChangeNotification (twinapi.appcore.@)
 */
void WINAPI UnregisterAppConstrainedChangeNotification( PAPPCONSTRAIN_REGISTRATION reg )
{
    struct app_notify_reg *entry = (struct app_notify_reg *)reg;

    TRACE( "reg %p.\n", reg );
    if (!entry) return;

    EnterCriticalSection( &app_notify_cs );
    list_remove( &entry->entry );
    LeaveCriticalSection( &app_notify_cs );
    HeapFree( GetProcessHeap(), 0, entry );
}

/***********************************************************************
 *           UnregisterAppStateChangeNotification (twinapi.appcore.@)
 */
void WINAPI UnregisterAppStateChangeNotification( PAPPSTATE_REGISTRATION reg )
{
    struct app_notify_reg *entry = (struct app_notify_reg *)reg;

    TRACE( "reg %p.\n", reg );
    if (!entry) return;

    EnterCriticalSection( &app_notify_cs );
    list_remove( &entry->entry );
    LeaveCriticalSection( &app_notify_cs );
    HeapFree( GetProcessHeap(), 0, entry );
}

HRESULT WINAPI DllGetClassObject( REFCLSID clsid, REFIID riid, void **out )
{
    FIXME( "clsid %s, riid %s, out %p stub!\n", debugstr_guid(clsid), debugstr_guid(riid), out );
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllGetActivationFactory( HSTRING classid, IActivationFactory **factory )
{
    const WCHAR *buffer = WindowsGetStringRawBuffer( classid, NULL );

    TRACE( "class %s, factory %p.\n", debugstr_hstring(classid), factory );

    *factory = NULL;

    if (!wcscmp( buffer, RuntimeClass_Windows_Security_ExchangeActiveSyncProvisioning_EasClientDeviceInformation ))
        IActivationFactory_QueryInterface( client_device_information_factory, &IID_IActivationFactory, (void **)factory );
    else if (!wcscmp( buffer, RuntimeClass_Windows_System_Profile_AnalyticsInfo ))
        IActivationFactory_QueryInterface( analytics_info_factory, &IID_IActivationFactory, (void **)factory );
    else if (!wcscmp( buffer, RuntimeClass_Windows_System_UserProfile_AdvertisingManager ))
        IActivationFactory_QueryInterface( advertising_manager_factory, &IID_IActivationFactory, (void **)factory );
    else if (!wcscmp( buffer, RuntimeClass_Windows_UI_ViewManagement_ApplicationView ))
        IActivationFactory_QueryInterface( application_view_factory, &IID_IActivationFactory, (void **)factory );
    else if (!wcscmp( buffer, RuntimeClass_Windows_ApplicationModel_Core_CoreApplication ))
        IActivationFactory_QueryInterface( core_application_factory, &IID_IActivationFactory, (void **)factory );
    else if (!wcscmp( buffer, RuntimeClass_Windows_ApplicationModel_DataTransfer_DataTransferManager ))
        IActivationFactory_QueryInterface( data_transfer_manager_statics_factory, &IID_IActivationFactory, (void **)factory );

    if (*factory) return S_OK;
    return CLASS_E_CLASSNOTAVAILABLE;
}
