/*
 * Xbox Game Runtime (xgameruntime.dll) internal definitions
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

#ifndef __WINE_XGAMERUNTIME_PRIVATE_H
#define __WINE_XGAMERUNTIME_PRIVATE_H

#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winreg.h"
#include "winerror.h"
#include "guiddef.h"
#include "wine/debug.h"
#include "wine/list.h"

/* XTaskQueue / XAsync public GDK ABI types */
typedef struct XTaskQueueObject *XTaskQueueHandle;
typedef struct XTaskQueuePortObject *XTaskQueuePortHandle;

typedef struct XTaskQueueRegistrationToken
{
    uint64_t token;
} XTaskQueueRegistrationToken;

typedef enum XTaskQueueDispatchMode
{
    XTaskQueueDispatchMode_ThreadPool = 0,
    XTaskQueueDispatchMode_SerializedThreadPool = 1,
    XTaskQueueDispatchMode_Manual = 2,
    XTaskQueueDispatchMode_Immediate = 3,
    XTaskQueueDispatchMode_Inline = 4,
} XTaskQueueDispatchMode;

typedef enum XTaskQueuePort
{
    XTaskQueuePort_Work = 0,
    XTaskQueuePort_Completion = 1,
} XTaskQueuePort;

typedef void (CALLBACK *XTaskQueueCallback)( void *context, bool canceled );
typedef void (CALLBACK *XTaskQueueMonitorCallback)( void *context, XTaskQueueHandle queue, XTaskQueuePort port );
typedef void (CALLBACK *XTaskQueueTerminatedCallback)( void *context );

struct XAsyncBlock;
typedef void (CALLBACK *XAsyncCompletionRoutine)( struct XAsyncBlock *async );

typedef struct XAsyncBlock
{
    XTaskQueueHandle        queue;
    void                   *context;
    XAsyncCompletionRoutine callback;
    unsigned char           internal[sizeof(void *) * 4];
} XAsyncBlock;

typedef enum XAsyncOp
{
    XAsyncOp_Begin = 0,
    XAsyncOp_DoWork = 1,
    XAsyncOp_GetResult = 2,
    XAsyncOp_Cancel = 3,
    XAsyncOp_Cleanup = 4,
} XAsyncOp;

typedef struct XAsyncProviderData
{
    XAsyncBlock *async;
    size_t       bufferSize;
    void        *buffer;
    void        *context;
} XAsyncProviderData;

typedef HRESULT (CALLBACK *XAsyncProvider)( XAsyncOp op, const XAsyncProviderData *data );
typedef HRESULT (CALLBACK *XAsyncWork)( XAsyncBlock *async );

/* XSystemAnalyticsInfo (144 bytes) */
typedef struct XVersion
{
    union
    {
        struct
        {
            uint16_t major;
            uint16_t minor;
            uint16_t build;
            uint16_t revision;
        };
        uint64_t Value;
    };
} XVersion;

typedef struct XSystemAnalyticsInfo
{
    XVersion osVersion;
    XVersion hostingOsVersion;
    char     family[64];
    char     form[64];
} XSystemAnalyticsInfo;

/* Generic IUnknown-compatible static singleton header */
typedef struct xgri_iface
{
    const void *lpVtbl;
} xgri_iface;

/* Common IUnknown methods for static interface singletons */
HRESULT WINAPI xgri_QueryInterface( void *self, REFIID riid, void **out );
ULONG   WINAPI xgri_AddRef( void *self );
ULONG   WINAPI xgri_Release( void *self );
HRESULT WINAPI xgri_stub_ok( void *self );

/* Async & TaskQueue core (async.c) */
extern xgri_iface g_iface_async;
HRESULT xasync_begin_internal( XAsyncBlock *async, void *context, const void *identity,
                               const char *identity_name, XAsyncProvider provider );
HRESULT xasync_schedule_internal( XAsyncBlock *async, uint32_t delay_ms );
void    xasync_complete_internal( XAsyncBlock *async, HRESULT result, size_t required_size );
HRESULT xasync_get_result_internal( XAsyncBlock *async, const void *identity, size_t buf_size,
                                    void *buf, size_t *buf_used );
HRESULT xasync_get_result_size_internal( XAsyncBlock *async, size_t *buf_size );
HRESULT xasync_get_status_internal( XAsyncBlock *async, bool wait );
HRESULT xasync_complete_immediate( XAsyncBlock *async, const void *identity, const char *name,
                                   HRESULT result, const void *payload, size_t payload_size );

/* All other runtime interfaces (interfaces.c) */
extern xgri_iface g_iface_display;
extern xgri_iface g_iface_feature;
extern xgri_iface g_iface_gameevent;
extern xgri_iface g_iface_launch;
extern xgri_iface g_iface_appbroadcast;
extern xgri_iface g_iface_gamesave;
extern xgri_iface g_iface_gameui;
extern xgri_iface g_iface_analytics;
extern xgri_iface g_iface_sysid;
extern xgri_iface g_iface_users;
extern xgri_iface g_iface_users_gamertag;
extern xgri_iface g_iface_user_devices;
extern xgri_iface g_iface_speech;
extern xgri_iface g_iface_package;
extern xgri_iface g_iface_networking;
extern xgri_iface g_iface_store;
extern xgri_iface g_iface_appcapture;
extern xgri_iface g_iface_storage;
extern xgri_iface g_iface_activation;
extern xgri_iface g_iface_invites;
extern xgri_iface g_iface_protocol;

#endif /* __WINE_XGAMERUNTIME_PRIVATE_H */
