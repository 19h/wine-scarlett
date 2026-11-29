/*
 * Windows Notification Facility (WNF) support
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(gameos);

#define MAX_WNF_ENTRIES 128

struct wnf_entry
{
    UINT64           name;
    WNF_CHANGE_STAMP stamp;
    BYTE            *data;
    ULONG            size;
};

static pthread_mutex_t wnf_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct wnf_entry wnf_entries[MAX_WNF_ENTRIES];
static ULONG wnf_count;
static BOOL wnf_seeded;

static UINT64 wnf_name_u64( PCWNF_STATE_NAME state_name )
{
    return (UINT64)state_name->Data[0] | ((UINT64)state_name->Data[1] << 32);
}

static struct wnf_entry *wnf_find_locked( UINT64 key )
{
    ULONG i;
    for (i = 0; i < wnf_count; i++)
        if (wnf_entries[i].name == key) return &wnf_entries[i];
    return NULL;
}

static struct wnf_entry *wnf_upsert_locked( UINT64 key, const void *data, ULONG size )
{
    struct wnf_entry *e = wnf_find_locked( key );
    BYTE *copy = NULL;

    if (!e)
    {
        if (wnf_count >= MAX_WNF_ENTRIES) return NULL;
        e = &wnf_entries[wnf_count++];
        memset( e, 0, sizeof(*e) );
        e->name = key;
    }
    if (size)
    {
        copy = malloc( size );
        if (!copy) return NULL;
        memcpy( copy, data, size );
    }
    free( e->data );
    e->data = copy;
    e->size = size;
    e->stamp++;
    return e;
}

static void wnf_seed_gameos_locked(void)
{
    static const BYTE offline_conn[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };

    if (wnf_seeded) return;
    wnf_seeded = TRUE;
    if (!is_gameos_mode()) return;

    /* Global connectivity state: initialized offline (NetworkConnectivityLevelHintNone) */
    wnf_upsert_locked( 0x418b0223a3bc2075ull, offline_conn, sizeof(offline_conn) );
    /* Runtime notification states queried by GDK / xgameruntime */
    wnf_upsert_locked( 0x41c60d2aa3bc3875ull, NULL, 0 );
    wnf_upsert_locked( 0x41c60d2aa3bc4075ull, NULL, 0 );
    wnf_upsert_locked( 0x41c60d2aa3bc5075ull, NULL, 0 );
}

/***********************************************************************
 *             NtQueryWnfStateData   (NTDLL.@)
 */
NTSTATUS WINAPI NtQueryWnfStateData( PCWNF_STATE_NAME state_name, PCWNF_TYPE_ID type_id,
                                     const void *scope, PWNF_CHANGE_STAMP change_stamp,
                                     void *buffer, ULONG *buffer_size )
{
    UINT64 key;
    struct wnf_entry *e;
    NTSTATUS status = STATUS_SUCCESS;

    TRACE( "(%p, %p, %p, %p, %p, %p)\n", state_name, type_id, scope, change_stamp, buffer, buffer_size );
    if (!state_name || !change_stamp || !buffer_size) return STATUS_INVALID_PARAMETER;
    key = wnf_name_u64( state_name );

    pthread_mutex_lock( &wnf_mutex );
    wnf_seed_gameos_locked();
    e = wnf_find_locked( key );
    if (!e)
    {
        *change_stamp = 0;
        *buffer_size = 0;
        status = STATUS_SUCCESS;
    }
    else
    {
        *change_stamp = e->stamp;
        if (*buffer_size < e->size)
        {
            *buffer_size = e->size;
            status = STATUS_BUFFER_TOO_SMALL;
        }
        else
        {
            if (e->size && buffer) memcpy( buffer, e->data, e->size );
            *buffer_size = e->size;
        }
    }
    pthread_mutex_unlock( &wnf_mutex );
    return status;
}

/***********************************************************************
 *             NtUpdateWnfStateData   (NTDLL.@)
 */
NTSTATUS WINAPI NtUpdateWnfStateData( PCWNF_STATE_NAME state_name, const void *buffer,
                                      ULONG length, PCWNF_TYPE_ID type_id, const void *scope,
                                      WNF_CHANGE_STAMP matching_stamp, ULONG check_stamp )
{
    UINT64 key;
    struct wnf_entry *e;
    NTSTATUS status = STATUS_SUCCESS;

    TRACE( "(%p, %p, %u, %p, %p, %u, %u)\n", state_name, buffer, length, type_id, scope, matching_stamp, check_stamp );
    if (!state_name || (length && !buffer)) return STATUS_INVALID_PARAMETER;
    key = wnf_name_u64( state_name );

    pthread_mutex_lock( &wnf_mutex );
    wnf_seed_gameos_locked();
    e = wnf_find_locked( key );
    if (check_stamp && (!e || e->stamp != matching_stamp))
        status = STATUS_UNSUCCESSFUL;
    else if (!wnf_upsert_locked( key, buffer, length ))
        status = STATUS_INSUFFICIENT_RESOURCES;
    pthread_mutex_unlock( &wnf_mutex );
    return status;
}

/***********************************************************************
 *             NtSubscribeWnfStateChange   (NTDLL.@)
 */
NTSTATUS WINAPI NtSubscribeWnfStateChange( PCWNF_STATE_NAME state_name, WNF_CHANGE_STAMP change_stamp,
                                           ULONG event_mask, ULONG64 *subscription_id )
{
    static ULONG64 next_sub_id = 1;
    TRACE( "(%p, %u, %#x, %p)\n", state_name, change_stamp, event_mask, subscription_id );
    if (!state_name) return STATUS_INVALID_PARAMETER;
    if (subscription_id) *subscription_id = __sync_fetch_and_add( &next_sub_id, 1 );
    return STATUS_SUCCESS;
}

/***********************************************************************
 *             NtUnsubscribeWnfStateChange   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnsubscribeWnfStateChange( PCWNF_STATE_NAME state_name )
{
    TRACE( "(%p)\n", state_name );
    if (!state_name) return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *             NtQueryWnfStateNameInformation   (NTDLL.@)
 */
NTSTATUS WINAPI NtQueryWnfStateNameInformation( PCWNF_STATE_NAME state_name,
                                                WNF_STATE_NAME_INFORMATION info_class,
                                                const void *scope, void *buffer, ULONG buffer_size )
{
    UINT64 key;
    struct wnf_entry *e;

    TRACE( "(%p, %u, %p, %p, %u)\n", state_name, info_class, scope, buffer, buffer_size );
    if (!state_name || !buffer || buffer_size < sizeof(ULONG)) return STATUS_INVALID_PARAMETER;
    key = wnf_name_u64( state_name );

    pthread_mutex_lock( &wnf_mutex );
    wnf_seed_gameos_locked();
    e = wnf_find_locked( key );
    switch (info_class)
    {
    case WnfInfoStateNameExist:
        *(ULONG *)buffer = (e != NULL) ? 1 : 0;
        break;
    case WnfInfoSubscribersPresent:
        *(ULONG *)buffer = 0;
        break;
    case WnfInfoIsQuiescent:
        *(ULONG *)buffer = 1;
        break;
    default:
        pthread_mutex_unlock( &wnf_mutex );
        return STATUS_INVALID_INFO_CLASS;
    }
    pthread_mutex_unlock( &wnf_mutex );
    return STATUS_SUCCESS;
}
