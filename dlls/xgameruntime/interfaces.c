/*
 * Xbox Game Runtime subsystem interfaces (System, Package, User, GameSave,
 * Store, Networking, Display, Speech, GameUI, AppCapture, Storage, Activation)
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

/* GDK documented HRESULTs */
#define E_GAMEUSER_DEFERRAL_NOT_AVAILABLE ((HRESULT)0x89245103)
#define E_GAMEUSER_USER_NOT_FOUND         ((HRESULT)0x89245104)
#define E_GAMEUSER_FAILED_TO_GET_TOKEN    ((HRESULT)0x89245111)
#define E_GS_INVALID_CONTAINER_NAME       ((HRESULT)0x80830001)
#define E_GS_BUFFER_TOO_SMALL             ((HRESULT)0x80830007)
#define E_GS_BLOB_NOT_FOUND               ((HRESULT)0x80830008)
#define E_XNET_UNREACHABLE                ((HRESULT)0x800704CF)

/* ------------------------------------------------------------------
 * Helpers: read registry strings, parse MicrosoftGame.Config, dirs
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

struct title_config
{
    BOOL     loaded;
    uint32_t title_id;
    uint64_t storage_bytes;
    char     store_id[32];
    char     package_id[256];
};

static struct title_config g_title_cfg;

static BOOL extract_xml_tag( const char *xml, const char *open_tag, const char *close_tag,
                             char *out, size_t out_size )
{
    const char *s = strstr( xml, open_tag );
    const char *e;
    size_t len;
    if (!s) return FALSE;
    s += strlen( open_tag );
    e = strstr( s, close_tag );
    if (!e || e <= s) return FALSE;
    len = (size_t)(e - s);
    if (len >= out_size) len = out_size - 1;
    memcpy( out, s, len );
    out[len] = 0;
    return TRUE;
}

static BOOL extract_xml_attr( const char *xml, const char *tag, const char *attr,
                              char *out, size_t out_size )
{
    const char *t = strstr( xml, tag );
    const char *end, *a, *q;
    size_t len;
    if (!t) return FALSE;
    end = strchr( t, '>' );
    if (!end) return FALSE;
    a = strstr( t, attr );
    if (!a || a >= end) return FALSE;
    a += strlen( attr );
    q = strchr( a, '"' );
    if (!q || q >= end) return FALSE;
    len = (size_t)(q - a);
    if (len >= out_size) len = out_size - 1;
    memcpy( out, a, len );
    out[len] = 0;
    return TRUE;
}

static const struct title_config *get_title_config(void)
{
    char dir[MAX_PATH], path[MAX_PATH];
    HANDLE f;
    char buf[16384];
    DWORD read_bytes = 0;

    if (g_title_cfg.loaded) return &g_title_cfg;

    g_title_cfg.title_id = 0x7FF60001u;
    g_title_cfg.storage_bytes = 2048ull * 1024 * 1024;
    lstrcpynA( g_title_cfg.store_id, "9WINE0000001", sizeof(g_title_cfg.store_id) );
    if (!read_reg_string_a( HKEY_LOCAL_MACHINE, "Software\\Microsoft\\GameCore\\AppInfo",
                            "PackageIdentity", g_title_cfg.package_id, sizeof(g_title_cfg.package_id) ))
    {
        lstrcpynA( g_title_cfg.package_id, "WineGameOS.Title_1.0.0.0_neutral__wine000000000",
                   sizeof(g_title_cfg.package_id) );
    }

    get_exe_dir_a( dir, sizeof(dir) );
    snprintf( path, sizeof(path), "%sMicrosoftGame.Config", dir );
    f = CreateFileA( path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
    if (f == INVALID_HANDLE_VALUE)
    {
        snprintf( path, sizeof(path), "%sMicrosoftGame.config", dir );
        f = CreateFileA( path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
    }
    if (f != INVALID_HANDLE_VALUE)
    {
        if (ReadFile( f, buf, sizeof(buf) - 1, &read_bytes, NULL ) && read_bytes > 0)
        {
            char tmp[128], name[128], ver[64];
            buf[read_bytes] = 0;
            if (extract_xml_tag( buf, "<TitleId>", "</TitleId>", tmp, sizeof(tmp) ))
                g_title_cfg.title_id = (uint32_t)strtoul( tmp, NULL, 16 );
            if (extract_xml_tag( buf, "<StoreId>", "</StoreId>", tmp, sizeof(tmp) ))
                lstrcpynA( g_title_cfg.store_id, tmp, sizeof(g_title_cfg.store_id) );
            if (extract_xml_tag( buf, "<SizeMB>", "</SizeMB>", tmp, sizeof(tmp) ))
            {
                uint64_t mb = strtoull( tmp, NULL, 10 );
                if (mb > 0) g_title_cfg.storage_bytes = mb * 1024ull * 1024ull;
            }
            if (extract_xml_attr( buf, "<Identity", "Name=\"", name, sizeof(name) ))
            {
                if (!extract_xml_attr( buf, "<Identity", "Version=\"", ver, sizeof(ver) ))
                    lstrcpynA( ver, "1.0.0.0", sizeof(ver) );
                snprintf( g_title_cfg.package_id, sizeof(g_title_cfg.package_id),
                          "%s_%s_x64__wine000000000", name, ver );
            }
            TRACE( "Loaded MicrosoftGame.Config: title_id=%#x store_id=%s pkg=%s pls=%I64uMB\n",
                   g_title_cfg.title_id, g_title_cfg.store_id, g_title_cfg.package_id,
                   g_title_cfg.storage_bytes / (1024 * 1024) );
        }
        CloseHandle( f );
    }

    g_title_cfg.loaded = TRUE;
    return &g_title_cfg;
}

static void get_package_identity_a( char *out, size_t out_size )
{
    lstrcpynA( out, get_title_config()->package_id, (int)out_size );
}

/* ------------------------------------------------------------------
 * Display (HDR mode -> SDR presentation)
 * ------------------------------------------------------------------ */

struct xdisplay_hdr_mode_info
{
    float minToneMapLuminance;
    float maxToneMapLuminance;
    float maxFullFrameToneMapLuminance;
};

static uint32_t WINAPI vt_XDisplayTryEnableHdrMode( void *self, uint32_t preference,
                                                    struct xdisplay_hdr_mode_info *info )
{
    TRACE( "(preference=%u, info=%p) -> Disabled (2)\n", preference, info );
    if (info)
    {
        info->minToneMapLuminance = 0.0f;
        info->maxToneMapLuminance = 100.0f;
        info->maxFullFrameToneMapLuminance = 100.0f;
    }
    return 2; /* XDisplayHdrModeResult_Disabled (SDR) */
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
 * Feature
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
 * GameEvent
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
 * Title / Launch
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XGameGetXboxTitleId( void *self, uint32_t *out )
{
    if (!out) return E_INVALIDARG;
    *out = get_title_config()->title_id;
    TRACE( "-> %#x\n", *out );
    return S_OK;
}

static void WINAPI vt_XLaunchNewGame( void *self, const char *exe, const char *args, void *user )
{
    WARN( "XLaunchNewGame(%s, %s)\n", debugstr_a(exe), debugstr_a(args) );
}

static const void * const launch_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XGameGetXboxTitleId, /* +0x18 */
    vt_XLaunchNewGame,      /* +0x20 */
    xgri_stub_ok,           /* +0x28 XLaunchRestartOnCrash */
};
xgri_iface g_iface_launch = { launch_vtable };

/* ------------------------------------------------------------------
 * Shell (LaunchUri / DisplayTimeout)
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XLaunchUri( void *self, void *user, const char *uri )
{
    TRACE( "(uri=%s) -> E_NOTIMPL\n", debugstr_a(uri) );
    return HRESULT_FROM_WIN32( ERROR_NOT_SUPPORTED );
}

static HRESULT WINAPI vt_XDisplayAcquireTimeoutDeferral( void *self, void **out )
{
    if (!out) return E_INVALIDARG;
    *out = (void *)0x44454601;
    return S_OK;
}

static void WINAPI vt_XDisplayCloseTimeoutDeferralHandle( void *self, void *h )
{
}

static const void * const appbroadcast_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XLaunchUri,                         /* +0x18 */
    vt_XDisplayAcquireTimeoutDeferral,     /* +0x20 */
    vt_XDisplayCloseTimeoutDeferralHandle, /* +0x28 */
    xgri_stub_ok,
};
xgri_iface g_iface_appbroadcast = { appbroadcast_vtable };

/* ------------------------------------------------------------------
 * System Analytics (144-byte struct returned by value -> sret in RDX)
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
 * System ConsoleId / SandboxId / AppSpecificDeviceId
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

static bool WINAPI vt_XSystemIsHandleValid( void *self, void *h )
{
    return h != NULL;
}

static void WINAPI vt_XSystemAllowFullDownloadBandwidth( void *self, bool enable )
{
}

static const void * const sysid_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XSystemGetConsoleId,               /* +0x18 */
    vt_XSystemGetXboxLiveSandboxId,       /* +0x20 */
    vt_XSystemGetAppSpecificDeviceId,     /* +0x28 */
    xgri_stub_ok,                         /* +0x30 XSystemHandleTrack */
    vt_XSystemIsHandleValid,              /* +0x38 */
    vt_XSystemAllowFullDownloadBandwidth, /* +0x40 */
    xgri_stub_ok,
};
xgri_iface g_iface_sysid = { sysid_vtable };

