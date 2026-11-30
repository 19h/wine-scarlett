/*
 * Xbox Game Runtime (xgameruntime.dll) entry points and GUID dispatch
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

#include "xgameruntime_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(xgameruntime);

HRESULT WINAPI xgri_QueryInterface( void *self, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    *out = self;
    return S_OK;
}

ULONG WINAPI xgri_AddRef( void *self )
{
    return 1;
}

ULONG WINAPI xgri_Release( void *self )
{
    return 1;
}

HRESULT WINAPI xgri_stub_ok( void *self )
{
    return S_OK;
}

/* Exact (provider, iid) dispatch table derived from GDK / Scarlett XGameRuntime API descriptors */
struct api_pair_entry
{
    GUID        provider;
    GUID        iid;
    xgri_iface *iface;
    const char *name;
};

static const GUID GUID_DISPLAY_PROVIDER      = { 0x03f0fe74, 0xfdd9, 0x4e5c, { 0xb6,0x30,0xf9,0x33,0x9c,0x47,0xac,0xc5 } };
static const GUID GUID_DISPLAY_IID           = { 0x35f07670, 0x706e, 0x4bfb, { 0x94,0x76,0x09,0x07,0x98,0xc5,0xeb,0xf3 } };
static const GUID GUID_ASYNC                 = { 0x073b7dcb, 0x1fcf, 0x4030, { 0x94,0xbe,0xe3,0xc9,0xeb,0x62,0x34,0x28 } };
static const GUID GUID_FEATURE               = { 0x8836fe87, 0xedb9, 0x4fe3, { 0x8d,0xad,0x05,0xf0,0xd2,0xcd,0x5b,0x40 } };
static const GUID GUID_GAMEEVENT             = { 0xbbfbdcc7, 0xbfe7, 0x409b, { 0xa5,0xca,0xed,0xf0,0x54,0x96,0x0b,0x4d } };
static const GUID GUID_TITLE_PROVIDER        = { 0x973a344e, 0x24bf, 0x4d0f, { 0x84,0x57,0x56,0xc5,0x34,0x89,0x2b,0x29 } };
static const GUID GUID_TITLE_IID             = { 0x2549f142, 0x6419, 0x4a06, { 0x97,0xb5,0x93,0x1a,0xab,0x7c,0x2f,0x34 } };
static const GUID GUID_SHELL                 = { 0x1b339674, 0x328d, 0x4283, { 0xa2,0x00,0x31,0x71,0xf1,0x8d,0x36,0x39 } };
static const GUID GUID_GAMESAVE_PROVIDER     = { 0x704c3f58, 0xe629, 0x4cc2, { 0xb1,0x97,0x30,0x51,0x1b,0x99,0x6f,0xe2 } };
static const GUID GUID_GAMESAVE_IID_2026     = { 0x1bfff3af, 0xf14a, 0x40a3, { 0x8e,0x35,0x9a,0xda,0x90,0x65,0x93,0xf9 } };
static const GUID GUID_GAMEUI_PROVIDER       = { 0xdfcd4649, 0x4ff8, 0x4043, { 0xba,0x07,0x35,0xd6,0x07,0xdf,0x98,0xb0 } };
static const GUID GUID_GAMEUI_IID_2026       = { 0xeaf669df, 0x5542, 0x4590, { 0x99,0xa3,0x8d,0xc0,0x61,0xf8,0x37,0xcc } };
static const GUID GUID_ANALYTICS             = { 0xb884675d, 0xb738, 0x4a9c, { 0x81,0x5d,0x9a,0x9a,0x1e,0x0c,0x6c,0x9b } };
static const GUID GUID_SYSID_PROVIDER        = { 0xe349bd1a, 0xfc20, 0x4e40, { 0xb9,0x9c,0x41,0x78,0xcc,0x6b,0x40,0x9f } };
static const GUID GUID_SYSID_IID             = { 0x6fd71f09, 0x7513, 0x4a50, { 0x9e,0xa9,0x6e,0x1a,0x90,0x65,0x7d,0x53 } };
static const GUID GUID_SYSID_IID_2026        = { 0x1861cf2e, 0xe18b, 0x4834, { 0xa9,0xf5,0xb4,0xa4,0xe6,0xef,0xb4,0xcf } };
static const GUID GUID_USER_PROVIDER         = { 0x01acd177, 0x91f9, 0x4763, { 0xa3,0x8e,0xcc,0xbb,0x55,0xce,0x32,0xe0 } };
static const GUID GUID_USER_IID              = { 0xeb9bf948, 0x18dc, 0x4d82, { 0xbb,0xcc,0x40,0xe0,0xa8,0x09,0xc4,0xc0 } };
static const GUID GUID_USER_GAMERTAG_IID     = { 0xcef4fac0, 0x7676, 0x4a94, { 0xa1,0x19,0x4c,0x43,0xf9,0xeb,0x5b,0x74 } };
static const GUID GUID_USER_DEVICE_PROVIDER  = { 0x7d824997, 0x10dc, 0x45ab, { 0x86,0xb7,0x27,0x37,0x76,0x7c,0x0b,0xf1 } };
static const GUID GUID_USER_DEVICE_IID       = { 0x0cc6a956, 0xe7e1, 0x4fdf, { 0x93,0x41,0x9d,0x5d,0xa6,0x49,0xeb,0xc8 } };
static const GUID GUID_SPEECH_PROVIDER       = { 0x3e241977, 0x6237, 0x41e9, { 0x85,0x59,0x10,0x2c,0x2d,0x99,0x83,0xf1 } };
static const GUID GUID_SPEECH_IID            = { 0xd722b373, 0x8c4d, 0x4692, { 0x9e,0x51,0xd6,0xad,0x9b,0x37,0xaa,0x7d } };
static const GUID GUID_PACKAGE_PROVIDER      = { 0xaf406016, 0xe850, 0x4aa8, { 0xa8,0x8d,0x2f,0x3d,0xcb,0x9d,0xac,0x7e } };
static const GUID GUID_PACKAGE_IID_2026      = { 0x0b9d556e, 0xab70, 0x43f4, { 0xba,0xa0,0x99,0x99,0xac,0x4c,0xb0,0x40 } };
static const GUID GUID_NET_PROVIDER          = { 0x37e56907, 0x2f10, 0x41e8, { 0xb7,0x2f,0x36,0xed,0xb1,0x85,0x33,0x1a } };
static const GUID GUID_NET_IID_2026          = { 0xbf2346b2, 0x39af, 0x4658, { 0xb5,0xea,0x44,0x71,0x3c,0x7e,0x83,0xb3 } };
static const GUID GUID_STORE_PROVIDER        = { 0x0dd112ac, 0x7c24, 0x448c, { 0xb9,0x2b,0x39,0x60,0xfb,0x5b,0xd3,0x0c } };
static const GUID GUID_STORE_IID_2026        = { 0xb09d803c, 0x2414, 0x4a05, { 0x82,0xc6,0x66,0xdf,0xdc,0x9e,0x9a,0x44 } };
static const GUID GUID_STORE_IID_ALT         = { 0x2d42fea5, 0xe71d, 0x4b76, { 0x97,0xcd,0xc5,0x0a,0xfb,0xb3,0xae,0x5d } };
static const GUID GUID_STORE_IID_STORE_ID    = { 0x5c48dedf, 0x0b67, 0x4492, { 0xa4,0xb5,0x68,0x29,0xb8,0xe7,0x96,0xe1 } };
static const GUID GUID_STORE_IID_AVAILABILITY= { 0x60b09f4e, 0x1b85, 0x45b1, { 0x82,0x6c,0x16,0x91,0x18,0xe2,0x30,0xe1 } };
static const GUID GUID_CAPTURE_PROVIDER      = { 0xa4f1aee2, 0x4bf1, 0x4485, { 0xb0,0x08,0xa7,0xc2,0x6d,0x52,0xac,0x27 } };
static const GUID GUID_CAPTURE_IID_2026      = { 0x22e672d7, 0xb4e3, 0x406c, { 0xbd,0x50,0x8f,0x0d,0x25,0x23,0x6f,0x9e } };
static const GUID GUID_STORAGE_PROVIDER      = { 0xf4faf4d4, 0x2d04, 0x4fce, { 0xb3,0xe0,0x47,0x4a,0x71,0x3a,0x3e,0x84 } };
static const GUID GUID_STORAGE_IID           = { 0xd29411df, 0x0794, 0x4553, { 0x8b,0x27,0x95,0xfc,0x02,0xd0,0xf7,0x5d } };
static const GUID GUID_STORAGE_IID_2026      = { 0x41a4e10c, 0x5a7e, 0x41d9, { 0x8c,0x37,0x37,0xbd,0xe6,0x2a,0x07,0xd6 } };
static const GUID GUID_INVITES_PROVIDER      = { 0x0651aae2, 0x4012, 0x4077, { 0xbf,0x84,0x8b,0x90,0x97,0x09,0x0e,0x2c } };
static const GUID GUID_PENDING_INVITES_IID   = { 0x014d1cc3, 0xbcfe, 0x41ff, { 0xb2,0xf0,0xe1,0xef,0x07,0x15,0x58,0x28 } };
static const GUID GUID_ACTIVATION_PROVIDER   = { 0x7f0fe8b8, 0xe075, 0x49ab, { 0x9a,0xa7,0xa1,0xe0,0x65,0x48,0x9a,0x9e } };
static const GUID GUID_ACTIVATION_IID        = { 0x2e4f76fe, 0x0fc7, 0x461e, { 0xab,0x4d,0xa4,0x49,0x94,0x34,0xc3,0xcf } };
static const GUID GUID_PROTOCOL_PROVIDER     = { 0x95fd18d2, 0x74dd, 0x4d7c, { 0xaa,0x1b,0x0b,0x51,0x82,0x76,0x65,0xd6 } };
static const GUID GUID_PROTOCOL_IID          = { 0x026b010c, 0x06c3, 0x4cdd, { 0xbb,0xcb,0x43,0xf2,0x29,0xdb,0x1c,0xff } };

