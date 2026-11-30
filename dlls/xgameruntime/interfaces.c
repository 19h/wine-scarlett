/*
 * Xbox Game Runtime subsystem interfaces (System, Package, User, GameSave,
 * Store, Networking, Display, Speech, GameUI, AppCapture, Activation)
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

#include <stdio.h>
#include "xgameruntime_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(xgameruntime);

/* ------------------------------------------------------------------
 * Helpers: read registry strings & build local save directories
 * ------------------------------------------------------------------ */

static BOOL read_reg_string_a( HKEY root, const char *subkey, const char *val_name, char *out, DWORD out_size )
{
    HKEY key;
    DWORD type = 0, len = out_size;
    if (RegOpenKeyExA( root, subkey, 0, KEY_READ, &key ) != ERROR_SUCCESS) return FALSE;
    if (RegQueryValueExA( key, val_name, NULL, &type, (BYTE *)out, &len ) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ))
    {
        RegCloseKey( key );
        return FALSE;
    }
    RegCloseKey( key );
    if (out_size) out[out_size - 1] = 0;
    return TRUE;
}

static void get_package_identity_a( char *out, size_t out_size )
{
    if (!read_reg_string_a( HKEY_LOCAL_MACHINE, "Software\\Microsoft\\GameCore\\AppInfo",
                            "PackageIdentity", out, (DWORD)out_size ))
    {
        lstrcpynA( out, "WineGameOS.Title_1.0.0.0_neutral__wine000000000", (int)out_size );
    }
}

static void get_exe_dir_a( char *out, DWORD out_size )
{
    DWORD n = GetModuleFileNameA( NULL, out, out_size );
    if (!n || n >= out_size) { lstrcpynA( out, "C:\\", (int)out_size ); return; }
    while (n > 0 && out[n - 1] != '\\' && out[n - 1] != '/') n--;
    if (n > 0) out[n] = 0;
}

static void ensure_dir_a( const char *path )
{
    char tmp[MAX_PATH];
    char *p;
    lstrcpynA( tmp, path, sizeof(tmp) );
    for (p = tmp + 3; *p; p++)
    {
        if (*p == '\\' || *p == '/')
        {
            *p = 0;
            CreateDirectoryA( tmp, NULL );
            *p = '\\';
        }
    }
    CreateDirectoryA( tmp, NULL );
}

/* ------------------------------------------------------------------
 * Record 0x145F41020: Display
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XDisplayTryEnableHdrMode( void *self, uint32_t *mode, void *metadata )
{
    TRACE( "(%p, %p)\n", mode, metadata );
    if (mode) *mode = 0; /* XDisplayHdrModeResult_Unknown / SDR */
    return S_OK;
}