/* ------------------------------------------------------------------
 * XUser (Main, Gamertag, and User Devices)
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
    if (!out) return E_INVALIDARG;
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

static HRESULT WINAPI vt_XUserGetMaxUsers( void *self, uint32_t *out )
{
    if (!out) return E_INVALIDARG;
    *out = 1;
    return S_OK;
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
    if (!out) return E_INVALIDARG;
    *out = &g_offline_user;
    return xasync_get_result_internal( async, (const void *)vt_XUserAddAsync, sizeof(*out), out, NULL );
}

static HRESULT WINAPI vt_XUserAddByIdWithUiAsync( void *self, uint64_t xuid, XAsyncBlock *async )
{
    struct xuser_obj *u = &g_offline_user;
    TRACE( "(xuid=%#I64x, async=%p)\n", xuid, async );
    if (xuid == g_offline_user.xuid)
        return xasync_complete_immediate( async, (const void *)vt_XUserAddAsync, "XUserAddByIdWithUiAsync",
                                          S_OK, &u, sizeof(u) );
    return xasync_complete_immediate( async, (const void *)vt_XUserAddAsync, "XUserAddByIdWithUiAsync",
                                      E_GAMEUSER_USER_NOT_FOUND, NULL, 0 );
}

static HRESULT WINAPI vt_XUserGetLocalId( void *self, struct xuser_obj *u, uint64_t *id )
{
    if (!id) return E_INVALIDARG;
    *id = u ? u->local_id : g_offline_user.local_id;
    return S_OK;
}

static HRESULT WINAPI vt_XUserFindUserByLocalId( void *self, uint64_t id, struct xuser_obj **out )
{
    if (!out) return E_INVALIDARG;
    if (id != g_offline_user.local_id)
    {
        *out = NULL;
        return E_GAMEUSER_USER_NOT_FOUND;
    }
    *out = &g_offline_user;
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetId( void *self, struct xuser_obj *u, uint64_t *xuid )
{
    if (!xuid) return E_INVALIDARG;
    *xuid = u ? u->xuid : g_offline_user.xuid;
    return S_OK;
}

static HRESULT WINAPI vt_XUserFindUserById( void *self, uint64_t xuid, struct xuser_obj **out )
{
    if (!out) return E_INVALIDARG;
    if (xuid != g_offline_user.xuid)
    {
        *out = NULL;
        return E_GAMEUSER_USER_NOT_FOUND;
    }
    *out = &g_offline_user;
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetIsGuest( void *self, struct xuser_obj *u, bool *is_guest )
{
    if (!is_guest) return E_INVALIDARG;
    *is_guest = false;
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetState( void *self, struct xuser_obj *u, uint32_t *state )
{
    if (!state) return E_INVALIDARG;
    *state = 0; /* XUserState_SignedIn */
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetGamertag( void *self, struct xuser_obj *u, uint32_t component,
                                           size_t size, char *buf, size_t *used )
{
    const char *tag = (component == 2 /* XUserGamertagComponent_ModernSuffix */)
                      ? "" : (u ? u->gamertag : g_offline_user.gamertag);
    size_t len = strlen( tag ) + 1;
    TRACE( "(u=%p, component=%u, size=%Iu) -> '%s'\n", u, component, size, tag );
    if (used) *used = len;
    if (!buf || size < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, tag, len );
    return S_OK;
}

static HRESULT WINAPI vt_XUserGetGamerPictureAsync( void *self, struct xuser_obj *u, uint32_t pic_size,
                                                    XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XUserGetGamerPictureAsync,
                                      "XUserGetGamerPictureAsync", E_FAIL, NULL, 0 );
}

static HRESULT WINAPI vt_XUserGetGamerPictureResultSize( void *self, XAsyncBlock *async, size_t *out )
{
    return xasync_get_result_size_internal( async, out );
}

static HRESULT WINAPI vt_XUserGetGamerPictureResult( void *self, XAsyncBlock *async, size_t size,
                                                     void *buf, size_t *used )
{
    return xasync_get_result_internal( async, (const void *)vt_XUserGetGamerPictureAsync, size, buf, used );
}