static const struct api_pair_entry g_api_pairs[] =
{
    /* Display */
    { GUID_DISPLAY_PROVIDER,     GUID_DISPLAY_IID,         &g_iface_display,        "Display" },
    { GUID_DISPLAY_PROVIDER,     GUID_DISPLAY_PROVIDER,    &g_iface_display,        "Display" },
    /* Async / TaskQueue / Thread */
    { GUID_ASYNC,                GUID_ASYNC,               &g_iface_async,          "Async" },
    /* Feature */
    { GUID_FEATURE,              GUID_FEATURE,             &g_iface_feature,        "Feature" },
    /* GameEvent */
    { GUID_GAMEEVENT,            GUID_GAMEEVENT,           &g_iface_gameevent,      "GameEvent" },
    /* Title / Launch */
    { GUID_TITLE_PROVIDER,       GUID_TITLE_IID,           &g_iface_launch,         "Title" },
    { GUID_TITLE_PROVIDER,       GUID_TITLE_PROVIDER,      &g_iface_launch,         "Title" },
    /* Shell (LaunchUri / DisplayTimeout) */
    { GUID_SHELL,                GUID_SHELL,               &g_iface_appbroadcast,   "Shell" },
    /* GameSave */
    { GUID_GAMESAVE_PROVIDER,    GUID_GAMESAVE_IID_2026,   &g_iface_gamesave,       "GameSave" },
    { GUID_GAMESAVE_PROVIDER,    GUID_GAMESAVE_PROVIDER,   &g_iface_gamesave,       "GameSave" },
    /* GameUI */
    { GUID_GAMEUI_PROVIDER,      GUID_GAMEUI_IID_2026,     &g_iface_gameui,         "GameUI" },
    { GUID_GAMEUI_PROVIDER,      GUID_GAMEUI_PROVIDER,     &g_iface_gameui,         "GameUI" },
    /* System Analytics */
    { GUID_ANALYTICS,            GUID_ANALYTICS,           &g_iface_analytics,      "SystemAnalytics" },
    /* System IDs */
    { GUID_SYSID_PROVIDER,       GUID_SYSID_IID_2026,      &g_iface_sysid,          "SystemIds" },
    { GUID_SYSID_PROVIDER,       GUID_SYSID_IID,           &g_iface_sysid,          "SystemIds" },
    { GUID_SYSID_PROVIDER,       GUID_SYSID_PROVIDER,      &g_iface_sysid,          "SystemIds" },
    /* Users (separate vtables for main, gamertag, and devices!) */
    { GUID_USER_PROVIDER,        GUID_USER_GAMERTAG_IID,   &g_iface_users_gamertag, "UsersGamertag" },
    { GUID_USER_PROVIDER,        GUID_USER_IID,            &g_iface_users,          "Users" },
    { GUID_USER_PROVIDER,        GUID_USER_PROVIDER,       &g_iface_users,          "Users" },
    { GUID_USER_DEVICE_PROVIDER, GUID_USER_DEVICE_IID,     &g_iface_user_devices,   "UserDevices" },
    { GUID_USER_DEVICE_PROVIDER, GUID_USER_DEVICE_PROVIDER,&g_iface_user_devices,   "UserDevices" },
    /* Speech / Accessibility */
    { GUID_SPEECH_PROVIDER,      GUID_SPEECH_IID,          &g_iface_speech,         "Speech" },
    { GUID_SPEECH_PROVIDER,      GUID_SPEECH_PROVIDER,     &g_iface_speech,         "Speech" },
    /* Package */
    { GUID_PACKAGE_PROVIDER,     GUID_PACKAGE_IID_2026,    &g_iface_package,        "Package" },
    { GUID_PACKAGE_PROVIDER,     GUID_PACKAGE_PROVIDER,    &g_iface_package,        "Package" },
    /* Networking */
    { GUID_NET_PROVIDER,         GUID_NET_IID_2026,        &g_iface_networking,     "Networking" },
    { GUID_NET_PROVIDER,         GUID_NET_PROVIDER,        &g_iface_networking,     "Networking" },
    /* Store */
    { GUID_STORE_PROVIDER,       GUID_STORE_IID_2026,      &g_iface_store,          "Store" },
    { GUID_STORE_PROVIDER,       GUID_STORE_IID_ALT,       &g_iface_store,          "Store" },
    { GUID_STORE_PROVIDER,       GUID_STORE_IID_STORE_ID,  &g_iface_store,          "Store" },
    { GUID_STORE_PROVIDER,       GUID_STORE_IID_AVAILABILITY, &g_iface_store,       "Store" },
    { GUID_STORE_PROVIDER,       GUID_STORE_PROVIDER,      &g_iface_store,          "Store" },
    /* AppCapture */
    { GUID_CAPTURE_PROVIDER,     GUID_CAPTURE_IID_2026,    &g_iface_appcapture,     "AppCapture" },
    { GUID_CAPTURE_PROVIDER,     GUID_CAPTURE_PROVIDER,    &g_iface_appcapture,     "AppCapture" },
    /* PersistentLocalStorage */
    { GUID_STORAGE_PROVIDER,     GUID_STORAGE_IID_2026,    &g_iface_storage,        "PersistentLocalStorage" },
    { GUID_STORAGE_PROVIDER,     GUID_STORAGE_IID,         &g_iface_storage,        "PersistentLocalStorage" },
    { GUID_STORAGE_PROVIDER,     GUID_STORAGE_PROVIDER,    &g_iface_storage,        "PersistentLocalStorage" },
    /* Invites / Activation / Protocol */
    { GUID_INVITES_PROVIDER,     GUID_INVITES_PROVIDER,    &g_iface_invites,        "Invites" },
    { GUID_INVITES_PROVIDER,     GUID_PENDING_INVITES_IID, &g_iface_invites,        "Invites" },
    { GUID_ACTIVATION_PROVIDER,  GUID_ACTIVATION_IID,      &g_iface_activation,     "GameActivation" },
    { GUID_PROTOCOL_PROVIDER,    GUID_PROTOCOL_IID,        &g_iface_protocol,       "GameProtocol" },
};