static const void * const display_vtable[] =
{
    xgri_QueryInterface,          /* +0x00 */
    xgri_AddRef,                  /* +0x08 */
    xgri_Release,                 /* +0x10 */
    xgri_stub_ok,                 /* +0x18 */
    vt_XDisplayTryEnableHdrMode,  /* +0x20 */
    xgri_stub_ok,                 /* +0x28 */
};
xgri_iface g_iface_display = { display_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41050: Feature
 * ------------------------------------------------------------------ */

static bool WINAPI vt_XGameRuntimeIsFeatureAvailable( void *self, uint32_t feature )
{
    TRACE( "(feature=%u)\n", feature );
    return true;
}

static const void * const feature_vtable[] =
{
    xgri_QueryInterface,              /* +0x00 */
    xgri_AddRef,                      /* +0x08 */
    xgri_Release,                     /* +0x10 */
    vt_XGameRuntimeIsFeatureAvailable,/* +0x18 */
    xgri_stub_ok,                     /* +0x20 */
};
xgri_iface g_iface_feature = { feature_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41060: GameEvent
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XGameEventWrite( void *self, void *user, const char *name, const char *dims, const char *meas )
{
    TRACE( "(name=%s)\n", debugstr_a(name) );
    return S_OK;
}

static const void * const gameevent_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XGameEventWrite,
    xgri_stub_ok,
};
xgri_iface g_iface_gameevent = { gameevent_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41070: Launch
 * ------------------------------------------------------------------ */

static const void * const launch_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    xgri_stub_ok, /* +0x18 */
    xgri_stub_ok, /* +0x20 XLaunchNewGame */
    xgri_stub_ok,
};
xgri_iface g_iface_launch = { launch_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41090: AppBroadcast / LaunchUri / DisplayTimeout
 * ------------------------------------------------------------------ */

static const void * const appbroadcast_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    xgri_stub_ok, /* +0x18 XLaunchUri */
    xgri_stub_ok, /* +0x20 XAppBroadcastShowUI */
    xgri_stub_ok, /* +0x28 XDisplayCloseTimeoutDeferralHandle */
    xgri_stub_ok,
};
xgri_iface g_iface_appbroadcast = { appbroadcast_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F410E0: System Analytics
 * Note: returns XSystemAnalyticsInfo (144 bytes) by value -> hidden sret in RDX!
 * ------------------------------------------------------------------ */

static XSystemAnalyticsInfo * WINAPI vt_XSystemGetAnalyticsInfo( void *self, XSystemAnalyticsInfo *out )
{
    TRACE( "(out=%p)\n", out );
    if (out)
    {
        memset( out, 0, sizeof(*out) );
        out->osVersion.major = 10;
        out->osVersion.minor = 0;
        out->osVersion.build = 26100;
        out->osVersion.revision = 7901;
        out->hostingOsVersion = out->osVersion;
        lstrcpynA( out->family, "Windows.Xbox", sizeof(out->family) );
        lstrcpynA( out->form, "Xbox Series X", sizeof(out->form) );
    }
    return out;
}

static const void * const analytics_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XSystemGetAnalyticsInfo, /* +0x18 */
    xgri_stub_ok,
};
xgri_iface g_iface_analytics = { analytics_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F410F0: System ConsoleId / AppSpecificDeviceId
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XSystemGetConsoleId( void *self, size_t size, char *buf, size_t *used )
{
    static const char id[] = "WINE0001.00000001.00000001.00000001.01";
    size_t len = sizeof(id);
    if (used) *used = len;
    if (!buf || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, id, len );
    return S_OK;
}

static HRESULT WINAPI vt_XSystemGetXboxLiveSandboxId( void *self, size_t size, char *buf, size_t *used )
{
    static const char sandbox[] = "RETAIL";
    size_t len = sizeof(sandbox);
    if (used) *used = len;
    if (!buf || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, sandbox, len );
    return S_OK;
}

static HRESULT WINAPI vt_XSystemGetAppSpecificDeviceId( void *self, size_t size, char *buf, size_t *used )
{
    static const char id[] = "WineGameOS-AppSpecificDeviceId-0001";
    size_t len = sizeof(id);
    if (used) *used = len;
    if (!buf || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, id, len );
    return S_OK;
}

static const void * const sysid_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XSystemGetConsoleId,           /* +0x18 */
    vt_XSystemGetXboxLiveSandboxId,   /* +0x20 */
    vt_XSystemGetAppSpecificDeviceId, /* +0x28 */
    xgri_stub_ok,
};
xgri_iface g_iface_sysid = { sysid_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41110: XUser (Offline single local user)
 * ------------------------------------------------------------------ */

struct xuser_obj
{
    LONG     ref;
    uint64_t xuid;
    uint64_t local_id;
    char     gamertag[32];
};

static struct xuser_obj g_offline_user = { 1, 0x0009000001234567ull, 1ull, "WinePlayer" };

static HRESULT WINAPI vt_XUserDuplicateHandle( void *self, struct xuser_obj *u, struct xuser_obj **out )
{
    if (!out) return E_POINTER;
    *out = u ? u : &g_offline_user;
    InterlockedIncrement( &(*out)->ref );
    return S_OK;
}

static void WINAPI vt_XUserCloseHandle( void *self, struct xuser_obj *u )
{
    if (u && u != &g_offline_user) InterlockedDecrement( &u->ref );
}

static int32_t WINAPI vt_XUserCompare( void *self, struct xuser_obj *a, struct xuser_obj *b )
{
    return (a == b) ? 0 : (a < b ? -1 : 1);
}

static HRESULT WINAPI vt_XUserAddAsync( void *self, uint32_t options, XAsyncBlock *async )
{
    struct xuser_obj *u = &g_offline_user;
    TRACE( "(options=%#x, async=%p)\n", options, async );
    return xasync_complete_immediate( async, (const void *)vt_XUserAddAsync, "XUserAddAsync",
                                      S_OK, &u, sizeof(u) );
}

static HRESULT WINAPI vt_XUserAddResult( void *self, XAsyncBlock *async, struct xuser_obj **out )
{
    if (!out) return E_POINTER;
    *out = &g_offline_user;
    return xasync_get_result_internal( async, (const void *)vt_XUserAddAsync, sizeof(*out), out, NULL );
}

static HRESULT WINAPI vt_XUserGetLocalId( void *self, struct xuser_obj *u, uint64_t *id )
{
    if (!id) return E_POINTER;
    *id = u ? u->local_id : g_offline_user.local_id;
    return S_OK;
}

static HRESULT WINAPI vt_XUserFindUserByLocalId( void *self, uint64_t id, struct xuser_obj **out )
{
    if (!out) return E_POINTER;
    *out = &g_offline_user;
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetId( void *self, struct xuser_obj *u, uint64_t *xuid )
{
    if (!xuid) return E_POINTER;
    *xuid = u ? u->xuid : g_offline_user.xuid;
    return S_OK;
}

static HRESULT WINAPI vt_XUserFindUserById( void *self, uint64_t xuid, struct xuser_obj **out )
{
    if (!out) return E_POINTER;
    *out = &g_offline_user;
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetIsGuest( void *self, struct xuser_obj *u, bool *is_guest )
{
    if (is_guest) *is_guest = false;
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetState( void *self, struct xuser_obj *u, uint32_t *state )
{
    if (state) *state = 0; /* XUserState_SignedIn */
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetGamertag( void *self, struct xuser_obj *u, uint32_t component,
                                           size_t size, char *buf, size_t *used )
{
    const char *tag = u ? u->gamertag : g_offline_user.gamertag;
    size_t len = strlen( tag ) + 1;
    if (used) *used = len;
    if (!buf || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, tag, len );
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetAgeGroup( void *self, struct xuser_obj *u, uint32_t *age )
{
    if (age) *age = 3; /* XUserAgeGroup_Adult */
    return S_OK;
}

static HRESULT WINAPI vt_XUserCheckPrivilege( void *self, struct xuser_obj *u, uint32_t opts,
                                              uint32_t priv, bool *has_priv, uint32_t *reason )
{
    if (has_priv) *has_priv = true;
    if (reason) *reason = 0;
    return S_OK;
}

static HRESULT WINAPI vt_XUserResolvePrivilegeWithUiAsync( void *self, struct xuser_obj *u, uint32_t opts,
                                                           uint32_t priv, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XUserResolvePrivilegeWithUiAsync,
                                      "XUserResolvePrivilegeWithUiAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XUserResolvePrivilegeWithUiResult( void *self, XAsyncBlock *async )
{
    return xasync_get_status_internal( async, true );
}

static HRESULT WINAPI vt_XUserGetTokenAndSignatureAsync( void *self, struct xuser_obj *u, uint32_t opts,
                                                          const char *method, const char *url,
                                                          size_t hdr_cnt, const void *hdrs,
                                                          size_t body_sz, const void *body, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XUserGetTokenAndSignatureAsync,
                                      "XUserGetTokenAndSignatureAsync", E_FAIL, NULL, 0 );
}

static HRESULT WINAPI vt_XUserRegisterForChangeEvent( void *self, XTaskQueueHandle q, void *ctx,
                                                      void *cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static bool WINAPI vt_XUserUnregisterForChangeEvent( void *self, XTaskQueueRegistrationToken tok, bool wait )
{
    return true;
}

static const void * const users_vtable[] =
{
    xgri_QueryInterface,                       /* +0x00 */
    xgri_AddRef,                               /* +0x08 */
    xgri_Release,                              /* +0x10 */
    vt_XUserDuplicateHandle,                   /* +0x18 */
    vt_XUserCloseHandle,                       /* +0x20 */
    vt_XUserCompare,                           /* +0x28 */
    xgri_stub_ok,                              /* +0x30 */
    vt_XUserAddAsync,                          /* +0x38 */
    vt_XUserAddResult,                         /* +0x40 */
    vt_XUserGetLocalId,                        /* +0x48 */
    vt_XUserFindUserByLocalId,                 /* +0x50 */
    vt_XUserGetId,                             /* +0x58 */
    vt_XUserFindUserById,                      /* +0x60 */
    vt_XUserGetIsGuest,                        /* +0x68 */
    vt_XUserGetState,                          /* +0x70 */
    vt_XUserGetGamertag,                       /* +0x78 */
    xgri_stub_ok,                              /* +0x80 */
    xgri_stub_ok,                              /* +0x88 */
    xgri_stub_ok,                              /* +0x90 */
    vt_XUserGetAgeGroup,                       /* +0x98 */
    vt_XUserCheckPrivilege,                    /* +0xA0 */
    vt_XUserResolvePrivilegeWithUiAsync,       /* +0xA8 */
    vt_XUserResolvePrivilegeWithUiResult,      /* +0xB0 */
    vt_XUserGetTokenAndSignatureAsync,         /* +0xB8 */
    xgri_stub_ok,                              /* +0xC0 */
    xgri_stub_ok,                              /* +0xC8 */
    xgri_stub_ok,                              /* +0xD0 */
    xgri_stub_ok,                              /* +0xD8 */
    xgri_stub_ok,                              /* +0xE0 */
    xgri_stub_ok,                              /* +0xE8 */
    xgri_stub_ok,                              /* +0xF0 */
    xgri_stub_ok,                              /* +0xF8 */
    xgri_stub_ok,                              /* +0x100 */
    vt_XUserRegisterForChangeEvent,            /* +0x108 */
    vt_XUserUnregisterForChangeEvent,          /* +0x110 */
    xgri_stub_ok,
};
xgri_iface g_iface_users = { users_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F410A0: XGameSave (Filesystem-backed)
 * ------------------------------------------------------------------ */

struct xgs_provider
{
    char root_dir[MAX_PATH];
};

struct xgs_container
{
    char dir[MAX_PATH];
    char name[128];
};

struct xgs_update
{
    struct xgs_container *container;
};

static HRESULT WINAPI vt_XGameSaveInitializeProviderAsync( void *self, void *user, const char *scid,
                                                           bool sync_on_demand, XAsyncBlock *async )
{
    struct xgs_provider *prov = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*prov) );
    char local_app[MAX_PATH];

    if (!prov) return E_OUTOFMEMORY;
    if (!GetEnvironmentVariableA( "LOCALAPPDATA", local_app, sizeof(local_app) ))
        lstrcpynA( local_app, "C:\\users\\Public", sizeof(local_app) );
    snprintf( prov->root_dir, sizeof(prov->root_dir), "%s\\WineGameOS\\Saves\\%s",
              local_app, (scid && *scid) ? scid : "default" );
    ensure_dir_a( prov->root_dir );
    TRACE( "GameSave provider root: %s\n", prov->root_dir );

    return xasync_complete_immediate( async, (const void *)vt_XGameSaveInitializeProviderAsync,
                                      "XGameSaveInitializeProviderAsync", S_OK, &prov, sizeof(prov) );
}

static HRESULT WINAPI vt_XGameSaveInitializeProviderResult( void *self, XAsyncBlock *async,
                                                            struct xgs_provider **out )
{
    if (!out) return E_POINTER;
    return xasync_get_result_internal( async, (const void *)vt_XGameSaveInitializeProviderAsync,
                                       sizeof(*out), out, NULL );
}

static void WINAPI vt_XGameSaveCloseProvider( void *self, struct xgs_provider *prov )
{
    HeapFree( GetProcessHeap(), 0, prov );
}

static HRESULT WINAPI vt_XGameSaveGetRemainingQuotaAsync( void *self, struct xgs_provider *prov, XAsyncBlock *async )
{
    int64_t quota = 256ll * 1024 * 1024;
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveGetRemainingQuotaAsync,
                                      "XGameSaveGetRemainingQuotaAsync", S_OK, &quota, sizeof(quota) );
}

static HRESULT WINAPI vt_XGameSaveGetRemainingQuotaResult( void *self, XAsyncBlock *async, int64_t *quota )
{
    if (!quota) return E_POINTER;
    return xasync_get_result_internal( async, (const void *)vt_XGameSaveGetRemainingQuotaAsync,
                                       sizeof(*quota), quota, NULL );
}

static HRESULT WINAPI vt_XGameSaveDeleteContainerAsync( void *self, struct xgs_provider *prov,
                                                        const char *name, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveDeleteContainerAsync,
                                      "XGameSaveDeleteContainerAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XGameSaveDeleteContainerResult( void *self, XAsyncBlock *async )
{
    return xasync_get_status_internal( async, true );
}

static HRESULT WINAPI vt_XGameSaveCreateContainer( void *self, struct xgs_provider *prov,
                                                   const char *name, struct xgs_container **out )
{
    struct xgs_container *c;
    if (!prov || !name || !out) return E_INVALIDARG;
    c = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c) );
    if (!c) return E_OUTOFMEMORY;
    lstrcpynA( c->name, name, sizeof(c->name) );
    snprintf( c->dir, sizeof(c->dir), "%s\\%s", prov->root_dir, name );
    ensure_dir_a( c->dir );
    *out = c;
    return S_OK;
}

static void WINAPI vt_XGameSaveCloseContainer( void *self, struct xgs_container *c )
{
    HeapFree( GetProcessHeap(), 0, c );
}

static HRESULT WINAPI vt_XGameSaveCreateUpdate( void *self, struct xgs_container *c,
                                                const char *display_name, struct xgs_update **out )
{
    struct xgs_update *u;
    if (!c || !out) return E_INVALIDARG;
    u = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*u) );
    if (!u) return E_OUTOFMEMORY;
    u->container = c;
    *out = u;
    return S_OK;
}

static void WINAPI vt_XGameSaveCloseUpdate( void *self, struct xgs_update *u )
{
    HeapFree( GetProcessHeap(), 0, u );
}

static HRESULT WINAPI vt_XGameSaveSubmitBlobWrite( void *self, struct xgs_update *u,
                                                   const char *blob_name, const BYTE *data, size_t size )
{
    char path[MAX_PATH];
    HANDLE f;
    DWORD written = 0;

    if (!u || !u->container || !blob_name) return E_INVALIDARG;
    snprintf( path, sizeof(path), "%s\\%s", u->container->dir, blob_name );
    f = CreateFileA( path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    if (f == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32( GetLastError() );
    if (size && data) WriteFile( f, data, (DWORD)size, &written, NULL );
    CloseHandle( f );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveSubmitUpdateAsync( void *self, struct xgs_update *u, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveSubmitUpdateAsync,
                                      "XGameSaveSubmitUpdateAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XGameSaveSubmitUpdateResult( void *self, XAsyncBlock *async )
{
    return xasync_get_status_internal( async, true );
}

static const void * const gamesave_vtable[] =
{
    xgri_QueryInterface,                       /* +0x00 */
    xgri_AddRef,                               /* +0x08 */
    xgri_Release,                              /* +0x10 */
    xgri_stub_ok,                              /* +0x18 */
    vt_XGameSaveInitializeProviderAsync,       /* +0x20 */
    vt_XGameSaveInitializeProviderResult,      /* +0x28 */
    vt_XGameSaveCloseProvider,                 /* +0x30 */
    xgri_stub_ok,                              /* +0x38 */
    vt_XGameSaveGetRemainingQuotaAsync,        /* +0x40 */
    vt_XGameSaveGetRemainingQuotaResult,       /* +0x48 */
    xgri_stub_ok,                              /* +0x50 */
    vt_XGameSaveDeleteContainerAsync,          /* +0x58 */
    vt_XGameSaveDeleteContainerResult,         /* +0x60 */
    xgri_stub_ok,                              /* +0x68 XGameSaveGetContainerInfo */
    xgri_stub_ok,                              /* +0x70 XGameSaveEnumerateContainerInfo */
    xgri_stub_ok,                              /* +0x78 */
    vt_XGameSaveCreateContainer,               /* +0x80 */
    vt_XGameSaveCloseContainer,                /* +0x88 */
    xgri_stub_ok,                              /* +0x90 */
    xgri_stub_ok,                              /* +0x98 XGameSaveEnumerateBlobInfoByName */
    xgri_stub_ok,                              /* +0xA0 XGameSaveReadBlobData */
    xgri_stub_ok,                              /* +0xA8 XGameSaveReadBlobDataAsync */
    xgri_stub_ok,                              /* +0xB0 XGameSaveReadBlobDataResult */
    vt_XGameSaveCreateUpdate,                  /* +0xB8 */
    vt_XGameSaveCloseUpdate,                   /* +0xC0 */
    vt_XGameSaveSubmitBlobWrite,               /* +0xC8 */
    xgri_stub_ok,                              /* +0xD0 */
    xgri_stub_ok,                              /* +0xD8 */
    vt_XGameSaveSubmitUpdateAsync,             /* +0xE0 */
    vt_XGameSaveSubmitUpdateResult,            /* +0xE8 */
    xgri_stub_ok,
};
xgri_iface g_iface_gamesave = { gamesave_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F410C0: XGameUi
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XGameUiCompleteCancelAsync( void *self, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XGameUiCompleteCancelAsync,
                                      "XGameUiAsync", S_OK, NULL, 0 );
}

static const void * const gameui_vtable[] =
{
    xgri_QueryInterface,          /* +0x00 */
    xgri_AddRef,                  /* +0x08 */
    xgri_Release,                 /* +0x10 */
    xgri_stub_ok,                 /* +0x18 */
    xgri_stub_ok,                 /* +0x20 */
    xgri_stub_ok,                 /* +0x28 */
    xgri_stub_ok,                 /* +0x30 */
    vt_XGameUiCompleteCancelAsync,/* +0x38 XGameUiShowPlayerProfileCardAsync */
    xgri_stub_ok,                 /* +0x40 XGameUiShowPlayerProfileCardResult */
    xgri_stub_ok,                 /* +0x48 */
    xgri_stub_ok,                 /* +0x50 */
    xgri_stub_ok,                 /* +0x58 */
    xgri_stub_ok,                 /* +0x60 */
    xgri_stub_ok,                 /* +0x68 */
    xgri_stub_ok,                 /* +0x70 */
    xgri_stub_ok,                 /* +0x78 */
    xgri_stub_ok,                 /* +0x80 */
    xgri_stub_ok,                 /* +0x88 XGameUiShowTextEntryAsync */
    xgri_stub_ok,                 /* +0x90 */
    xgri_stub_ok,                 /* +0x98 XGameUiShowTextEntryResult */
    xgri_stub_ok,
};
xgri_iface g_iface_gameui = { gameui_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41130: Speech / PLS / AppCapture
 * ------------------------------------------------------------------ */

static const void * const speech_vtable[] =
{
    xgri_QueryInterface, /* +0x00 */
    xgri_AddRef,         /* +0x08 */
    xgri_Release,        /* +0x10 */
    xgri_stub_ok,        /* +0x18 */
    xgri_stub_ok,        /* +0x20 */
    xgri_stub_ok,        /* +0x28 */
    xgri_stub_ok,        /* +0x30 */
    xgri_stub_ok,        /* +0x38 */
    xgri_stub_ok,        /* +0x40 XPersistentLocalStorageMountForPackage */
    xgri_stub_ok,        /* +0x48 XSpeechSynthesizerCreate */
    xgri_stub_ok,        /* +0x50 XSpeechSynthesizerCloseHandle */
    xgri_stub_ok,        /* +0x58 XAppCaptureGetVideoCaptureSettings */
    xgri_stub_ok,        /* +0x60 XSpeechSynthesizerSetCustomVoice */
    xgri_stub_ok,        /* +0x68 XSpeechSynthesizerCreateStreamFromText */
    xgri_stub_ok,        /* +0x70 XAppCaptureCloseLocalStream */
    xgri_stub_ok,        /* +0x78 XSpeechSynthesizerGetStreamDataSize */
    xgri_stub_ok,        /* +0x80 XSpeechSynthesizerGetStreamData */
    xgri_stub_ok,        /* +0x88 */
    xgri_stub_ok,        /* +0x90 */
    xgri_stub_ok,        /* +0x98 */
    xgri_stub_ok,        /* +0xA0 */
    xgri_stub_ok,        /* +0xA8 XSpeechSynthesizerCreateStreamFromSsml */
    xgri_stub_ok,
};
xgri_iface g_iface_speech = { speech_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41150: XPackage
 * ------------------------------------------------------------------ */

struct xpkg_progress
{
    uint64_t totalBytes;
    uint64_t installedBytes;
    uint64_t launchBytes;
    bool     launchable;
    bool     completed;
};

static HRESULT WINAPI vt_XPackageGetCurrentProcessPackageIdentifier( void *self, size_t size, char *buf )
{
    char id[256];
    size_t len;
    get_package_identity_a( id, sizeof(id) );
    len = strlen( id ) + 1;
    if (!buf || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, id, len );
    return S_OK;
}

static bool WINAPI vt_XPackageIsPackagedProcess( void *self )
{
    return true;
}

static HRESULT WINAPI vt_XPackageCreateInstallationMonitor( void *self, const char *pkg_id,
                                                            uint32_t sel_cnt, const void *sels,
                                                            uint32_t min_update_ms, XTaskQueueHandle q,
                                                            void **out )
{
    if (!out) return E_POINTER;
    *out = (void *)0x504B4701;
    return S_OK;
}

static void WINAPI vt_XPackageCloseInstallationMonitorHandle( void *self, void *h )
{
}

static void WINAPI vt_XPackageGetInstallationProgress( void *self, void *h, struct xpkg_progress *prog )
{
    if (!prog) return;
    prog->totalBytes = 1024ull * 1024 * 1024;
    prog->installedBytes = prog->totalBytes;
    prog->launchBytes = prog->totalBytes;
    prog->launchable = true;
    prog->completed = true;
}

static HRESULT WINAPI vt_XPackageRegisterInstallationProgressChanged( void *self, void *h, void *ctx,
                                                                      void *cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static HRESULT WINAPI vt_XPackageFindChunkAvailability( void *self, const char *pkg_id,
                                                        uint32_t sel_cnt, const void *sels, uint32_t *avail )
{
    if (avail) *avail = 0; /* XPackageChunkAvailability_Ready */
    return S_OK;
}

static HRESULT WINAPI vt_XPackageGetMountPath( void *self, void *mount, size_t size, char *path )
{
    char dir[MAX_PATH];
    size_t len;
    get_exe_dir_a( dir, sizeof(dir) );
    len = strlen( dir ) + 1;
    if (!path || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( path, dir, len );
    return S_OK;
}

static void WINAPI vt_XPackageCloseMountHandle( void *self, void *mount )
{
}

static HRESULT WINAPI vt_XPackageEnumeratePackages( void *self, uint32_t kind, uint32_t scope,
                                                    void *ctx, void *cb )
{
    return S_OK;
}

static const void * const package_vtable[] =
{
    xgri_QueryInterface,                         /* +0x00 */
    xgri_AddRef,                                 /* +0x08 */
    xgri_Release,                                /* +0x10 */
    vt_XPackageGetCurrentProcessPackageIdentifier,/* +0x18 */
    vt_XPackageIsPackagedProcess,                /* +0x20 */
    vt_XPackageCreateInstallationMonitor,        /* +0x28 */
    vt_XPackageCloseInstallationMonitorHandle,   /* +0x30 */
    vt_XPackageGetInstallationProgress,          /* +0x38 */
    xgri_stub_ok,                                /* +0x40 */
    vt_XPackageRegisterInstallationProgressChanged,/* +0x48 */
    xgri_stub_ok,                                /* +0x50 */
    xgri_stub_ok,                                /* +0x58 */
    vt_XPackageFindChunkAvailability,            /* +0x60 */
    xgri_stub_ok,                                /* +0x68 */
    xgri_stub_ok,                                /* +0x70 XPackageChangeChunkInstallOrder */
    xgri_stub_ok,                                /* +0x78 */
    xgri_stub_ok,                                /* +0x80 XPackageInstallChunksAsync */
    xgri_stub_ok,                                /* +0x88 */
    xgri_stub_ok,                                /* +0x90 XPackageEstimateDownloadSize */
    xgri_stub_ok,                                /* +0x98 XPackageUninstallChunks */
    xgri_stub_ok,                                /* +0xA0 */
    xgri_stub_ok,                                /* +0xA8 */
    xgri_stub_ok,                                /* +0xB0 */
    xgri_stub_ok,                                /* +0xB8 */
    xgri_stub_ok,                                /* +0xC0 */
    vt_XPackageGetMountPath,                     /* +0xC8 */
    vt_XPackageCloseMountHandle,                 /* +0xD0 */
    xgri_stub_ok,                                /* +0xD8 */
    xgri_stub_ok,                                /* +0xE0 */
    xgri_stub_ok,                                /* +0xE8 */
    xgri_stub_ok,                                /* +0xF0 */
    xgri_stub_ok,                                /* +0xF8 */
    xgri_stub_ok,                                /* +0x100 */
    xgri_stub_ok,                                /* +0x108 */
    xgri_stub_ok,                                /* +0x110 XPackageUninstallPackage */
    xgri_stub_ok,                                /* +0x118 */
    xgri_stub_ok,                                /* +0x120 */
    xgri_stub_ok,                                /* +0x128 XGameUiTextEntryGetExtents */
    xgri_stub_ok,                                /* +0x130 */
    vt_XPackageEnumeratePackages,                /* +0x138 */
    xgri_stub_ok,
};
xgri_iface g_iface_package = { package_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41170: XNetworking
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XNetworkingGetConnectivityHint( void *self, uint32_t *hint )
{
    if (hint) memset( hint, 0, 24 ); /* offline / None */
    return S_OK;
}

static HRESULT WINAPI vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync( void *self, XAsyncBlock *async )
{
    uint16_t port = 3074;
    return xasync_complete_immediate( async, (const void *)vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync,
                                      "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync",
                                      S_OK, &port, sizeof(port) );
}

static HRESULT WINAPI vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortResult( void *self, XAsyncBlock *async,
                                                                                 uint16_t *port )
{
    if (!port) return E_POINTER;
    *port = 3074;
    return xasync_get_result_internal( async, (const void *)vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync,
                                       sizeof(*port), port, NULL );
}

static HRESULT WINAPI vt_XNetworkingRegisterConnectivityHintChanged( void *self, XTaskQueueHandle q, void *ctx,
                                                                     void *cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static bool WINAPI vt_XNetworkingUnregisterConnectivityHintChanged( void *self, XTaskQueueRegistrationToken tok, bool wait )
{
    return true;
}

static const void * const networking_vtable[] =
{
    xgri_QueryInterface,                                             /* +0x00 */
    xgri_AddRef,                                                     /* +0x08 */
    xgri_Release,                                                    /* +0x10 */
    vt_XNetworkingGetConnectivityHint,                               /* +0x18 */
    vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync,        /* +0x20 */
    vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortResult,       /* +0x28 */
    xgri_stub_ok,                                                    /* +0x30 */
    xgri_stub_ok,                                                    /* +0x38 */
    xgri_stub_ok,                                                    /* +0x40 */
    xgri_stub_ok,                                                    /* +0x48 */
    xgri_stub_ok,                                                    /* +0x50 */
    xgri_stub_ok,                                                    /* +0x58 */
    xgri_stub_ok,                                                    /* +0x60 */
    xgri_stub_ok,                                                    /* +0x68 */
    xgri_stub_ok,                                                    /* +0x70 XNetworkingVerifyServerCertificate */
    xgri_stub_ok,                                                    /* +0x78 */
    vt_XNetworkingRegisterConnectivityHintChanged,                   /* +0x80 */
    vt_XNetworkingUnregisterConnectivityHintChanged,                 /* +0x88 */
    xgri_stub_ok,
};
xgri_iface g_iface_networking = { networking_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F41190: XStore (Valid offline license)
 * ------------------------------------------------------------------ */

struct xstore_game_license
{
    char     skuStoreId[18];
    bool     isActive;
    bool     isTrialOwnedByThisUser;
    bool     isDiscLicense;
    bool     isTrial;
    uint32_t trialTimeRemainingInSeconds;
    char     trialUniqueId[64];
    int64_t  expirationDate;
};

static HRESULT WINAPI vt_XStoreCreateContext( void *self, void *user, void **out )
{
    if (!out) return E_POINTER;
    *out = (void *)0x53545201;
    return S_OK;
}

static void WINAPI vt_XStoreCloseContextHandle( void *self, void *ctx )
{
}

static bool WINAPI vt_XStoreIsLicenseValid( void *self, void *lic )
{
    return true;
}

static void WINAPI vt_XStoreCloseLicenseHandle( void *self, void *lic )
{
}

static HRESULT WINAPI vt_XStoreQueryGameLicenseAsync( void *self, void *ctx, XAsyncBlock *async )
{
    struct xstore_game_license lic;
    memset( &lic, 0, sizeof(lic) );
    lstrcpynA( lic.skuStoreId, "0001", sizeof(lic.skuStoreId) );
    lic.isActive = true;
    lic.isTrial = false;
    lic.expirationDate = 0x7fffffffffffffffll;
    return xasync_complete_immediate( async, (const void *)vt_XStoreQueryGameLicenseAsync,
                                      "XStoreQueryGameLicenseAsync", S_OK, &lic, sizeof(lic) );
}

static HRESULT WINAPI vt_XStoreQueryGameLicenseResult( void *self, XAsyncBlock *async,
                                                       struct xstore_game_license *lic )
{
    if (!lic) return E_POINTER;
    return xasync_get_result_internal( async, (const void *)vt_XStoreQueryGameLicenseAsync,
                                       sizeof(*lic), lic, NULL );
}

static HRESULT WINAPI vt_XStoreAcquireLicenseForPackageAsync( void *self, void *ctx, const char *pkg_id,
                                                              XAsyncBlock *async )
{
    void *lic = (void *)0x4C494301;
    return xasync_complete_immediate( async, (const void *)vt_XStoreAcquireLicenseForPackageAsync,
                                      "XStoreAcquireLicenseForPackageAsync", S_OK, &lic, sizeof(lic) );
}

static HRESULT WINAPI vt_XStoreAcquireLicenseForPackageResult( void *self, XAsyncBlock *async, void **lic )
{
    if (!lic) return E_POINTER;
    *lic = (void *)0x4C494301;
    return xasync_get_result_internal( async, (const void *)vt_XStoreAcquireLicenseForPackageAsync,
                                       sizeof(*lic), lic, NULL );
}

static HRESULT WINAPI vt_XStoreRegisterLicenseEvent( void *self, void *ctx, XTaskQueueHandle q, void *user_ctx,
                                                     void *cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static bool WINAPI vt_XStoreUnregisterLicenseEvent( void *self, void *ctx, XTaskQueueRegistrationToken tok, bool wait )
{
    return true;
}

static const void * const store_vtable[] =
{
    xgri_QueryInterface,                    /* +0x00 */
    xgri_AddRef,                            /* +0x08 */
    xgri_Release,                           /* +0x10 */
    vt_XStoreCreateContext,                 /* +0x18 */
    vt_XStoreCloseContextHandle,            /* +0x20 */
    xgri_stub_ok,                           /* +0x28 */
    xgri_stub_ok,                           /* +0x30 */
    xgri_stub_ok,                           /* +0x38 */
    xgri_stub_ok,                           /* +0x40 */
    xgri_stub_ok,                           /* +0x48 */
    xgri_stub_ok,                           /* +0x50 */
    xgri_stub_ok,                           /* +0x58 */
    xgri_stub_ok,                           /* +0x60 */
    xgri_stub_ok,                           /* +0x68 */
    xgri_stub_ok,                           /* +0x70 */
    xgri_stub_ok,                           /* +0x78 */
    xgri_stub_ok,                           /* +0x80 */
    xgri_stub_ok,                           /* +0x88 */
    xgri_stub_ok,                           /* +0x90 */
    xgri_stub_ok,                           /* +0x98 */
    vt_XStoreAcquireLicenseForPackageAsync, /* +0xA0 */
    vt_XStoreAcquireLicenseForPackageResult,/* +0xA8 */
    vt_XStoreIsLicenseValid,                /* +0xB0 */
    vt_XStoreCloseLicenseHandle,            /* +0xB8 */
    xgri_stub_ok,                           /* +0xC0 */
    xgri_stub_ok,                           /* +0xC8 */
    xgri_stub_ok,                           /* +0xD0 */
    xgri_stub_ok,                           /* +0xD8 */
    vt_XStoreQueryGameLicenseAsync,         /* +0xE0 */
    vt_XStoreQueryGameLicenseResult,        /* +0xE8 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0xF0..+0x118 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x120..+0x148 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x150..+0x178 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x180..+0x1A8 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x1B0..+0x1D8 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x1E0..+0x208 */
    vt_XStoreRegisterLicenseEvent,          /* +0x210 */
    vt_XStoreUnregisterLicenseEvent,        /* +0x218 */
    vt_XStoreRegisterLicenseEvent,          /* +0x220 */
    vt_XStoreUnregisterLicenseEvent,        /* +0x228 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x230..+0x258 */
};
xgri_iface g_iface_store = { store_vtable };

/* ------------------------------------------------------------------
 * Record 0x145F411C0 & 0x145F411E0: AppCapture & GameActivation
 * ------------------------------------------------------------------ */

static const void * const appcapture_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    xgri_stub_ok,
    xgri_stub_ok,
    xgri_stub_ok, /* +0x28 XAppCaptureTakeScreenshot */
    xgri_stub_ok,
};
xgri_iface g_iface_appcapture = { appcapture_vtable };

static const void * const activation_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    xgri_stub_ok,
    xgri_stub_ok,
    xgri_stub_ok, /* +0x28 XGameActivationAcceptPendingInvite */
    xgri_stub_ok,
};
xgri_iface g_iface_activation = { activation_vtable };