static HRESULT WINAPI vt_XUserGetAgeGroup( void *self, struct xuser_obj *u, uint32_t *age )
{
    if (!age) return E_INVALIDARG;
    *age = 3; /* XUserAgeGroup_Adult */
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

static HRESULT WINAPI vt_XUserResolveIssueWithUiAsync( void *self, struct xuser_obj *u,
                                                       const void *url, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XUserResolvePrivilegeWithUiAsync,
                                      "XUserResolveIssueWithUiAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XUserResolvePrivilegeWithUiResult( void *self, XAsyncBlock *async )
{
    return xasync_get_result_internal( async, (const void *)vt_XUserResolvePrivilegeWithUiAsync, 0, NULL, NULL );
}

static HRESULT WINAPI vt_XUserGetTokenAndSignatureAsync( void *self, struct xuser_obj *u, uint32_t opts,
                                                          const char *method, const char *url,
                                                          size_t hdr_cnt, const void *hdrs,
                                                          size_t body_sz, const void *body, XAsyncBlock *async )
{
    TRACE( "(url=%s) -> offline FAILED_TO_GET_TOKEN\n", debugstr_a(url) );
    return xasync_complete_immediate( async, (const void *)vt_XUserGetTokenAndSignatureAsync,
                                      "XUserGetTokenAndSignatureAsync", E_GAMEUSER_FAILED_TO_GET_TOKEN, NULL, 0 );
}

static HRESULT WINAPI vt_XUserGetTokenAndSignatureUtf16Async( void *self, struct xuser_obj *u, uint32_t opts,
                                                              const WCHAR *method, const WCHAR *url,
                                                              size_t hdr_cnt, const void *hdrs,
                                                              size_t body_sz, const void *body, XAsyncBlock *async )
{
    TRACE( "(url=%s) -> offline FAILED_TO_GET_TOKEN\n", debugstr_w(url) );
    return xasync_complete_immediate( async, (const void *)vt_XUserGetTokenAndSignatureAsync,
                                      "XUserGetTokenAndSignatureUtf16Async", E_GAMEUSER_FAILED_TO_GET_TOKEN, NULL, 0 );
}

static HRESULT WINAPI vt_XUserGetTokenAndSignatureResultSize( void *self, XAsyncBlock *async, size_t *out )
{
    return xasync_get_result_size_internal( async, out );
}

static HRESULT WINAPI vt_XUserGetTokenAndSignatureResult( void *self, XAsyncBlock *async, size_t size,
                                                          void *buf, void **out_ptr, size_t *used )
{
    if (out_ptr) *out_ptr = NULL;
    return xasync_get_result_internal( async, (const void *)vt_XUserGetTokenAndSignatureAsync, size, buf, used );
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

static HRESULT WINAPI vt_XUserGetSignOutDeferral( void *self, void **out )
{
    if (out) *out = NULL;
    return E_GAMEUSER_DEFERRAL_NOT_AVAILABLE;
}

static void WINAPI vt_XUserCloseSignOutDeferralHandle( void *self, void *h )
{
}

static HRESULT WINAPI vt_XUserFindForDevice( void *self, const BYTE *dev_id, struct xuser_obj **out )
{
    static const BYTE magic[8] = { 'W', 'I', 'N', 'E', 'G', 'I', '0', '0' };
    if (!dev_id || !out) return E_INVALIDARG;
    if (memcmp( dev_id, magic, sizeof(magic) ) == 0 && dev_id[31] >= 1 && dev_id[31] <= 7)
    {
        *out = &g_offline_user;
        TRACE( "(slot=%u) -> offline user\n", dev_id[31] );
        return S_OK;
    }
    *out = NULL;
    return E_GAMEUSER_USER_NOT_FOUND;
}

static const void * const users_vtable[] =
{
    xgri_QueryInterface,                         /* +0x00 */
    xgri_AddRef,                                 /* +0x08 */
    xgri_Release,                                /* +0x10 */
    vt_XUserDuplicateHandle,                     /* +0x18 */
    vt_XUserCloseHandle,                         /* +0x20 */
    vt_XUserCompare,                             /* +0x28 */
    vt_XUserGetMaxUsers,                         /* +0x30 */
    vt_XUserAddAsync,                            /* +0x38 */
    vt_XUserAddResult,                           /* +0x40 */
    vt_XUserGetLocalId,                          /* +0x48 */
    vt_XUserFindUserByLocalId,                   /* +0x50 */
    vt_XUserGetId,                               /* +0x58 */
    vt_XUserFindUserById,                        /* +0x60 */
    vt_XUserGetIsGuest,                          /* +0x68 */
    vt_XUserGetState,                            /* +0x70 */
    vt_XUserGetGamertag,                         /* +0x78 */
    vt_XUserGetGamerPictureAsync,                /* +0x80 */
    vt_XUserGetGamerPictureResultSize,           /* +0x88 */
    vt_XUserGetGamerPictureResult,               /* +0x90 */
    vt_XUserGetAgeGroup,                         /* +0x98 */
    vt_XUserCheckPrivilege,                      /* +0xA0 */
    vt_XUserResolvePrivilegeWithUiAsync,         /* +0xA8 */
    vt_XUserResolvePrivilegeWithUiResult,        /* +0xB0 */
    vt_XUserGetTokenAndSignatureAsync,           /* +0xB8 */
    vt_XUserGetTokenAndSignatureResultSize,      /* +0xC0 */
    vt_XUserGetTokenAndSignatureResult,          /* +0xC8 */
    vt_XUserGetTokenAndSignatureUtf16Async,      /* +0xD0 */
    vt_XUserGetTokenAndSignatureResultSize,      /* +0xD8 */
    vt_XUserGetTokenAndSignatureResult,          /* +0xE0 */
    vt_XUserResolveIssueWithUiAsync,             /* +0xE8 */
    vt_XUserResolvePrivilegeWithUiResult,        /* +0xF0 */
    vt_XUserResolveIssueWithUiAsync,             /* +0xF8 */
    vt_XUserResolvePrivilegeWithUiResult,        /* +0x100 */
    vt_XUserRegisterForChangeEvent,              /* +0x108 */
    vt_XUserUnregisterForChangeEvent,            /* +0x110 */
    vt_XUserGetSignOutDeferral,                  /* +0x118 */
    vt_XUserCloseSignOutDeferralHandle,          /* +0x120 */
    vt_XUserAddByIdWithUiAsync,                  /* +0x128 */
    vt_XUserAddResult,                           /* +0x130 */
    xgri_stub_ok,
};
xgri_iface g_iface_users = { users_vtable };

static const void * const users_gamertag_vtable[] =
{
    xgri_QueryInterface,                         /* +0x00 */
    xgri_AddRef,                                 /* +0x08 */
    xgri_Release,                                /* +0x10 */
    vt_XUserGetGamertag,                         /* +0x18 */
    xgri_stub_ok,
};
xgri_iface g_iface_users_gamertag = { users_gamertag_vtable };

static const void * const user_devices_vtable[] =
{
    xgri_QueryInterface,                         /* +0x00 */
    xgri_AddRef,                                 /* +0x08 */
    xgri_Release,                                /* +0x10 */
    vt_XUserFindForDevice,                       /* +0x18 */
    vt_XUserRegisterForChangeEvent,              /* +0x20 device association changed */
    vt_XUserUnregisterForChangeEvent,            /* +0x28 */
    xgri_stub_ok,                                /* +0x30 XUserGetDefaultAudioEndpointUtf16 */
    vt_XUserRegisterForChangeEvent,              /* +0x38 audio endpoint changed */
    vt_XUserUnregisterForChangeEvent,            /* +0x40 */
    xgri_stub_ok,                                /* +0x48 XUserFindControllerForUserWithUiAsync */
    xgri_stub_ok,                                /* +0x50 XUserFindControllerForUserWithUiResult */
};
xgri_iface g_iface_user_devices = { user_devices_vtable };

/* ------------------------------------------------------------------
 * XGameSave (Filesystem-backed)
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

struct xgs_container_info
{
    const char *name;
    const char *displayName;
    uint32_t    blobCount;
    uint64_t    totalSize;
    int64_t     lastModifiedTime;
    bool        needsSync;
};

struct xgs_blob_info
{
    const char *name;
    uint32_t    size;
};

struct xgs_blob
{
    struct xgs_blob_info info;
    BYTE                *data;
};

static struct xgs_provider *open_xgs_provider( const char *scid )
{
    struct xgs_provider *prov = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*prov) );
    char local_app[MAX_PATH];

    if (!prov) return NULL;
    if (!GetEnvironmentVariableA( "LOCALAPPDATA", local_app, sizeof(local_app) ))
        lstrcpynA( local_app, "C:\\users\\Public", sizeof(local_app) );
    snprintf( prov->root_dir, sizeof(prov->root_dir), "%s\\WineGameOS\\Saves\\%s",
              local_app, (scid && *scid) ? scid : "default" );
    ensure_dir_a( prov->root_dir );
    TRACE( "GameSave provider root: %s\n", prov->root_dir );
    return prov;
}

static HRESULT WINAPI vt_XGameSaveInitializeProvider( void *self, void *user, const char *scid,
                                                      bool sync_on_demand, struct xgs_provider **out )
{
    if (!out) return E_INVALIDARG;
    *out = open_xgs_provider( scid );
    return *out ? S_OK : E_OUTOFMEMORY;
}

static HRESULT WINAPI vt_XGameSaveInitializeProviderAsync( void *self, void *user, const char *scid,
                                                           bool sync_on_demand, XAsyncBlock *async )
{
    struct xgs_provider *prov = open_xgs_provider( scid );
    if (!prov) return E_OUTOFMEMORY;
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveInitializeProviderAsync,
                                      "XGameSaveInitializeProviderAsync", S_OK, &prov, sizeof(prov) );
}

static HRESULT WINAPI vt_XGameSaveInitializeProviderResult( void *self, XAsyncBlock *async,
                                                            struct xgs_provider **out )
{
    if (!out) return E_INVALIDARG;
    return xasync_get_result_internal( async, (const void *)vt_XGameSaveInitializeProviderAsync,
                                       sizeof(*out), out, NULL );
}

static void WINAPI vt_XGameSaveCloseProvider( void *self, struct xgs_provider *prov )
{
    HeapFree( GetProcessHeap(), 0, prov );
}

static HRESULT WINAPI vt_XGameSaveGetRemainingQuota( void *self, struct xgs_provider *prov, int64_t *quota )
{
    if (!quota) return E_INVALIDARG;
    *quota = 256ll * 1024 * 1024;
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveGetRemainingQuotaAsync( void *self, struct xgs_provider *prov, XAsyncBlock *async )
{
    int64_t quota = 256ll * 1024 * 1024;
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveGetRemainingQuotaAsync,
                                      "XGameSaveGetRemainingQuotaAsync", S_OK, &quota, sizeof(quota) );
}

static HRESULT WINAPI vt_XGameSaveGetRemainingQuotaResult( void *self, XAsyncBlock *async, int64_t *quota )
{
    if (!quota) return E_INVALIDARG;
    return xasync_get_result_internal( async, (const void *)vt_XGameSaveGetRemainingQuotaAsync,
                                       sizeof(*quota), quota, NULL );
}

static int64_t filetime_to_unix_secs( const FILETIME *ft )
{
    ULARGE_INTEGER uli;
    uli.LowPart = ft->dwLowDateTime;
    uli.HighPart = ft->dwHighDateTime;
    if (uli.QuadPart < 116444736000000000ull) return 0;
    return (int64_t)((uli.QuadPart - 116444736000000000ull) / 10000000ull);
}

static bool xgs_scan_container_dir( const char *dir, uint32_t *blob_count_out,
                                    uint64_t *total_size_out, int64_t *last_mod_out )
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    uint32_t count = 0;
    uint64_t total = 0;
    int64_t mod = 0;

    snprintf( pattern, sizeof(pattern), "%s\\*", dir );
    h = FindFirstFileA( pattern, &fd );
    if (h == INVALID_HANDLE_VALUE) return false;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        count++;
        total += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        {
            int64_t t = filetime_to_unix_secs( &fd.ftLastWriteTime );
            if (t > mod) mod = t;
        }
    } while (FindNextFileA( h, &fd ));
    FindClose( h );
    if (blob_count_out) *blob_count_out = count;
    if (total_size_out) *total_size_out = total;
    if (last_mod_out) *last_mod_out = mod;
    return count > 0;
}

static void xgs_delete_dir_files( const char *dir )
{
    char pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf( pattern, sizeof(pattern), "%s\\*", dir );
    h = FindFirstFileA( pattern, &fd );
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            snprintf( path, sizeof(path), "%s\\%s", dir, fd.cFileName );
            DeleteFileA( path );
        } while (FindNextFileA( h, &fd ));
        FindClose( h );
    }
    RemoveDirectoryA( dir );
}

static HRESULT xgs_pack_blobs( const char *dir, const char **req_names, uint32_t req_count,
                               BYTE **out_buf, size_t *out_size, uint32_t *out_count )
{
    char **names = NULL;
    BYTE **datas = NULL;
    uint32_t *sizes = NULL;
    uint32_t n = 0, cap = 0, i;
    size_t total_sz = 0, cursor;
    BYTE *buf;
    HRESULT hr = S_OK;

    *out_buf = NULL;
    *out_size = 0;
    if (out_count) *out_count = 0;

    if (req_names && req_count)
    {
        names = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, req_count * sizeof(*names) );
        datas = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, req_count * sizeof(*datas) );
        sizes = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, req_count * sizeof(*sizes) );
        if (!names || !datas || !sizes) { hr = E_OUTOFMEMORY; goto done; }
        for (i = 0; i < req_count; ++i)
        {
            char path[MAX_PATH];
            HANDLE f;
            LARGE_INTEGER fsz;
            DWORD rd = 0;
            if (!req_names[i] || !*req_names[i]) { hr = E_INVALIDARG; goto done; }
            snprintf( path, sizeof(path), "%s\\%s", dir, req_names[i] );
            f = CreateFileA( path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
            if (f == INVALID_HANDLE_VALUE) { hr = E_GS_BLOB_NOT_FOUND; goto done; }
            if (!GetFileSizeEx( f, &fsz ) || fsz.QuadPart > 64ll * 1024 * 1024)
            {
                CloseHandle( f );
                hr = E_FAIL;
                goto done;
            }
            names[n] = HeapAlloc( GetProcessHeap(), 0, strlen( req_names[i] ) + 1 );
            datas[n] = fsz.QuadPart ? HeapAlloc( GetProcessHeap(), 0, (size_t)fsz.QuadPart ) : NULL;
            if (!names[n] || (fsz.QuadPart && !datas[n])) { CloseHandle( f ); hr = E_OUTOFMEMORY; goto done; }
            strcpy( names[n], req_names[i] );
            sizes[n] = (uint32_t)fsz.QuadPart;
            if (sizes[n] && (!ReadFile( f, datas[n], sizes[n], &rd, NULL ) || rd != sizes[n]))
            {
                CloseHandle( f );
                hr = E_FAIL;
                goto done;
            }
            CloseHandle( f );
            n++;
        }
    }
    else
    {
        char pattern[MAX_PATH];
        WIN32_FIND_DATAA fd;
        HANDLE h;
        snprintf( pattern, sizeof(pattern), "%s\\*", dir );
        h = FindFirstFileA( pattern, &fd );
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                char path[MAX_PATH];
                HANDLE f;
                LARGE_INTEGER fsz;
                DWORD rd = 0;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if (n == cap)
                {
                    uint32_t ncap = cap ? cap * 2 : 8;
                    char **nn = names ? HeapReAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, names, ncap * sizeof(*nn) )
                                      : HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, ncap * sizeof(*nn) );
                    BYTE **nd = datas ? HeapReAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, datas, ncap * sizeof(*nd) )
                                      : HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, ncap * sizeof(*nd) );
                    uint32_t *ns = sizes ? HeapReAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizes, ncap * sizeof(*ns) )
                                         : HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, ncap * sizeof(*ns) );
                    if (!nn || !nd || !ns) { FindClose( h ); hr = E_OUTOFMEMORY; goto done; }
                    names = nn; datas = nd; sizes = ns; cap = ncap;
                }
                snprintf( path, sizeof(path), "%s\\%s", dir, fd.cFileName );
                f = CreateFileA( path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
                if (f == INVALID_HANDLE_VALUE) continue;
                if (!GetFileSizeEx( f, &fsz ) || fsz.QuadPart > 64ll * 1024 * 1024) { CloseHandle( f ); continue; }
                names[n] = HeapAlloc( GetProcessHeap(), 0, strlen( fd.cFileName ) + 1 );
                datas[n] = fsz.QuadPart ? HeapAlloc( GetProcessHeap(), 0, (size_t)fsz.QuadPart ) : NULL;
                if (!names[n] || (fsz.QuadPart && !datas[n])) { CloseHandle( f ); FindClose( h ); hr = E_OUTOFMEMORY; goto done; }
                strcpy( names[n], fd.cFileName );
                sizes[n] = (uint32_t)fsz.QuadPart;
                if (sizes[n]) ReadFile( f, datas[n], sizes[n], &rd, NULL );
                CloseHandle( f );
                n++;
            } while (FindNextFileA( h, &fd ));
            FindClose( h );
        }
    }

    total_sz = (size_t)n * sizeof(struct xgs_blob);
    for (i = 0; i < n; ++i)
        total_sz += strlen( names[i] ) + 1 + sizes[i];

    buf = total_sz ? HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total_sz ) : NULL;
    if (total_sz && !buf) { hr = E_OUTOFMEMORY; goto done; }

    cursor = (size_t)n * sizeof(struct xgs_blob);
    for (i = 0; i < n; ++i)
    {
        struct xgs_blob *b = (struct xgs_blob *)(buf + (size_t)i * sizeof(struct xgs_blob));
        size_t nlen = strlen( names[i] ) + 1;
        b->info.name = (const char *)(uintptr_t)cursor;
        b->info.size = sizes[i];
        memcpy( buf + cursor, names[i], nlen );
        cursor += nlen;
        b->data = (BYTE *)(uintptr_t)cursor;
        if (sizes[i] && datas[i]) memcpy( buf + cursor, datas[i], sizes[i] );
        cursor += sizes[i];
    }

    *out_buf = buf;
    *out_size = total_sz;
    if (out_count) *out_count = n;

done:
    for (i = 0; i < n; ++i)
    {
        if (names && names[i]) HeapFree( GetProcessHeap(), 0, names[i] );
        if (datas && datas[i]) HeapFree( GetProcessHeap(), 0, datas[i] );
    }
    if (names) HeapFree( GetProcessHeap(), 0, names );
    if (datas) HeapFree( GetProcessHeap(), 0, datas );
    if (sizes) HeapFree( GetProcessHeap(), 0, sizes );
    return hr;
}

static void xgs_fixup_blob_ptrs( BYTE *out, size_t used, uint32_t *count_out )
{
    uint32_t n = 0, i;
    if (used >= sizeof(struct xgs_blob))
    {
        size_t first_off = (size_t)(uintptr_t)((struct xgs_blob *)out)->info.name;
        n = (uint32_t)(first_off / sizeof(struct xgs_blob));
        for (i = 0; i < n; ++i)
        {
            struct xgs_blob *b = (struct xgs_blob *)(out + (size_t)i * sizeof(struct xgs_blob));
            b->info.name = (const char *)(out + (uintptr_t)b->info.name);
            b->data = out + (uintptr_t)b->data;
        }
    }
    if (count_out) *count_out = n;
}

static HRESULT WINAPI vt_XGameSaveDeleteContainer( void *self, struct xgs_provider *prov, const char *name )
{
    char dir[MAX_PATH];
    if (!prov || !name) return E_INVALIDARG;
    snprintf( dir, sizeof(dir), "%s\\%s", prov->root_dir, name );
    xgs_delete_dir_files( dir );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveDeleteContainerAsync( void *self, struct xgs_provider *prov,
                                                        const char *name, XAsyncBlock *async )
{
    HRESULT hr = vt_XGameSaveDeleteContainer( self, prov, name );
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveDeleteContainerAsync,
                                      "XGameSaveDeleteContainerAsync", hr, NULL, 0 );
}

static HRESULT WINAPI vt_XGameSaveDeleteContainerResult( void *self, XAsyncBlock *async )
{
    return xasync_get_status_internal( async, true );
}

static HRESULT xgs_enumerate_containers_impl( struct xgs_provider *prov, const char *exact_name,
                                              const char *prefix, void *ctx,
                                              bool (CALLBACK *cb)( const struct xgs_container_info *, void * ) )
{
    char pattern[MAX_PATH], dir[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    size_t plen = prefix ? strlen( prefix ) : 0;

    if (!prov || !cb) return E_INVALIDARG;
    if (exact_name)
    {
        uint32_t cnt = 0; uint64_t tsz = 0; int64_t mod = 0;
        snprintf( dir, sizeof(dir), "%s\\%s", prov->root_dir, exact_name );
        if (xgs_scan_container_dir( dir, &cnt, &tsz, &mod ))
        {
            struct xgs_container_info info = { exact_name, exact_name, cnt, tsz, mod, false };
            cb( &info, ctx );
        }
        return S_OK;
    }

    snprintf( pattern, sizeof(pattern), "%s\\*", prov->root_dir );
    h = FindFirstFileA( pattern, &fd );
    if (h == INVALID_HANDLE_VALUE) return S_OK;
    do
    {
        uint32_t cnt = 0; uint64_t tsz = 0; int64_t mod = 0;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == '.' && (fd.cFileName[1] == '\0' || (fd.cFileName[1] == '.' && fd.cFileName[2] == '\0')))
            continue;
        if (plen && strncmp( fd.cFileName, prefix, plen ) != 0) continue;
        snprintf( dir, sizeof(dir), "%s\\%s", prov->root_dir, fd.cFileName );
        if (xgs_scan_container_dir( dir, &cnt, &tsz, &mod ))
        {
            struct xgs_container_info info = { fd.cFileName, fd.cFileName, cnt, tsz, mod, false };
            if (!cb( &info, ctx )) break;
        }
    } while (FindNextFileA( h, &fd ));
    FindClose( h );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveGetContainerInfo( void *self, struct xgs_provider *prov,
                                                    const char *name, void *ctx,
                                                    bool (CALLBACK *cb)( const struct xgs_container_info *, void * ) )
{
    TRACE( "(name=%s)\n", debugstr_a(name) );
    return xgs_enumerate_containers_impl( prov, name, NULL, ctx, cb );
}

static HRESULT WINAPI vt_XGameSaveEnumerateContainerInfo( void *self, struct xgs_provider *prov, void *ctx,
                                                          bool (CALLBACK *cb)( const struct xgs_container_info *, void * ) )
{
    TRACE( "()\n" );
    return xgs_enumerate_containers_impl( prov, NULL, NULL, ctx, cb );
}

static HRESULT WINAPI vt_XGameSaveEnumerateContainerInfoByName( void *self, struct xgs_provider *prov,
                                                                const char *prefix, void *ctx,
                                                                bool (CALLBACK *cb)( const struct xgs_container_info *, void * ) )
{
    TRACE( "(prefix=%s)\n", debugstr_a(prefix) );
    return xgs_enumerate_containers_impl( prov, NULL, prefix, ctx, cb );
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
    TRACE( "(name=%s) -> %p\n", debugstr_a(name), c );
    return S_OK;
}

static void WINAPI vt_XGameSaveCloseContainer( void *self, struct xgs_container *c )
{
    HeapFree( GetProcessHeap(), 0, c );
}

static HRESULT xgs_enumerate_blobs_impl( struct xgs_container *c, const char *prefix, void *ctx,
                                         bool (CALLBACK *cb)( const struct xgs_blob_info *, void * ) )
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    size_t plen = prefix ? strlen( prefix ) : 0;

    if (!c || !cb) return E_INVALIDARG;
    snprintf( pattern, sizeof(pattern), "%s\\*", c->dir );
    h = FindFirstFileA( pattern, &fd );
    if (h == INVALID_HANDLE_VALUE) return S_OK;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (plen && strncmp( fd.cFileName, prefix, plen ) != 0) continue;
        {
            struct xgs_blob_info info = { fd.cFileName, fd.nFileSizeLow };
            if (!cb( &info, ctx )) break;
        }
    } while (FindNextFileA( h, &fd ));
    FindClose( h );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveEnumerateBlobInfo( void *self, struct xgs_container *c, void *ctx,
                                                     bool (CALLBACK *cb)( const struct xgs_blob_info *, void * ) )
{
    TRACE( "(c=%s)\n", c ? debugstr_a(c->name) : "NULL" );
    return xgs_enumerate_blobs_impl( c, NULL, ctx, cb );
}

static HRESULT WINAPI vt_XGameSaveEnumerateBlobInfoByName( void *self, struct xgs_container *c,
                                                           const char *prefix, void *ctx,
                                                           bool (CALLBACK *cb)( const struct xgs_blob_info *, void * ) )
{
    TRACE( "(c=%s, prefix=%s)\n", c ? debugstr_a(c->name) : "NULL", debugstr_a(prefix) );
    return xgs_enumerate_blobs_impl( c, prefix, ctx, cb );
}

static HRESULT WINAPI vt_XGameSaveReadBlobData( void *self, struct xgs_container *c,
                                                const char **names, uint32_t *count,
                                                size_t size, BYTE *out )
{
    BYTE *packed = NULL;
    size_t packed_sz = 0;
    uint32_t n = 0;
    uint32_t wanted = count ? *count : 0;
    HRESULT hr;

    if (!c) return E_INVALIDARG;
    hr = xgs_pack_blobs( c->dir, names, wanted, &packed, &packed_sz, &n );
    if (FAILED( hr )) return hr;
    if (packed_sz && (!out || size < packed_sz))
    {
        HeapFree( GetProcessHeap(), 0, packed );
        return E_GS_BUFFER_TOO_SMALL;
    }
    if (packed_sz)
    {
        memcpy( out, packed, packed_sz );
        xgs_fixup_blob_ptrs( out, packed_sz, count );
    }
    else if (count)
        *count = 0;
    HeapFree( GetProcessHeap(), 0, packed );
    TRACE( "(c=%s) -> %u blobs (%Iu bytes)\n", debugstr_a(c->name), n, packed_sz );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveReadBlobDataAsync( void *self, struct xgs_container *c,
                                                     const char **names, uint32_t count,
                                                     XAsyncBlock *async )
{
    BYTE *packed = NULL;
    size_t packed_sz = 0;
    uint32_t n = 0;
    HRESULT hr;

    if (!c)
        return xasync_complete_immediate( async, (const void *)vt_XGameSaveReadBlobDataAsync,
                                          "XGameSaveReadBlobDataAsync", E_INVALIDARG, NULL, 0 );
    hr = xgs_pack_blobs( c->dir, names, count, &packed, &packed_sz, &n );
    TRACE( "(c=%s, req=%u) -> hr=%#x (%u blobs, %Iu bytes)\n",
           debugstr_a(c->name), count, (unsigned)hr, n, packed_sz );
    hr = xasync_complete_immediate( async, (const void *)vt_XGameSaveReadBlobDataAsync,
                                    "XGameSaveReadBlobDataAsync", hr, packed, packed_sz );
    if (packed) HeapFree( GetProcessHeap(), 0, packed );
    return hr;
}

static HRESULT WINAPI vt_XGameSaveReadBlobDataResult( void *self, XAsyncBlock *async,
                                                      size_t size, BYTE *out, uint32_t *count )
{
    size_t used = 0;
    HRESULT hr = xasync_get_result_internal( async, (const void *)vt_XGameSaveReadBlobDataAsync,
                                             size, out, &used );
    if (hr == HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER ))
        return E_GS_BUFFER_TOO_SMALL;
    if (FAILED( hr ))
    {
        if (count) *count = 0;
        return hr;
    }
    if (out && used)
        xgs_fixup_blob_ptrs( out, used, count );
    else if (count)
        *count = 0;
    return S_OK;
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
    TRACE( "(c=%s, blob=%s, size=%Iu)\n", debugstr_a(u->container->name), debugstr_a(blob_name), size );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveSubmitBlobDelete( void *self, struct xgs_update *u, const char *blob_name )
{
    char path[MAX_PATH];
    if (!u || !u->container || !blob_name) return E_INVALIDARG;
    snprintf( path, sizeof(path), "%s\\%s", u->container->dir, blob_name );
    DeleteFileA( path );
    return S_OK;
}

static HRESULT WINAPI vt_XGameSaveSubmitUpdate( void *self, struct xgs_update *u )
{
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

static HRESULT WINAPI vt_XGameSaveFilesGetFolderWithUiAsync( void *self, void *user, const char *scid,
                                                             XAsyncBlock *async )
{
    char local_app[MAX_PATH], path[MAX_PATH];
    if (!GetEnvironmentVariableA( "LOCALAPPDATA", local_app, sizeof(local_app) ))
        lstrcpynA( local_app, "C:\\users\\Public", sizeof(local_app) );
    snprintf( path, sizeof(path), "%s\\WineGameOS\\SaveFiles\\%s",
              local_app, (scid && *scid) ? scid : "default" );
    ensure_dir_a( path );
    return xasync_complete_immediate( async, (const void *)vt_XGameSaveFilesGetFolderWithUiAsync,
                                      "XGameSaveFilesGetFolderWithUiAsync", S_OK, path, strlen(path) + 1 );
}

static HRESULT WINAPI vt_XGameSaveFilesGetFolderWithUiResult( void *self, XAsyncBlock *async,
                                                              size_t size, char *out )
{
    return xasync_get_result_internal( async, (const void *)vt_XGameSaveFilesGetFolderWithUiAsync,
                                       size, out, NULL );
}

static HRESULT WINAPI vt_XGameSaveFilesGetRemainingQuota( void *self, void *user, const char *scid, int64_t *quota )
{
    if (!quota) return E_INVALIDARG;
    *quota = 256ll * 1024 * 1024;
    return S_OK;
}

static const void * const gamesave_vtable[] =
{
    xgri_QueryInterface,                        /* +0x00 */
    xgri_AddRef,                                /* +0x08 */
    xgri_Release,                               /* +0x10 */
    vt_XGameSaveInitializeProvider,             /* +0x18 */
    vt_XGameSaveInitializeProviderAsync,        /* +0x20 */
    vt_XGameSaveInitializeProviderResult,       /* +0x28 */
    vt_XGameSaveCloseProvider,                  /* +0x30 */
    vt_XGameSaveGetRemainingQuota,              /* +0x38 */
    vt_XGameSaveGetRemainingQuotaAsync,         /* +0x40 */
    vt_XGameSaveGetRemainingQuotaResult,        /* +0x48 */
    vt_XGameSaveDeleteContainer,                /* +0x50 */
    vt_XGameSaveDeleteContainerAsync,           /* +0x58 */
    vt_XGameSaveDeleteContainerResult,          /* +0x60 */
    vt_XGameSaveGetContainerInfo,               /* +0x68 */
    vt_XGameSaveEnumerateContainerInfo,         /* +0x70 */
    vt_XGameSaveEnumerateContainerInfoByName,   /* +0x78 */
    vt_XGameSaveCreateContainer,                /* +0x80 */
    vt_XGameSaveCloseContainer,                 /* +0x88 */
    vt_XGameSaveEnumerateBlobInfo,              /* +0x90 */
    vt_XGameSaveEnumerateBlobInfoByName,        /* +0x98 */
    vt_XGameSaveReadBlobData,                   /* +0xA0 */
    vt_XGameSaveReadBlobDataAsync,              /* +0xA8 */
    vt_XGameSaveReadBlobDataResult,             /* +0xB0 */
    vt_XGameSaveCreateUpdate,                   /* +0xB8 */
    vt_XGameSaveCloseUpdate,                    /* +0xC0 */
    vt_XGameSaveSubmitBlobWrite,                /* +0xC8 */
    vt_XGameSaveSubmitBlobDelete,               /* +0xD0 */
    vt_XGameSaveSubmitUpdate,                   /* +0xD8 */
    vt_XGameSaveSubmitUpdateAsync,              /* +0xE0 */
    vt_XGameSaveSubmitUpdateResult,             /* +0xE8 */
    vt_XGameSaveFilesGetFolderWithUiAsync,      /* +0xF0 */
    vt_XGameSaveFilesGetFolderWithUiResult,     /* +0xF8 */
    vt_XGameSaveFilesGetRemainingQuota,         /* +0x100 */
    xgri_stub_ok,
};
xgri_iface g_iface_gamesave = { gamesave_vtable };

/* ------------------------------------------------------------------
 * XGameUi
 * ------------------------------------------------------------------ */

static HRESULT WINAPI vt_XGameUiMessageDialogAsync( void *self, XAsyncBlock *async,
                                                    const char *title, const char *content,
                                                    const char *b1, const char *b2, const char *b3,
                                                    uint32_t def_btn, uint32_t cancel_btn )
{
    uint32_t btn = def_btn;
    TRACE( "(title=%s, content=%s) -> btn=%u\n", debugstr_a(title), debugstr_a(content), btn );
    return xasync_complete_immediate( async, (const void *)vt_XGameUiMessageDialogAsync,
                                      "XGameUiShowMessageDialogAsync", S_OK, &btn, sizeof(btn) );
}

static HRESULT WINAPI vt_XGameUiMessageDialogResult( void *self, XAsyncBlock *async, uint32_t *out )
{
    return xasync_get_result_internal( async, (const void *)vt_XGameUiMessageDialogAsync,
                                       sizeof(*out), out, NULL );
}

static HRESULT WINAPI vt_XGameUiSimpleAsync( void *self, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XGameUiSimpleAsync,
                                      "XGameUiAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XGameUiSimpleResult( void *self, XAsyncBlock *async )
{
    return xasync_get_result_internal( async, (const void *)vt_XGameUiSimpleAsync, 0, NULL, NULL );
}

static HRESULT WINAPI vt_XGameUiPlayerPickerAsync( void *self, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XGameUiPlayerPickerAsync,
                                      "XGameUiShowPlayerPickerAsync", E_ABORT, NULL, 0 );
}

static HRESULT WINAPI vt_XGameUiPlayerPickerCount( void *self, XAsyncBlock *async, uint32_t *count )
{
    if (count) *count = 0;
    return xasync_get_status_internal( async, true );
}

static HRESULT WINAPI vt_XGameUiPlayerPickerResult( void *self, XAsyncBlock *async, uint32_t count,
                                                    uint64_t *xuids, uint32_t *used )
{
    if (used) *used = 0;
    return xasync_get_status_internal( async, true );
}

static HRESULT WINAPI vt_XGameUiTextEntryAsync( void *self, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XGameUiTextEntryAsync,
                                      "XGameUiShowTextEntryAsync", E_ABORT, NULL, 0 );
}

static HRESULT WINAPI vt_XGameUiTextEntrySize( void *self, XAsyncBlock *async, uint32_t *size )
{
    if (size) *size = 0;
    return xasync_get_status_internal( async, true );
}

static HRESULT WINAPI vt_XGameUiTextEntryResult( void *self, XAsyncBlock *async, uint32_t size,
                                                 char *buf, uint32_t *used )
{
    if (used) *used = 0;
    return xasync_get_status_internal( async, true );
}

static const void * const gameui_vtable[] =
{
    xgri_QueryInterface,            /* +0x00 */
    xgri_AddRef,                    /* +0x08 */
    xgri_Release,                   /* +0x10 */
    vt_XGameUiMessageDialogAsync,   /* +0x18 */
    vt_XGameUiMessageDialogResult,  /* +0x20 */
    vt_XGameUiSimpleAsync,          /* +0x28 SendGameInviteAsync */
    vt_XGameUiSimpleResult,         /* +0x30 */
    vt_XGameUiSimpleAsync,          /* +0x38 ShowPlayerProfileCardAsync */
    vt_XGameUiSimpleResult,         /* +0x40 */
    vt_XGameUiSimpleAsync,          /* +0x48 ShowAchievementsAsync */
    vt_XGameUiSimpleResult,         /* +0x50 */
    vt_XGameUiPlayerPickerAsync,    /* +0x58 ShowPlayerPickerAsync */
    vt_XGameUiPlayerPickerCount,    /* +0x60 */
    vt_XGameUiPlayerPickerResult,   /* +0x68 */
    vt_XGameUiSimpleAsync,          /* +0x70 ShowErrorDialogAsync */
    vt_XGameUiSimpleResult,         /* +0x78 */
    xgri_stub_ok,                   /* +0x80 SetNotificationPositionHint */
    vt_XGameUiTextEntryAsync,       /* +0x88 ShowTextEntryAsync */
    vt_XGameUiTextEntrySize,        /* +0x90 */
    vt_XGameUiTextEntryResult,      /* +0x98 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0xA0..+0xB8 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0xC0..+0xD8 */
    xgri_stub_ok, xgri_stub_ok,                             /* +0xE0..+0xE8 */
    vt_XGameUiSimpleAsync,          /* +0xF0 ShowMultiplayerActivityGameInviteAsync */
    vt_XGameUiSimpleResult,         /* +0xF8 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x100..+0x118 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, xgri_stub_ok, /* +0x120..+0x138 */
    vt_XGameUiSimpleAsync,          /* +0x140 ShowStateShareAsync */
    vt_XGameUiSimpleResult,         /* +0x148 */
    xgri_stub_ok,                   /* +0x150 SetUiCallbacks */
};
xgri_iface g_iface_gameui = { gameui_vtable };

/* ------------------------------------------------------------------
 * Speech / Accessibility (silent 16 kHz mono PCM WAV stream)
 * ------------------------------------------------------------------ */

static const BYTE g_silent_wav[44] =
{
    'R','I','F','F', 0x24,0x00,0x00,0x00, 'W','A','V','E',
    'f','m','t',' ', 0x10,0x00,0x00,0x00, 0x01,0x00, 0x01,0x00,
    0x80,0x3E,0x00,0x00, 0x00,0x7D,0x00,0x00, 0x02,0x00, 0x10,0x00,
    'd','a','t','a', 0x00,0x00,0x00,0x00
};

static HRESULT WINAPI vt_XSpeechSynthesizerCreate( void *self, void **out )
{
    if (!out) return E_INVALIDARG;
    *out = (void *)0x53504301;
    return S_OK;
}

static HRESULT WINAPI vt_XSpeechSynthesizerCreateStream( void *self, void *synth, const char *text, void **out )
{
    if (!out) return E_INVALIDARG;
    *out = (void *)0x53545202;
    return S_OK;
}

static HRESULT WINAPI vt_XSpeechSynthesizerGetStreamDataSize( void *self, void *stream, size_t *out )
{
    if (!out) return E_INVALIDARG;
    *out = sizeof(g_silent_wav);
    return S_OK;
}

static HRESULT WINAPI vt_XSpeechSynthesizerGetStreamData( void *self, void *stream, size_t size,
                                                          void *buf, size_t *used )
{
    if (!buf || size < sizeof(g_silent_wav)) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, g_silent_wav, sizeof(g_silent_wav) );
    if (used) *used = sizeof(g_silent_wav);
    return S_OK;
}