static xgri_iface *find_api_pair( const GUID *api_id, const GUID *iid )
{
    size_t i;

    if (api_id && iid)
    {
        for (i = 0; i < ARRAY_SIZE(g_api_pairs); i++)
        {
            if (IsEqualGUID( api_id, &g_api_pairs[i].provider ) &&
                IsEqualGUID( iid, &g_api_pairs[i].iid ))
                return g_api_pairs[i].iface;
        }
    }

    /* Check unique IID match before falling back to provider match */
    if (iid)
    {
        for (i = 0; i < ARRAY_SIZE(g_api_pairs); i++)
            if (IsEqualGUID( iid, &g_api_pairs[i].iid ))
                return g_api_pairs[i].iface;
    }

    if (api_id)
    {
        for (i = 0; i < ARRAY_SIZE(g_api_pairs); i++)
            if (IsEqualGUID( api_id, &g_api_pairs[i].provider ) &&
                !IsEqualGUID( &g_api_pairs[i].iid, &GUID_USER_GAMERTAG_IID ))
                return g_api_pairs[i].iface;
    }

    return NULL;
}

HRESULT WINAPI QueryApiImpl( const GUID *api_id, const GUID *iid, void **out )
{
    xgri_iface *iface;

    TRACE( "(%s, %s, %p)\n", debugstr_guid(api_id), debugstr_guid(iid), out );
    if (!out) return E_POINTER;

    iface = find_api_pair( api_id, iid );
    if (!iface)
    {
        WARN( "Unknown XGameRuntime API GUID %s / %s\n", debugstr_guid(api_id), debugstr_guid(iid) );
        *out = NULL;
        return REGDB_E_CLASSNOTREG; /* 0x80040154 */
    }
    *out = iface;
    return S_OK;
}

HRESULT WINAPI InitializeApiImpl( uint32_t major, uint32_t minor )
{
    TRACE( "(%#x, %#x)\n", major, minor );
    return S_OK;
}

HRESULT WINAPI InitializeApiImplEx( uint32_t flags, void *options )
{
    TRACE( "(%#x, %p)\n", flags, options );
    return S_OK;
}

HRESULT WINAPI InitializeApiImplEx2( uint64_t ver1, uint64_t ver2, void *options )
{
    TRACE( "(%#I64x, %#I64x, %p)\n", ver1, ver2, options );
    return S_OK;
}

void WINAPI UninitializeApiImpl(void)
{
    TRACE( "()\n" );
}

void WINAPI XErrorReport( HRESULT hr, const char *message )
{
    WARN( "XErrorReport hr=%#lx msg=%s\n", hr, debugstr_a(message) );
}

HRESULT WINAPI DllCanUnloadNow(void)
{
    return S_FALSE;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls( inst );
    return TRUE;
}