static const void * const speech_vtable[] =
{
    xgri_QueryInterface,                   /* +0x00 */
    xgri_AddRef,                           /* +0x08 */
    xgri_Release,                          /* +0x10 */
    xgri_stub_ok,                          /* +0x18 */
    xgri_stub_ok,                          /* +0x20 */
    xgri_stub_ok,                          /* +0x28 */
    xgri_stub_ok,                          /* +0x30 */
    xgri_stub_ok,                          /* +0x38 */
    xgri_stub_ok,                          /* +0x40 EnumerateInstalledVoices */
    vt_XSpeechSynthesizerCreate,           /* +0x48 */
    xgri_stub_ok,                          /* +0x50 CloseHandle */
    xgri_stub_ok,                          /* +0x58 SetDefaultVoice */
    xgri_stub_ok,                          /* +0x60 SetCustomVoice */
    vt_XSpeechSynthesizerCreateStream,     /* +0x68 CreateStreamFromText */
    xgri_stub_ok,                          /* +0x70 CloseStreamHandle */
    vt_XSpeechSynthesizerGetStreamDataSize,/* +0x78 */
    vt_XSpeechSynthesizerGetStreamData,    /* +0x80 */
    xgri_stub_ok,                          /* +0x88 */
    xgri_stub_ok,                          /* +0x90 */
    xgri_stub_ok,                          /* +0x98 */
    xgri_stub_ok,                          /* +0xA0 */
    vt_XSpeechSynthesizerCreateStream,     /* +0xA8 CreateStreamFromSsml */
    xgri_stub_ok,
};
xgri_iface g_iface_speech = { speech_vtable };

/* ------------------------------------------------------------------
 * XPackage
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
    if (!out) return E_INVALIDARG;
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

static bool WINAPI vt_XPackageUpdateInstallationMonitor( void *self, void *h )
{
    return false;
}

static HRESULT WINAPI vt_XPackageRegisterInstallationProgressChanged( void *self, void *h, void *ctx,
                                                                      void *cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static bool WINAPI vt_XPackageUnregisterInstallationProgressChanged( void *self, void *h,
                                                                     XTaskQueueRegistrationToken tok, bool wait )
{
    return true;
}

static HRESULT WINAPI vt_XPackageGetUserLocale( void *self, size_t size, char *buf )
{
    static const char loc[] = "en-US";
    if (!buf || size < sizeof(loc)) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( buf, loc, sizeof(loc) );
    return S_OK;
}

static HRESULT WINAPI vt_XPackageFindChunkAvailability( void *self, const char *pkg_id,
                                                        uint32_t sel_cnt, const void *sels, uint32_t *avail )
{
    if (avail) *avail = 0; /* XPackageChunkAvailability_Ready */
    return S_OK;
}

static HRESULT WINAPI vt_XPackageGetMountPathSize( void *self, void *mount, size_t *out )
{
    char dir[MAX_PATH];
    if (!out) return E_INVALIDARG;
    get_exe_dir_a( dir, sizeof(dir) );
    *out = strlen( dir ) + 1;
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

static HRESULT WINAPI vt_XPackageMountWithUiAsync( void *self, const char *pkg_id, XAsyncBlock *async )
{
    void *mount = (void *)0x4D4E5401;
    return xasync_complete_immediate( async, (const void *)vt_XPackageMountWithUiAsync,
                                      "XPackageMountWithUiAsync", S_OK, &mount, sizeof(mount) );
}

static HRESULT WINAPI vt_XPackageMountWithUiResult( void *self, XAsyncBlock *async, void **out )
{
    if (!out) return E_INVALIDARG;
    return xasync_get_result_internal( async, (const void *)vt_XPackageMountWithUiAsync,
                                       sizeof(*out), out, NULL );
}

static HRESULT WINAPI vt_XPackageEnumeratePackages( void *self, uint32_t kind, uint32_t scope,
                                                    void *ctx, void *cb )
{
    return S_OK;
}

static HRESULT WINAPI vt_XPackageGetPackageKind( void *self, const char *pkg_id, uint32_t *kind )
{
    if (!kind) return E_INVALIDARG;
    *kind = 0; /* XPackageKind_Game */
    return S_OK;
}

static const void * const package_vtable[] =
{
    xgri_QueryInterface,                             /* +0x00 */
    xgri_AddRef,                                     /* +0x08 */
    xgri_Release,                                    /* +0x10 */
    vt_XPackageGetCurrentProcessPackageIdentifier,   /* +0x18 */
    vt_XPackageIsPackagedProcess,                    /* +0x20 */
    vt_XPackageCreateInstallationMonitor,            /* +0x28 */
    vt_XPackageCloseInstallationMonitorHandle,       /* +0x30 */
    vt_XPackageGetInstallationProgress,              /* +0x38 */
    vt_XPackageUpdateInstallationMonitor,            /* +0x40 */
    vt_XPackageRegisterInstallationProgressChanged,  /* +0x48 */
    vt_XPackageUnregisterInstallationProgressChanged,/* +0x50 */
    vt_XPackageGetUserLocale,                        /* +0x58 */
    vt_XPackageFindChunkAvailability,                /* +0x60 */
    xgri_stub_ok,                                    /* +0x68 EnumerateChunkAvailability */
    xgri_stub_ok,                                    /* +0x70 ChangeChunkInstallOrder */
    xgri_stub_ok,                                    /* +0x78 InstallChunks */
    xgri_stub_ok,                                    /* +0x80 InstallChunksAsync */
    xgri_stub_ok,                                    /* +0x88 InstallChunksResult */
    xgri_stub_ok,                                    /* +0x90 EstimateDownloadSize */
    xgri_stub_ok,                                    /* +0x98 UninstallChunks */
    xgri_stub_ok,                                    /* +0xA0 */
    xgri_stub_ok,                                    /* +0xA8 */
    vt_XUserUnregisterForChangeEvent,                /* +0xB0 UnregisterPackageInstalled */
    xgri_stub_ok,                                    /* +0xB8 */
    vt_XPackageGetMountPathSize,                     /* +0xC0 */
    vt_XPackageGetMountPath,                         /* +0xC8 */
    vt_XPackageCloseMountHandle,                     /* +0xD0 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok,        /* +0xD8..+0xE8 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok,        /* +0xF0..+0x100 */
    xgri_stub_ok, xgri_stub_ok, xgri_stub_ok,        /* +0x108..+0x118 */
    xgri_stub_ok,                                    /* +0x120 */
    vt_XPackageMountWithUiAsync,                     /* +0x128 */
    vt_XPackageMountWithUiResult,                    /* +0x130 */
    vt_XPackageEnumeratePackages,                    /* +0x138 */
    vt_XUserRegisterForChangeEvent,                  /* +0x140 RegisterPackageInstalled */
    vt_XPackageGetPackageKind,                       /* +0x148 */
};
xgri_iface g_iface_package = { package_vtable };

/* ------------------------------------------------------------------
 * XNetworking (exact GDK vtable offsets: ConnectivityHint is at +0x78!)
 * ------------------------------------------------------------------ */

struct xnet_connectivity_hint
{
    uint32_t connectivityLevel;    /* 1 = None (initialized, offline) */
    uint32_t connectivityCost;     /* 0 = Unknown */
    uint32_t ianaInterfaceType;    /* 0 = None */
    bool     networkInitialized;   /* true! Titles spin until this is true */
    bool     approachingDataLimit;
    bool     overDataLimit;
    bool     roaming;
};

struct xnet_tcp_stats
{
    uint64_t queued;
    uint64_t peak;
    uint64_t total;
    uint64_t dropped_over_max;
    uint64_t dropped_on_failure;
};

static uint64_t g_xnet_settings[3];

static HRESULT WINAPI vt_XNetworkingQueryPreferredLocalUdpMultiplayerPort( void *self, uint16_t *port )
{
    if (!port) return E_INVALIDARG;
    *port = 3074;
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
    if (!port) return E_INVALIDARG;
    *port = 3074;
    return xasync_get_result_internal( async, (const void *)vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync,
                                       sizeof(*port), port, NULL );
}

static HRESULT WINAPI vt_XNetworkingQuerySecurityInfoAsync( void *self, const char *url, XAsyncBlock *async )
{
    TRACE( "(url=%s) -> offline UNREACHABLE\n", debugstr_a(url) );
    return xasync_complete_immediate( async, (const void *)vt_XNetworkingQuerySecurityInfoAsync,
                                      "XNetworkingQuerySecurityInformationForUrlAsync",
                                      E_XNET_UNREACHABLE, NULL, 0 );
}

static HRESULT WINAPI vt_XNetworkingQuerySecurityInfoUtf16Async( void *self, const WCHAR *url, XAsyncBlock *async )
{
    TRACE( "(url=%s) -> offline UNREACHABLE\n", debugstr_w(url) );
    return xasync_complete_immediate( async, (const void *)vt_XNetworkingQuerySecurityInfoAsync,
                                      "XNetworkingQuerySecurityInformationForUrlUtf16Async",
                                      E_XNET_UNREACHABLE, NULL, 0 );
}

static HRESULT WINAPI vt_XNetworkingQuerySecurityInfoResultSize( void *self, XAsyncBlock *async, size_t *out )
{
    return xasync_get_result_size_internal( async, out );
}

static HRESULT WINAPI vt_XNetworkingQuerySecurityInfoResult( void *self, XAsyncBlock *async, size_t size,
                                                             size_t *used, void *buf, void **info )
{
    if (info) *info = NULL;
    return xasync_get_result_internal( async, (const void *)vt_XNetworkingQuerySecurityInfoAsync,
                                       size, buf, used );
}

static HRESULT WINAPI vt_XNetworkingVerifyServerCertificate( void *self, void *req, const void *info )
{
    return E_XNET_UNREACHABLE;
}

static HRESULT WINAPI vt_XNetworkingGetConnectivityHint( void *self, struct xnet_connectivity_hint *hint )
{
    if (!hint) return E_INVALIDARG;
    memset( hint, 0, sizeof(*hint) );
    hint->connectivityLevel = 1;    /* XNetworkingConnectivityLevelHint_None */
    hint->networkInitialized = true;
    return S_OK;
}

static HRESULT WINAPI vt_XNetworkingRegisterChanged( void *self, XTaskQueueHandle q, void *ctx,
                                                     void *cb, XTaskQueueRegistrationToken *tok )
{
    static LONG64 next_tok = 1;
    if (tok) tok->token = (uint64_t)InterlockedIncrement64( &next_tok );
    return S_OK;
}

static bool WINAPI vt_XNetworkingUnregisterChanged( void *self, XTaskQueueRegistrationToken tok, bool wait )
{
    return true;
}

static HRESULT WINAPI vt_XNetworkingQueryConfigSetting( void *self, uint32_t setting, uint64_t *out )
{
    if (!out || setting >= ARRAY_SIZE(g_xnet_settings)) return E_INVALIDARG;
    *out = g_xnet_settings[setting];
    return S_OK;
}

static HRESULT WINAPI vt_XNetworkingSetConfigSetting( void *self, uint32_t setting, uint64_t val )
{
    if (setting >= ARRAY_SIZE(g_xnet_settings)) return E_INVALIDARG;
    g_xnet_settings[setting] = val;
    return S_OK;
}

static HRESULT WINAPI vt_XNetworkingQueryStatistics( void *self, uint32_t kind, struct xnet_tcp_stats *out )
{
    if (!out || kind > 2) return E_INVALIDARG;
    memset( out, 0, sizeof(*out) );
    return S_OK;
}

static const void * const networking_vtable[] =
{
    xgri_QueryInterface,                                             /* +0x00 */
    xgri_AddRef,                                                     /* +0x08 */
    xgri_Release,                                                    /* +0x10 */
    vt_XNetworkingQueryPreferredLocalUdpMultiplayerPort,             /* +0x18 */
    vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync,        /* +0x20 */
    vt_XNetworkingQueryPreferredLocalUdpMultiplayerPortResult,       /* +0x28 */
    vt_XNetworkingRegisterChanged,                                   /* +0x30 port changed */
    vt_XNetworkingUnregisterChanged,                                 /* +0x38 */
    vt_XNetworkingQuerySecurityInfoAsync,                            /* +0x40 */
    vt_XNetworkingQuerySecurityInfoResultSize,                       /* +0x48 */
    vt_XNetworkingQuerySecurityInfoResult,                           /* +0x50 */
    vt_XNetworkingQuerySecurityInfoUtf16Async,                       /* +0x58 */
    vt_XNetworkingQuerySecurityInfoResultSize,                       /* +0x60 */
    vt_XNetworkingQuerySecurityInfoResult,                           /* +0x68 */
    vt_XNetworkingVerifyServerCertificate,                           /* +0x70 */
    vt_XNetworkingGetConnectivityHint,                               /* +0x78 */
    vt_XNetworkingRegisterChanged,                                   /* +0x80 hint changed */
    vt_XNetworkingUnregisterChanged,                                 /* +0x88 */
    vt_XNetworkingQueryConfigSetting,                                /* +0x90 */
    vt_XNetworkingSetConfigSetting,                                  /* +0x98 */
    vt_XNetworkingQueryStatistics,                                   /* +0xA0 */
    xgri_stub_ok,
};
xgri_iface g_iface_networking = { networking_vtable };

/* ------------------------------------------------------------------
 * XStore (Complete GDK vtable: offline full license, proper XAsync completions)
 * ------------------------------------------------------------------ */

#define E_XSTORE_NETWORK_ERROR ((HRESULT)0x89245301u)
#define E_XSTORE_ILLEGAL_CALL  ((HRESULT)0x8000000eu)

static int g_xstore_ctx_sentinel;
static int g_xstore_query_sentinel;
static int g_xstore_valid_lic;
static int g_xstore_invalid_lic;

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

static HRESULT xstore_offline_fail( XAsyncBlock *async, const char *what )
{
    TRACE( "(%s) -> offline E_XSTORE_NETWORK_ERROR\n", what );
    return xasync_complete_immediate( async, (const void *)xstore_offline_fail, what,
                                      E_XSTORE_NETWORK_ERROR, NULL, 0 );
}

static HRESULT WINAPI vt_XStoreStatusOnly( void *self, XAsyncBlock *async )
{
    return xasync_get_status_internal( async, false );
}

static HRESULT WINAPI vt_XStoreOutStatus( void *self, XAsyncBlock *async, void *out )
{
    return xasync_get_status_internal( async, false );
}

static HRESULT WINAPI vt_XStoreSizeStatus( void *self, XAsyncBlock *async, size_t *out )
{
    if (out) *out = 0;
    return xasync_get_status_internal( async, false );
}

static HRESULT WINAPI vt_XStoreStringStatus( void *self, XAsyncBlock *async, size_t sz, char *buf )
{
    return xasync_get_status_internal( async, false );
}

static HRESULT WINAPI vt_XStoreCountStatus( void *self, XAsyncBlock *async, uint32_t *out )
{
    if (out) *out = 0;
    return xasync_get_status_internal( async, false );
}

static HRESULT WINAPI vt_XStoreArrayStatus( void *self, XAsyncBlock *async, uint32_t cnt, void *out )
{
    return xasync_get_status_internal( async, false );
}

static HRESULT WINAPI vt_XStoreCreateContext( void *self, void *user, void **out )
{
    if (!out) return E_INVALIDARG;
    *out = &g_xstore_ctx_sentinel;
    return S_OK;
}

static void WINAPI vt_XStoreCloseHandle( void *self, void *h )
{
}

static HRESULT WINAPI vt_XStoreQueryAssociatedProductsAsync( void *self, void *ctx, uint32_t kinds,
                                                             uint32_t per_page, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryAssociatedProductsAsync" );
}

static HRESULT WINAPI vt_XStoreQueryProductsAsync( void *self, void *ctx, uint32_t kinds,
                                                   const char **store_ids, size_t id_cnt,
                                                   const char **filters, size_t filter_cnt,
                                                   XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryProductsAsync" );
}

static HRESULT WINAPI vt_XStoreQueryEntitledProductsAsync( void *self, void *ctx, uint32_t kinds,
                                                           uint32_t per_page, XAsyncBlock *async )
{
    void *q = &g_xstore_query_sentinel;
    TRACE( "(kinds=%#x) -> empty query\n", kinds );
    return xasync_complete_immediate( async, (const void *)vt_XStoreQueryEntitledProductsAsync,
                                      "XStoreQueryEntitledProductsAsync", S_OK, &q, sizeof(q) );
}

static HRESULT WINAPI vt_XStoreQueryProductForCurrentGameAsync( void *self, void *ctx, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryProductForCurrentGameAsync" );
}

static HRESULT WINAPI vt_XStoreQueryProductForPackageAsync( void *self, void *ctx, uint32_t kinds,
                                                            const char *pkg_id, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryProductForPackageAsync" );
}

static HRESULT WINAPI vt_XStoreQueryResult( void *self, XAsyncBlock *async, void **out )
{
    HRESULT st = xasync_get_status_internal( async, false );
    if (FAILED( st )) return st;
    if (!out) return E_INVALIDARG;
    return xasync_get_result_internal( async, NULL, sizeof(*out), out, NULL );
}

static HRESULT WINAPI vt_XStoreEnumerateProductsQuery( void *self, void *query, void *ctx, void *cb )
{
    return S_OK;
}

static bool WINAPI vt_XStoreProductsQueryHasMorePages( void *self, void *query )
{
    return false;
}

static HRESULT WINAPI vt_XStoreProductsQueryNextPageAsync( void *self, void *query, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XStoreProductsQueryNextPageAsync,
                                      "XStoreProductsQueryNextPageAsync", E_XSTORE_ILLEGAL_CALL, NULL, 0 );
}

static bool WINAPI vt_XStoreIsLicenseValid( void *self, void *lic )
{
    return lic == &g_xstore_valid_lic;
}

static HRESULT WINAPI vt_XStoreAcquireLicenseForPackageAsync( void *self, void *ctx, const char *pkg_id,
                                                              XAsyncBlock *async )
{
    char own_id[256];
    void *lic;
    get_package_identity_a( own_id, sizeof(own_id) );
    lic = (pkg_id && !strcmp( pkg_id, own_id )) ? (void *)&g_xstore_valid_lic : (void *)&g_xstore_invalid_lic;
    TRACE( "(pkg=%s) -> valid=%d\n", debugstr_a(pkg_id), lic == &g_xstore_valid_lic );
    return xasync_complete_immediate( async, (const void *)vt_XStoreAcquireLicenseForPackageAsync,
                                      "XStoreAcquireLicenseForPackageAsync", S_OK, &lic, sizeof(lic) );
}

static HRESULT WINAPI vt_XStoreAcquireLicenseForDurablesAsync( void *self, void *ctx, const char *store_id,
                                                               XAsyncBlock *async )
{
    void *lic = &g_xstore_invalid_lic;
    TRACE( "(store_id=%s) -> not owned\n", debugstr_a(store_id) );
    return xasync_complete_immediate( async, (const void *)vt_XStoreAcquireLicenseForPackageAsync,
                                      "XStoreAcquireLicenseForDurablesAsync", S_OK, &lic, sizeof(lic) );
}

static HRESULT WINAPI vt_XStoreAcquireLicenseResult( void *self, XAsyncBlock *async, void **lic )
{
    if (!lic) return E_INVALIDARG;
    return xasync_get_result_internal( async, (const void *)vt_XStoreAcquireLicenseForPackageAsync,
                                       sizeof(*lic), lic, NULL );
}

static HRESULT WINAPI vt_XStoreCanAcquireAsync( void *self, void *ctx, const char *id, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreCanAcquireLicenseAsync" );
}

static HRESULT WINAPI vt_XStoreQueryGameLicenseAsync( void *self, void *ctx, XAsyncBlock *async )
{
    struct xstore_game_license lic;
    memset( &lic, 0, sizeof(lic) );
    lstrcpynA( lic.skuStoreId, "0001", sizeof(lic.skuStoreId) );
    lic.isActive = true;
    lic.isTrial = false;
    lic.expirationDate = 0;
    TRACE( "() -> active full license\n" );
    return xasync_complete_immediate( async, (const void *)vt_XStoreQueryGameLicenseAsync,
                                      "XStoreQueryGameLicenseAsync", S_OK, &lic, sizeof(lic) );
}

static HRESULT WINAPI vt_XStoreQueryGameLicenseResult( void *self, XAsyncBlock *async,
                                                       struct xstore_game_license *lic )
{
    if (!lic) return E_INVALIDARG;
    return xasync_get_result_internal( async, (const void *)vt_XStoreQueryGameLicenseAsync,
                                       sizeof(*lic), lic, NULL );
}

static HRESULT WINAPI vt_XStoreQueryAddOnLicensesAsync( void *self, void *ctx, XAsyncBlock *async )
{
    TRACE( "() -> 0 add-ons\n" );
    return xasync_complete_immediate( async, (const void *)vt_XStoreQueryAddOnLicensesAsync,
                                      "XStoreQueryAddOnLicensesAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XStoreQueryAddOnLicensesCount( void *self, XAsyncBlock *async, uint32_t *out )
{
    HRESULT hr = xasync_get_status_internal( async, false );
    if (SUCCEEDED( hr ) && out) *out = 0;
    return hr;
}

static HRESULT WINAPI vt_XStoreQueryAddOnLicensesResult( void *self, XAsyncBlock *async, uint32_t count, void *out )
{
    HRESULT hr = xasync_get_status_internal( async, false );
    if (FAILED( hr )) return hr;
    return (count == 0) ? S_OK : E_INVALIDARG;
}

static HRESULT WINAPI vt_XStoreConsumableBalanceAsync( void *self, void *ctx, const char *store_id, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryConsumableBalanceRemainingAsync" );
}

static HRESULT WINAPI vt_XStoreReportFulfillmentAsync( void *self, void *ctx, const char *store_id,
                                                       uint32_t qty, const void *track_id, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreReportConsumableFulfillmentAsync" );
}

static HRESULT WINAPI vt_XStoreUserIdAsync( void *self, void *ctx, const char *ticket,
                                            const char *pub_uid, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreGetUserIdAsync" );
}

static HRESULT WINAPI vt_XStoreLicenseTokenAsync( void *self, void *ctx, const char **pids,
                                                  size_t cnt, const char *dev_str, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryLicenseTokenAsync" );
}

static HRESULT WINAPI vt_XStorePurchaseUiAsync( void *self, void *ctx, const char *store_id,
                                                const char *name, const char *json, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreShowPurchaseUIAsync" );
}

static HRESULT WINAPI vt_XStoreRateReviewUiAsync( void *self, void *ctx, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreShowRateAndReviewUIAsync" );
}

static HRESULT WINAPI vt_XStoreRedeemUiAsync( void *self, void *ctx, const char *tok,
                                              const char **allowed, size_t cnt, bool disallow_csv,
                                              XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreShowRedeemTokenUIAsync" );
}

static HRESULT WINAPI vt_XStoreQueryUpdatesAsync( void *self, void *ctx, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryGameAndDlcPackageUpdatesAsync" );
}

static HRESULT WINAPI vt_XStoreInstallAsync( void *self, void *ctx, const char **ids, size_t cnt, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreDownloadAndInstallPackagesAsync" );
}

static HRESULT WINAPI vt_XStoreGetPackageIdentifier( void *self, const char *store_id, size_t size, char *buf )
{
    return E_INVALIDARG;
}

static bool WINAPI vt_XStoreIsAvailabilityPurchasable( void *self, const void *avail )
{
    return false;
}

static HRESULT WINAPI vt_XStoreAssocUiAsync( void *self, void *ctx, const char *store_id,
                                             uint32_t kinds, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreShowAssociatedProductsUIAsync" );
}

static HRESULT WINAPI vt_XStoreProductPageUiAsync( void *self, void *ctx, const char *store_id, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreShowProductPageUIAsync" );
}

static HRESULT WINAPI vt_XStoreAssocForStoreIdAsync( void *self, void *ctx, const char *store_id,
                                                     uint32_t kinds, uint32_t per_page, XAsyncBlock *async )
{
    return xstore_offline_fail( async, "XStoreQueryAssociatedProductsForStoreIdAsync" );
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
    xgri_QueryInterface,                        /* +0x00 */
    xgri_AddRef,                                /* +0x08 */
    xgri_Release,                               /* +0x10 */
    vt_XStoreCreateContext,                     /* +0x18 */
    vt_XStoreCloseHandle,                       /* +0x20 */
    vt_XStoreQueryAssociatedProductsAsync,      /* +0x28 */
    vt_XStoreQueryResult,                       /* +0x30 */
    vt_XStoreQueryProductsAsync,                /* +0x38 */
    vt_XStoreQueryResult,                       /* +0x40 */
    vt_XStoreQueryEntitledProductsAsync,        /* +0x48 */
    vt_XStoreQueryResult,                       /* +0x50 */
    vt_XStoreQueryProductForCurrentGameAsync,   /* +0x58 */
    vt_XStoreQueryResult,                       /* +0x60 */
    vt_XStoreQueryProductForPackageAsync,       /* +0x68 */
    vt_XStoreQueryResult,                       /* +0x70 */
    vt_XStoreEnumerateProductsQuery,            /* +0x78 */
    vt_XStoreProductsQueryHasMorePages,         /* +0x80 */
    vt_XStoreProductsQueryNextPageAsync,        /* +0x88 */
    vt_XStoreQueryResult,                       /* +0x90 */
    vt_XStoreCloseHandle,                       /* +0x98 */
    vt_XStoreAcquireLicenseForPackageAsync,     /* +0xA0 */
    vt_XStoreAcquireLicenseResult,              /* +0xA8 */
    vt_XStoreIsLicenseValid,                    /* +0xB0 */
    vt_XStoreCloseHandle,                       /* +0xB8 */
    vt_XStoreCanAcquireAsync,                   /* +0xC0 */
    vt_XStoreOutStatus,                         /* +0xC8 */
    vt_XStoreCanAcquireAsync,                   /* +0xD0 */
    vt_XStoreOutStatus,                         /* +0xD8 */
    vt_XStoreQueryGameLicenseAsync,             /* +0xE0 */
    vt_XStoreQueryGameLicenseResult,            /* +0xE8 */
    vt_XStoreQueryAddOnLicensesAsync,           /* +0xF0 */
    vt_XStoreQueryAddOnLicensesCount,           /* +0xF8 */
    vt_XStoreQueryAddOnLicensesResult,          /* +0x100 */
    vt_XStoreConsumableBalanceAsync,            /* +0x108 */
    vt_XStoreCountStatus,                       /* +0x110 */
    vt_XStoreReportFulfillmentAsync,            /* +0x118 */
    vt_XStoreCountStatus,                       /* +0x120 */
    vt_XStoreUserIdAsync,                       /* +0x128 */
    vt_XStoreSizeStatus,                        /* +0x130 */
    vt_XStoreStringStatus,                      /* +0x138 */
    vt_XStoreUserIdAsync,                       /* +0x140 */
    vt_XStoreSizeStatus,                        /* +0x148 */
    vt_XStoreStringStatus,                      /* +0x150 */
    vt_XStoreLicenseTokenAsync,                 /* +0x158 */
    vt_XStoreSizeStatus,                        /* +0x160 */
    vt_XStoreStringStatus,                      /* +0x168 */
    xgri_stub_ok,                               /* +0x170 */
    xgri_stub_ok,                               /* +0x178 */
    xgri_stub_ok,                               /* +0x180 */
    vt_XStorePurchaseUiAsync,                   /* +0x188 */
    vt_XStoreStatusOnly,                        /* +0x190 */
    vt_XStoreRateReviewUiAsync,                 /* +0x198 */
    vt_XStoreOutStatus,                         /* +0x1A0 */
    vt_XStoreRedeemUiAsync,                     /* +0x1A8 */
    vt_XStoreStatusOnly,                        /* +0x1B0 */
    vt_XStoreQueryUpdatesAsync,                 /* +0x1B8 */
    vt_XStoreCountStatus,                       /* +0x1C0 */
    vt_XStoreArrayStatus,                       /* +0x1C8 */
    vt_XStoreInstallAsync,                      /* +0x1D0 */
    vt_XStoreStatusOnly,                        /* +0x1D8 */
    vt_XStoreInstallAsync,                      /* +0x1E0 */
    vt_XStoreStatusOnly,                        /* +0x1E8 */
    vt_XStoreInstallAsync,                      /* +0x1F0 */
    vt_XStoreCountStatus,                       /* +0x1F8 */
    vt_XStoreArrayStatus,                       /* +0x200 */
    vt_XStoreGetPackageIdentifier,              /* +0x208 */
    vt_XStoreRegisterLicenseEvent,              /* +0x210 */
    vt_XStoreUnregisterLicenseEvent,            /* +0x218 */
    vt_XStoreRegisterLicenseEvent,              /* +0x220 */
    vt_XStoreUnregisterLicenseEvent,            /* +0x228 */
    vt_XStoreIsAvailabilityPurchasable,         /* +0x230 */
    vt_XStoreAcquireLicenseForDurablesAsync,    /* +0x238 */
    vt_XStoreAcquireLicenseResult,              /* +0x240 */
    vt_XStoreAssocUiAsync,                      /* +0x248 */
    vt_XStoreStatusOnly,                        /* +0x250 */
    vt_XStoreProductPageUiAsync,                /* +0x258 */
    vt_XStoreStatusOnly,                        /* +0x260 */
    vt_XStoreAssocForStoreIdAsync,              /* +0x268 */
    vt_XStoreOutStatus,                         /* +0x270 */
    vt_XStoreInstallAsync,                      /* +0x278 */
    vt_XStoreCountStatus,                       /* +0x280 */
    vt_XStoreArrayStatus,                       /* +0x288 */
    vt_XStorePurchaseUiAsync,                   /* +0x290 */
    vt_XStoreStatusOnly,                        /* +0x298 */
};
xgri_iface g_iface_store = { store_vtable };

/* ------------------------------------------------------------------
 * XPersistentLocalStorage ({f4faf4d4-...} / {41a4e10c-...})
 * ------------------------------------------------------------------ */

struct xpls_space_info
{
    uint64_t availableFreeBytes;
    uint64_t totalFreeBytes;
    uint64_t usedBytes;
    uint64_t totalBytes;
};

static void get_pls_dir_a( char *out, size_t out_size )
{
    char local_app[MAX_PATH];
    if (!GetEnvironmentVariableA( "LOCALAPPDATA", local_app, sizeof(local_app) ))
        lstrcpynA( local_app, "C:\\users\\Public", sizeof(local_app) );
    snprintf( out, out_size, "%s\\WineGameOS\\Storage\\%08X\\",
              local_app, get_title_config()->title_id );
    ensure_dir_a( out );
}

static HRESULT WINAPI vt_XPlsGetPathSize( void *self, size_t *out )
{
    char dir[MAX_PATH];
    if (!out) return E_INVALIDARG;
    get_pls_dir_a( dir, sizeof(dir) );
    *out = strlen( dir ) + 1;
    return S_OK;
}

static HRESULT WINAPI vt_XPlsGetPath( void *self, size_t size, char *buf, size_t *used )
{
    char dir[MAX_PATH];
    size_t len;
    get_pls_dir_a( dir, sizeof(dir) );
    len = strlen( dir ) + 1;
    if (used) *used = len;
    if (!buf || size < len) return E_FAIL;
    memcpy( buf, dir, len );
    TRACE( "-> %s\n", dir );
    return S_OK;
}

static HRESULT WINAPI vt_XPlsGetSpaceInfo( void *self, struct xpls_space_info *out )
{
    uint64_t total = get_title_config()->storage_bytes;
    if (!out) return E_INVALIDARG;
    out->availableFreeBytes = total;
    out->totalFreeBytes = total;
    out->usedBytes = 0;
    out->totalBytes = total;
    return S_OK;
}

static HRESULT WINAPI vt_XPlsPromptUserForSpaceAsync( void *self, uint64_t bytes, XAsyncBlock *async )
{
    return xasync_complete_immediate( async, (const void *)vt_XPlsPromptUserForSpaceAsync,
                                      "XPersistentLocalStoragePromptUserForSpaceAsync", S_OK, NULL, 0 );
}

static HRESULT WINAPI vt_XPlsPromptUserForSpaceResult( void *self, XAsyncBlock *async )
{
    return xasync_get_result_internal( async, (const void *)vt_XPlsPromptUserForSpaceAsync, 0, NULL, NULL );
}

static const void * const storage_vtable[] =
{
    xgri_QueryInterface,               /* +0x00 */
    xgri_AddRef,                       /* +0x08 */
    xgri_Release,                      /* +0x10 */
    vt_XPlsGetPathSize,                /* +0x18 */
    vt_XPlsGetPath,                    /* +0x20 */
    vt_XPlsGetSpaceInfo,               /* +0x28 */
    vt_XPlsPromptUserForSpaceAsync,    /* +0x30 */
    vt_XPlsPromptUserForSpaceResult,   /* +0x38 */
    xgri_stub_ok,                      /* +0x40 MountForPackage */
};
xgri_iface g_iface_storage = { storage_vtable };

/* ------------------------------------------------------------------
 * AppCapture, GameActivation, Invites, Protocol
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

static const void * const invites_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XUserRegisterForChangeEvent,   /* +0x18 */
    vt_XUserUnregisterForChangeEvent, /* +0x20 */
    vt_XUserRegisterForChangeEvent,   /* +0x28 pending invites */
    vt_XUserUnregisterForChangeEvent, /* +0x30 */
    xgri_stub_ok,                     /* +0x38 accept pending invite */
};
xgri_iface g_iface_invites = { invites_vtable };

static const void * const activation_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XUserRegisterForChangeEvent,   /* +0x18 */
    vt_XUserUnregisterForChangeEvent, /* +0x20 */
    xgri_stub_ok,                     /* +0x28 XGameActivationAcceptPendingInvite */
};
xgri_iface g_iface_activation = { activation_vtable };

static const void * const protocol_vtable[] =
{
    xgri_QueryInterface,
    xgri_AddRef,
    xgri_Release,
    vt_XUserRegisterForChangeEvent,   /* +0x18 */
    vt_XUserUnregisterForChangeEvent, /* +0x20 */
};
xgri_iface g_iface_protocol = { protocol_vtable };
