/*
 * Microsoft GameInput API implementation (gameinput.dll)
 *
 * Copyright 2024 Rémi Bernon for CodeWeavers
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

#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define COBJMACROS
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "initguid.h"
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "winternl.h"
#include "xinput.h"

#include "gameinput.h"
#include "kbm.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ginput);

#define GI_NUM_PADS       4
#define GI_DEV_FALLBACK   4
#define GI_DEV_KEYBOARD   5
#define GI_DEV_MOUSE      6
#define GI_MAX_DEVICES    7

#define GI_HISTORY_SIZE   256
#define GI_MAX_KEYS       16
#define GI_MAX_CALLBACKS  64
#define GI_MAX_EVENTS     256
#define GI_POLL_MS        8

#define GI_STATUS_ACTIVE  (GameInputDeviceConnected | GameInputDeviceInputEnabled | GameInputDeviceOutputEnabled)

enum gi_pad_source
{
    GI_SRC_NONE = 0,
    GI_SRC_EVDEV = 1,
    GI_SRC_XINPUT = 2,
    GI_SRC_KEYBOARD = 3,
};

typedef DWORD (WINAPI *PFN_XInputGetState)( DWORD, XINPUT_STATE * );
typedef DWORD (WINAPI *PFN_XInputSetState)( DWORD, XINPUT_VIBRATION * );

static PFN_XInputGetState pXInputGetState;
static PFN_XInputSetState pXInputSetState;
static BOOL xinput_probed;
static BOOL unix_call_ready;

static void ensure_xinput_loaded(void)
{
    HMODULE mod;
    if (xinput_probed) return;
    xinput_probed = TRUE;
    mod = LoadLibraryW( L"xinput1_4.dll" );
    if (!mod) mod = LoadLibraryW( L"xinput1_3.dll" );
    if (mod)
    {
        pXInputGetState = (PFN_XInputGetState)GetProcAddress( mod, "XInputGetState" );
        pXInputSetState = (PFN_XInputSetState)GetProcAddress( mod, "XInputSetState" );
    }
}

static DWORD gi_xinput_get_state( DWORD idx, XINPUT_STATE *st )
{
    ensure_xinput_loaded();
    if (!pXInputGetState) return ERROR_DEVICE_NOT_CONNECTED;
    return pXInputGetState( idx, st );
}

static DWORD gi_xinput_set_state( DWORD idx, XINPUT_VIBRATION *vib )
{
    ensure_xinput_loaded();
    if (!pXInputSetState) return ERROR_DEVICE_NOT_CONNECTED;
    return pXInputSetState( idx, vib );
}

static uint64_t get_timestamp_us(void)
{
    LARGE_INTEGER freq, cnt;
    QueryPerformanceFrequency( &freq );
    QueryPerformanceCounter( &cnt );
    if (!freq.QuadPart) return 0;
    return (uint64_t)(((double)cnt.QuadPart * 1000000.0) / (double)freq.QuadPart);
}

static GameInputGamepadButtons xinput_buttons_to_gi( WORD b )
{
    GameInputGamepadButtons out = GameInputGamepadNone;
    if (b & XINPUT_GAMEPAD_START)          out |= GameInputGamepadMenu;
    if (b & XINPUT_GAMEPAD_BACK)           out |= GameInputGamepadView;
    if (b & XINPUT_GAMEPAD_A)              out |= GameInputGamepadA;
    if (b & XINPUT_GAMEPAD_B)              out |= GameInputGamepadB;
    if (b & XINPUT_GAMEPAD_X)              out |= GameInputGamepadX;
    if (b & XINPUT_GAMEPAD_Y)              out |= GameInputGamepadY;
    if (b & XINPUT_GAMEPAD_DPAD_UP)        out |= GameInputGamepadDPadUp;
    if (b & XINPUT_GAMEPAD_DPAD_DOWN)      out |= GameInputGamepadDPadDown;
    if (b & XINPUT_GAMEPAD_DPAD_LEFT)      out |= GameInputGamepadDPadLeft;
    if (b & XINPUT_GAMEPAD_DPAD_RIGHT)     out |= GameInputGamepadDPadRight;
    if (b & XINPUT_GAMEPAD_LEFT_SHOULDER)  out |= GameInputGamepadLeftShoulder;
    if (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) out |= GameInputGamepadRightShoulder;
    if (b & XINPUT_GAMEPAD_LEFT_THUMB)     out |= GameInputGamepadLeftThumbstick;
    if (b & XINPUT_GAMEPAD_RIGHT_THUMB)    out |= GameInputGamepadRightThumbstick;
    return out;
}

static float norm_xinput_axis( SHORT v )
{
    float n = (v < 0) ? ((float)v / 32768.0f) : ((float)v / 32767.0f);
    if (n > -0.06f && n < 0.06f) return 0.0f;
    return n;
}

static GameInputUiNavigationButtons gamepad_to_ui_nav( GameInputGamepadButtons b )
{
    GameInputUiNavigationButtons nav = GameInputUiNavigationNone;
    if (b & GameInputGamepadMenu)          nav |= GameInputUiNavigationMenu;
    if (b & GameInputGamepadView)          nav |= GameInputUiNavigationView;
    if (b & GameInputGamepadA)             nav |= GameInputUiNavigationAccept;
    if (b & GameInputGamepadB)             nav |= GameInputUiNavigationCancel;
    if (b & GameInputGamepadX)             nav |= GameInputUiNavigationContext1;
    if (b & GameInputGamepadY)             nav |= GameInputUiNavigationContext2;
    if (b & GameInputGamepadDPadUp)        nav |= GameInputUiNavigationUp;
    if (b & GameInputGamepadDPadDown)      nav |= GameInputUiNavigationDown;
    if (b & GameInputGamepadDPadLeft)      nav |= GameInputUiNavigationLeft;
    if (b & GameInputGamepadDPadRight)     nav |= GameInputUiNavigationRight;
    if (b & GameInputGamepadLeftShoulder)  nav |= GameInputUiNavigationPageLeft;
    if (b & GameInputGamepadRightShoulder) nav |= GameInputUiNavigationPageRight;
    return nav;
}

/* Forward declarations */
struct gi_hub;
struct gi_device;
struct gi_reading;

/* ------------------------------------------------------------------
 * Reading object (ref-counted snapshot stored in device history ring)
 * ------------------------------------------------------------------ */

struct gi_reading
{
    v0_IGameInputReading   iface;
    LONG                   ref;
    GameInputKind          kind;
    uint64_t               seq;
    uint64_t               timestamp;
    struct gi_device      *device;
    GameInputGamepadState  gamepad;
    v0_GameInputMouseState mouse;
    uint32_t               key_count;
    GameInputKeyState      keys[GI_MAX_KEYS];
};

/* ------------------------------------------------------------------
 * Device object (static lifetime owned by gi_hub)
 * ------------------------------------------------------------------ */

struct gi_device
{
    v0_IGameInputDevice     iface;
    struct gi_hub          *hub;
    uint32_t                index;
    v0_GameInputDeviceInfo  info;
    GameInputGamepadInfo    gamepad_info;
    v0_GameInputKeyboardInfo keyboard_info;
    v0_GameInputMouseInfo   mouse_info;
    GameInputUiNavigationInfo ui_nav_info;
    GameInputString         display_name;
    char                    name_buf[128];
};

/* ------------------------------------------------------------------
 * Device slot state + callback registration + hub singleton
 * ------------------------------------------------------------------ */

struct gi_slot
{
    BOOL                connected;
    enum gi_pad_source  source;
    uint32_t            evdev_slot;
    uint64_t            seq;
    struct gi_reading  *history[GI_HISTORY_SIZE];
    uint32_t            hist_head;   /* index of oldest entry */
    uint32_t            hist_count;  /* number of valid entries */
};

struct gi_cb_reg
{
    BOOL                       active;
    GameInputCallbackToken     token;
    struct gi_device          *filter_device; /* NULL = any */
    GameInputKind              filter_kind;
    GameInputDeviceStatus      filter_status;
    void                      *context;
    v0_GameInputDeviceCallback callback;
};

struct gi_cb_event
{
    GameInputCallbackToken     token;
    void                      *context;
    v0_GameInputDeviceCallback callback;
    uint32_t                   device_index;
    uint64_t                   timestamp;
    GameInputDeviceStatus      current_status;
    GameInputDeviceStatus      previous_status;
};

struct gi_running_cb
{
    GameInputCallbackToken token;
    DWORD                  tid;
};

struct gi_hub
{
    v0_IGameInput        iface;
    CRITICAL_SECTION     cs;
    CONDITION_VARIABLE   cb_done_cv;
    HANDLE               poll_thread;
    HANDLE               stop_event;
    LONG64               next_token;
    struct gi_device     devices[GI_MAX_DEVICES];
    struct gi_slot       slots[GI_MAX_DEVICES];
    struct gi_cb_reg     callbacks[GI_MAX_CALLBACKS];
    struct gi_cb_event   pending[GI_MAX_EVENTS];
    uint32_t             pending_count;
    struct gi_running_cb running[GI_MAX_CALLBACKS];
    uint32_t             running_count;
    int64_t              mouse_x;
    int64_t              mouse_y;
    POINT                last_cursor;
    BOOL                 have_cursor;
    BOOL                 logged_first_input;
    BOOL                 kbm_enabled;
};

static struct gi_hub *g_hub;
static INIT_ONCE g_hub_once = INIT_ONCE_STATIC_INIT;

static inline struct gi_device *device_from_iface( v0_IGameInputDevice *iface )
{
    return CONTAINING_RECORD( iface, struct gi_device, iface );
}

static inline struct gi_reading *reading_from_iface( v0_IGameInputReading *iface )
{
    return CONTAINING_RECORD( iface, struct gi_reading, iface );
}

static inline struct gi_hub *hub_from_iface( v0_IGameInput *iface )
{
    return CONTAINING_RECORD( iface, struct gi_hub, iface );
}

static BOOL hub_device_valid( struct gi_hub *h, v0_IGameInputDevice *iface, uint32_t *out_idx )
{
    uint32_t i;
    if (!iface) return FALSE;
    for (i = 0; i < GI_MAX_DEVICES; i++)
    {
        if (&h->devices[i].iface == iface)
        {
            if (out_idx) *out_idx = i;
            return TRUE;
        }
    }
    return FALSE;
}

static struct gi_reading *slot_newest( struct gi_slot *slot )
{
    uint32_t idx;
    if (!slot->hist_count) return NULL;
    idx = (slot->hist_head + slot->hist_count - 1) % GI_HISTORY_SIZE;
    return slot->history[idx];
}

static struct gi_reading *slot_at( struct gi_slot *slot, uint32_t offset )
{
    return slot->history[(slot->hist_head + offset) % GI_HISTORY_SIZE];
}

static void slot_push_reading( struct gi_slot *slot, struct gi_reading *r )
{
    if (slot->hist_count == GI_HISTORY_SIZE)
    {
        struct gi_reading *old = slot->history[slot->hist_head];
        slot->history[slot->hist_head] = r;
        slot->hist_head = (slot->hist_head + 1) % GI_HISTORY_SIZE;
        if (old) v0_IGameInputReading_Release( &old->iface );
    }
    else
    {
        uint32_t idx = (slot->hist_head + slot->hist_count) % GI_HISTORY_SIZE;
        slot->history[idx] = r;
        slot->hist_count++;
    }
}

/* ------------------------------------------------------------------
 * v0_IGameInputDevice methods
 * ------------------------------------------------------------------ */

static HRESULT WINAPI device_QueryInterface( v0_IGameInputDevice *iface, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualGUID( riid, &IID_IUnknown ) || IsEqualGUID( riid, &IID_v0_IGameInputDevice ))
    {
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI device_AddRef( v0_IGameInputDevice *iface )
{
    return 1;
}

static ULONG WINAPI device_Release( v0_IGameInputDevice *iface )
{
    return 1;
}

static const v0_GameInputDeviceInfo * WINAPI device_GetDeviceInfo( v0_IGameInputDevice *iface )
{
    return &device_from_iface( iface )->info;
}

static GameInputDeviceStatus WINAPI device_GetDeviceStatus( v0_IGameInputDevice *iface )
{
    struct gi_device *dev = device_from_iface( iface );
    struct gi_hub *h = dev->hub;
    BOOL connected;

    EnterCriticalSection( &h->cs );
    connected = h->slots[dev->index].connected;
    LeaveCriticalSection( &h->cs );

    if (!connected) return GameInputDeviceNoStatus;
    if (dev->info.capabilities & GameInputDeviceCapabilityWireless)
        return GI_STATUS_ACTIVE | GameInputDeviceWireless;
    return GI_STATUS_ACTIVE;
}

static void WINAPI device_GetBatteryState( v0_IGameInputDevice *iface, GameInputBatteryState *state )
{
    if (!state) return;
    memset( state, 0, sizeof(*state) );
    state->status = GameInputBatteryUnknown;
}

static HRESULT WINAPI device_CreateForceFeedbackEffect( v0_IGameInputDevice *iface, uint32_t motor,
                                                        const GameInputForceFeedbackParams *params,
                                                        v0_IGameInputForceFeedbackEffect **effect )
{
    if (effect) *effect = NULL;
    return E_NOTIMPL;
}

static bool WINAPI device_IsForceFeedbackMotorPoweredOn( v0_IGameInputDevice *iface, uint32_t motor )
{
    return false;
}

static void WINAPI device_SetForceFeedbackMotorGain( v0_IGameInputDevice *iface, uint32_t motor, float gain )
{
}

static HRESULT WINAPI device_SetHapticMotorState( v0_IGameInputDevice *iface, uint32_t motor,
                                                  const GameInputHapticFeedbackParams *params )
{
    return S_OK;
}

static void WINAPI device_SetRumbleState( v0_IGameInputDevice *iface, const GameInputRumbleParams *params )
{
    struct gi_device *dev = device_from_iface( iface );
    struct gi_hub *h = dev->hub;
    enum gi_pad_source src;
    uint32_t ev_slot;
    WORD low = 0, high = 0;

    if (dev->index >= GI_NUM_PADS) return;

    if (params)
    {
        float lf = params->lowFrequency < 0.0f ? 0.0f : (params->lowFrequency > 1.0f ? 1.0f : params->lowFrequency);
        float hf = params->highFrequency < 0.0f ? 0.0f : (params->highFrequency > 1.0f ? 1.0f : params->highFrequency);
        low = (WORD)(lf * 65535.0f);
        high = (WORD)(hf * 65535.0f);
    }

    EnterCriticalSection( &h->cs );
    src = h->slots[dev->index].source;
    ev_slot = h->slots[dev->index].evdev_slot;
    LeaveCriticalSection( &h->cs );

    if (src == GI_SRC_EVDEV && unix_call_ready)
    {
        struct gi_unix_rumble_params rp;
        rp.slot = ev_slot;
        rp.low_frequency = low;
        rp.high_frequency = high;
        WINE_UNIX_CALL( unix_set_rumble, &rp );
    }
    else if (src == GI_SRC_XINPUT)
    {
        XINPUT_VIBRATION vib;
        vib.wLeftMotorSpeed = low;
        vib.wRightMotorSpeed = high;
        gi_xinput_set_state( dev->index, &vib );
    }
}

static void WINAPI device_SetInputSynchronizationState( v0_IGameInputDevice *iface, bool enabled ) {}
static void WINAPI device_SendInputSynchronizationHint( v0_IGameInputDevice *iface ) {}
static void WINAPI device_PowerOff( v0_IGameInputDevice *iface ) {}

static HRESULT WINAPI device_CreateRawDeviceReport( v0_IGameInputDevice *iface, uint32_t id,
                                                    GameInputRawDeviceReportKind kind,
                                                    IGameInputRawDeviceReport **report )
{
    if (report) *report = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI device_GetRawDeviceFeature( v0_IGameInputDevice *iface, uint32_t id,
                                                  IGameInputRawDeviceReport **report )
{
    if (report) *report = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI device_SetRawDeviceFeature( v0_IGameInputDevice *iface, IGameInputRawDeviceReport *report )
{
    return E_NOTIMPL;
}

static HRESULT WINAPI device_SendRawDeviceOutput( v0_IGameInputDevice *iface, IGameInputRawDeviceReport *report )
{
    return E_NOTIMPL;
}

static HRESULT WINAPI device_SendRawDeviceOutputWithResponse( v0_IGameInputDevice *iface,
                                                              IGameInputRawDeviceReport *req,
                                                              IGameInputRawDeviceReport **reply )
{
    if (reply) *reply = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI device_ExecuteRawDeviceIoControl( v0_IGameInputDevice *iface, uint32_t code,
                                                        size_t in_size, const void *input,
                                                        size_t out_size, void *output, size_t *size )
{
    if (size) *size = 0;
    return E_NOTIMPL;
}

static bool WINAPI device_AcquireExclusiveRawDeviceAccess( v0_IGameInputDevice *iface, uint64_t timeout_ms )
{
    return false;
}

static void WINAPI device_ReleaseExclusiveRawDeviceAccess( v0_IGameInputDevice *iface ) {}

static const v0_IGameInputDeviceVtbl gi_device_vtbl =
{
    device_QueryInterface,
    device_AddRef,
    device_Release,
    device_GetDeviceInfo,
    device_GetDeviceStatus,
    device_GetBatteryState,
    device_CreateForceFeedbackEffect,
    device_IsForceFeedbackMotorPoweredOn,
    device_SetForceFeedbackMotorGain,
    device_SetHapticMotorState,
    device_SetRumbleState,
    device_SetInputSynchronizationState,
    device_SendInputSynchronizationHint,
    device_PowerOff,
    device_CreateRawDeviceReport,
    device_GetRawDeviceFeature,
    device_SetRawDeviceFeature,
    device_SendRawDeviceOutput,
    device_SendRawDeviceOutputWithResponse,
    device_ExecuteRawDeviceIoControl,
    device_AcquireExclusiveRawDeviceAccess,
    device_ReleaseExclusiveRawDeviceAccess,
};

static void init_gi_device( struct gi_hub *h, uint32_t index )
{
    struct gi_device *dev = &h->devices[index];
    static const BYTE id_magic[8] = { 'W', 'I', 'N', 'E', 'G', 'I', '0', '0' };

    memset( dev, 0, sizeof(*dev) );
    dev->iface.lpVtbl = &gi_device_vtbl;
    dev->hub = h;
    dev->index = index;
    dev->info.infoSize = sizeof(dev->info);
    memcpy( dev->info.deviceId.value, id_magic, sizeof(id_magic) );
    dev->info.deviceId.value[31] = (BYTE)(index + 1);
    dev->info.deviceRootId = dev->info.deviceId;

    if (index <= GI_DEV_FALLBACK)
    {
        snprintf( dev->name_buf, sizeof(dev->name_buf), "%s",
                  index == GI_DEV_FALLBACK ? "Keyboard Stand-in Gamepad" : "Xbox Wireless Controller" );
        dev->info.deviceFamily = GameInputFamilyXboxOne;
        dev->info.capabilities = (index < GI_NUM_PADS) ? GameInputDeviceCapabilityWireless : GameInputDeviceCapabilityNone;
        dev->info.supportedInput = GameInputKindGamepad | GameInputKindUiNavigation;
        dev->info.supportedRumbleMotors = GameInputRumbleLowFrequency | GameInputRumbleHighFrequency;
        dev->info.vendorId = 0x045E;
        dev->info.productId = 0x0B12;
        dev->gamepad_info.menuButtonLabel = GameInputLabelXboxMenu;
        dev->gamepad_info.viewButtonLabel = GameInputLabelXboxView;
        dev->gamepad_info.aButtonLabel = GameInputLabelXboxA;
        dev->gamepad_info.bButtonLabel = GameInputLabelXboxB;
        dev->gamepad_info.xButtonLabel = GameInputLabelXboxX;
        dev->gamepad_info.yButtonLabel = GameInputLabelXboxY;
        dev->gamepad_info.dpadUpLabel = GameInputLabelXboxDPadUp;
        dev->gamepad_info.dpadDownLabel = GameInputLabelXboxDPadDown;
        dev->gamepad_info.dpadLeftLabel = GameInputLabelXboxDPadLeft;
        dev->gamepad_info.dpadRightLabel = GameInputLabelXboxDPadRight;
        dev->gamepad_info.leftShoulderButtonLabel = GameInputLabelXboxLeftShoulder;
        dev->gamepad_info.rightShoulderButtonLabel = GameInputLabelXboxRightShoulder;
        dev->gamepad_info.leftThumbstickButtonLabel = GameInputLabelXboxLeftStickButton;
        dev->gamepad_info.rightThumbstickButtonLabel = GameInputLabelXboxRightStickButton;
        dev->info.gamepadInfo = &dev->gamepad_info;
        dev->info.uiNavigationInfo = &dev->ui_nav_info;
    }
    else if (index == GI_DEV_KEYBOARD)
    {
        snprintf( dev->name_buf, sizeof(dev->name_buf), "Keyboard" );
        dev->info.deviceFamily = GameInputFamilyI8042;
        dev->info.supportedInput = GameInputKindKeyboard;
        dev->keyboard_info.kind = GameInputAnsiKeyboard;
        dev->keyboard_info.layout = 0x00000409;
        dev->keyboard_info.keyCount = 104;
        dev->keyboard_info.functionKeyCount = 12;
        dev->keyboard_info.maxSimultaneousKeys = GI_MAX_KEYS;
        dev->info.keyboardInfo = &dev->keyboard_info;
    }
    else
    {
        snprintf( dev->name_buf, sizeof(dev->name_buf), "Mouse" );
        dev->info.deviceFamily = GameInputFamilyHid;
        dev->info.supportedInput = GameInputKindMouse;
        dev->mouse_info.supportedButtons = GameInputMouseLeftButton | GameInputMouseRightButton |
                                           GameInputMouseMiddleButton | GameInputMouseButton4 | GameInputMouseButton5;
        dev->mouse_info.sampleRate = 125;
        dev->mouse_info.sensorDpi = 800;
        dev->mouse_info.hasWheelX = false;
        dev->mouse_info.hasWheelY = true;
        dev->info.mouseInfo = &dev->mouse_info;
    }

    dev->display_name.sizeInBytes = (uint32_t)strlen( dev->name_buf );
    dev->display_name.codePointCount = dev->display_name.sizeInBytes;
    dev->display_name.data = dev->name_buf;
    dev->info.displayName = &dev->display_name;
}

/* ------------------------------------------------------------------
 * v0_IGameInputReading methods
 * ------------------------------------------------------------------ */

static HRESULT WINAPI reading_QueryInterface( v0_IGameInputReading *iface, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualGUID( riid, &IID_IUnknown ) || IsEqualGUID( riid, &IID_v0_IGameInputReading ))
    {
        *out = iface;
        v0_IGameInputReading_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI reading_AddRef( v0_IGameInputReading *iface )
{
    return InterlockedIncrement( &reading_from_iface( iface )->ref );
}

static ULONG WINAPI reading_Release( v0_IGameInputReading *iface )
{
    struct gi_reading *r = reading_from_iface( iface );
    ULONG ref = InterlockedDecrement( &r->ref );
    if (!ref) HeapFree( GetProcessHeap(), 0, r );
    return ref;
}

static GameInputKind WINAPI reading_GetInputKind( v0_IGameInputReading *iface )
{
    return reading_from_iface( iface )->kind;
}

static uint64_t WINAPI reading_GetSequenceNumber( v0_IGameInputReading *iface, GameInputKind kind )
{
    return reading_from_iface( iface )->seq;
}

static uint64_t WINAPI reading_GetTimestamp( v0_IGameInputReading *iface )
{
    return reading_from_iface( iface )->timestamp;
}

static void WINAPI reading_GetDevice( v0_IGameInputReading *iface, v0_IGameInputDevice **device )
{
    struct gi_reading *r = reading_from_iface( iface );
    if (!device) return;
    *device = r->device ? &r->device->iface : NULL;
}

static bool WINAPI reading_GetRawReport( v0_IGameInputReading *iface, IGameInputRawDeviceReport **report )
{
    if (report) *report = NULL;
    return false;
}

static uint32_t WINAPI reading_GetControllerAxisCount( v0_IGameInputReading *iface ) { return 0; }
static uint32_t WINAPI reading_GetControllerAxisState( v0_IGameInputReading *iface, uint32_t count, float *state ) { return 0; }
static uint32_t WINAPI reading_GetControllerButtonCount( v0_IGameInputReading *iface ) { return 0; }
static uint32_t WINAPI reading_GetControllerButtonState( v0_IGameInputReading *iface, uint32_t count, bool *state ) { return 0; }
static uint32_t WINAPI reading_GetControllerSwitchCount( v0_IGameInputReading *iface ) { return 0; }
static uint32_t WINAPI reading_GetControllerSwitchState( v0_IGameInputReading *iface, uint32_t count, GameInputSwitchPosition *state ) { return 0; }

static uint32_t WINAPI reading_GetKeyCount( v0_IGameInputReading *iface )
{
    struct gi_reading *r = reading_from_iface( iface );
    if (!(r->kind & GameInputKindKeyboard)) return 0;
    return r->key_count;
}

static uint32_t WINAPI reading_GetKeyState( v0_IGameInputReading *iface, uint32_t count, GameInputKeyState *state )
{
    struct gi_reading *r = reading_from_iface( iface );
    uint32_t n;
    if (!state || !count || !(r->kind & GameInputKindKeyboard)) return 0;
    n = r->key_count < count ? r->key_count : count;
    memcpy( state, r->keys, n * sizeof(*state) );
    return n;
}

static bool WINAPI reading_GetMouseState( v0_IGameInputReading *iface, v0_GameInputMouseState *state )
{
    struct gi_reading *r = reading_from_iface( iface );
    if (!state || !(r->kind & GameInputKindMouse)) return false;
    *state = r->mouse;
    return true;
}

static uint32_t WINAPI reading_GetTouchCount( v0_IGameInputReading *iface ) { return 0; }
static uint32_t WINAPI reading_GetTouchState( v0_IGameInputReading *iface, uint32_t count, GameInputTouchState *state ) { return 0; }
static bool WINAPI reading_GetMotionState( v0_IGameInputReading *iface, GameInputMotionState *state ) { return false; }
static bool WINAPI reading_GetArcadeStickState( v0_IGameInputReading *iface, GameInputArcadeStickState *state ) { return false; }
static bool WINAPI reading_GetFlightStickState( v0_IGameInputReading *iface, GameInputFlightStickState *state ) { return false; }

static bool WINAPI reading_GetGamepadState( v0_IGameInputReading *iface, GameInputGamepadState *state )
{
    struct gi_reading *r = reading_from_iface( iface );
    if (!state || !(r->kind & GameInputKindGamepad)) return false;
    *state = r->gamepad;
    return true;
}

static bool WINAPI reading_GetRacingWheelState( v0_IGameInputReading *iface, GameInputRacingWheelState *state ) { return false; }

static bool WINAPI reading_GetUiNavigationState( v0_IGameInputReading *iface, GameInputUiNavigationState *state )
{
    struct gi_reading *r = reading_from_iface( iface );
    if (!state || !(r->kind & GameInputKindUiNavigation)) return false;
    state->buttons = gamepad_to_ui_nav( r->gamepad.buttons );
    return true;
}

static const v0_IGameInputReadingVtbl gi_reading_vtbl =
{
    reading_QueryInterface,
    reading_AddRef,
    reading_Release,
    reading_GetInputKind,
    reading_GetSequenceNumber,
    reading_GetTimestamp,
    reading_GetDevice,
    reading_GetRawReport,
    reading_GetControllerAxisCount,
    reading_GetControllerAxisState,
    reading_GetControllerButtonCount,
    reading_GetControllerButtonState,
    reading_GetControllerSwitchCount,
    reading_GetControllerSwitchState,
    reading_GetKeyCount,
    reading_GetKeyState,
    reading_GetMouseState,
    reading_GetTouchCount,
    reading_GetTouchState,
    reading_GetMotionState,
    reading_GetArcadeStickState,
    reading_GetFlightStickState,
    reading_GetGamepadState,
    reading_GetRacingWheelState,
    reading_GetUiNavigationState,
};

static struct gi_reading *alloc_reading( struct gi_device *dev, GameInputKind kind, uint64_t seq, uint64_t ts )
{
    struct gi_reading *r = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r) );
    if (!r) return NULL;
    r->iface.lpVtbl = &gi_reading_vtbl;
    r->ref = 1;
    r->kind = kind;
    r->seq = seq;
    r->timestamp = ts;
    r->device = dev;
    return r;
}

/* ------------------------------------------------------------------
 * Callback delivery + background host polling
 * ------------------------------------------------------------------ */

static BOOL reg_matches( const struct gi_cb_reg *reg, const struct gi_device *dev )
{
    if (!reg->active || !reg->callback) return FALSE;
    if (!(dev->info.supportedInput & reg->filter_kind)) return FALSE;
    if (reg->filter_device && reg->filter_device != dev) return FALSE;
    return TRUE;
}

static BOOL hub_token_active_locked( struct gi_hub *h, GameInputCallbackToken tok )
{
    uint32_t i;
    for (i = 0; i < GI_MAX_CALLBACKS; i++)
        if (h->callbacks[i].active && h->callbacks[i].token == tok)
            return TRUE;
    return FALSE;
}

static void hub_deliver_events( struct gi_hub *h, const struct gi_cb_event *events, uint32_t count )
{
    uint32_t i, j;
    DWORD tid = GetCurrentThreadId();

    for (i = 0; i < count; i++)
    {
        const struct gi_cb_event *ev = &events[i];
        BOOL run = FALSE;

        EnterCriticalSection( &h->cs );
        if (hub_token_active_locked( h, ev->token ) && h->running_count < GI_MAX_CALLBACKS)
        {
            h->running[h->running_count].token = ev->token;
            h->running[h->running_count].tid = tid;
            h->running_count++;
            run = TRUE;
        }
        LeaveCriticalSection( &h->cs );

        if (!run) continue;

        ev->callback( ev->token, ev->context, &h->devices[ev->device_index].iface,
                      ev->timestamp, ev->current_status, ev->previous_status );

        EnterCriticalSection( &h->cs );
        for (j = 0; j < h->running_count; j++)
        {
            if (h->running[j].token == ev->token && h->running[j].tid == tid)
            {
                h->running[j] = h->running[h->running_count - 1];
                h->running_count--;
                break;
            }
        }
        WakeAllConditionVariable( &h->cb_done_cv );
        LeaveCriticalSection( &h->cs );
    }
}

static void sample_keyboard( GameInputKeyState *keys_out, uint32_t *count_out, GameInputGamepadState *fallback_out )
{
    uint32_t vk, cnt = 0;
    GameInputGamepadButtons btns = GameInputGamepadNone;
    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
    float lt = 0.0f, rt = 0.0f;

    for (vk = 8; vk < 255; vk++)
    {
        if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
            vk == VK_XBUTTON1 || vk == VK_XBUTTON2)
            continue;
        if (!(GetAsyncKeyState( (int)vk ) & 0x8000))
            continue;
        if (cnt < GI_MAX_KEYS)
        {
            UINT sc = MapVirtualKeyW( vk, MAPVK_VK_TO_VSC_EX );
            keys_out[cnt].scanCode = sc;
            keys_out[cnt].codePoint = MapVirtualKeyW( vk, MAPVK_VK_TO_CHAR ) & 0xFFFF;
            keys_out[cnt].virtualKey = (uint8_t)vk;
            keys_out[cnt].isDeadKey = false;
            cnt++;
        }
    }

    /* Stand-in gamepad keyboard mapping (used only when no physical pad is connected) */
    if (GetAsyncKeyState( VK_RETURN ) & 0x8000 || GetAsyncKeyState( VK_SPACE ) & 0x8000) btns |= GameInputGamepadA;
    if (GetAsyncKeyState( VK_ESCAPE ) & 0x8000 || GetAsyncKeyState( VK_BACK ) & 0x8000)  btns |= GameInputGamepadB;
    if (GetAsyncKeyState( 'X' ) & 0x8000 || GetAsyncKeyState( 'E' ) & 0x8000)            btns |= GameInputGamepadX;
    if (GetAsyncKeyState( 'Y' ) & 0x8000 || GetAsyncKeyState( 'F' ) & 0x8000)            btns |= GameInputGamepadY;
    if (GetAsyncKeyState( VK_TAB ) & 0x8000)                                             btns |= GameInputGamepadView;
    if (GetAsyncKeyState( 'M' ) & 0x8000 || GetAsyncKeyState( 'P' ) & 0x8000)            btns |= GameInputGamepadMenu;
    if (GetAsyncKeyState( 'Q' ) & 0x8000)                                                btns |= GameInputGamepadLeftShoulder;
    if (GetAsyncKeyState( 'R' ) & 0x8000)                                                btns |= GameInputGamepadRightShoulder;
    if (GetAsyncKeyState( VK_LSHIFT ) & 0x8000)                                          btns |= GameInputGamepadLeftThumbstick;
    if (GetAsyncKeyState( VK_LCONTROL ) & 0x8000)                                        btns |= GameInputGamepadRightThumbstick;
    if (GetAsyncKeyState( VK_UP ) & 0x8000)                                              btns |= GameInputGamepadDPadUp;
    if (GetAsyncKeyState( VK_DOWN ) & 0x8000)                                            btns |= GameInputGamepadDPadDown;
    if (GetAsyncKeyState( VK_LEFT ) & 0x8000)                                            btns |= GameInputGamepadDPadLeft;
    if (GetAsyncKeyState( VK_RIGHT ) & 0x8000)                                           btns |= GameInputGamepadDPadRight;

    if (GetAsyncKeyState( 'A' ) & 0x8000) lx -= 1.0f;
    if (GetAsyncKeyState( 'D' ) & 0x8000) lx += 1.0f;
    if (GetAsyncKeyState( 'W' ) & 0x8000) ly += 1.0f;
    if (GetAsyncKeyState( 'S' ) & 0x8000) ly -= 1.0f;
    if (GetAsyncKeyState( 'J' ) & 0x8000) rx -= 1.0f;
    if (GetAsyncKeyState( 'L' ) & 0x8000) rx += 1.0f;
    if (GetAsyncKeyState( 'I' ) & 0x8000) ry += 1.0f;
    if (GetAsyncKeyState( 'K' ) & 0x8000) ry -= 1.0f;
    if (GetAsyncKeyState( 'Z' ) & 0x8000) lt = 1.0f;
    if (GetAsyncKeyState( 'C' ) & 0x8000) rt = 1.0f;

    *count_out = cnt;
    memset( fallback_out, 0, sizeof(*fallback_out) );
    fallback_out->buttons = btns;
    fallback_out->leftTrigger = lt;
    fallback_out->rightTrigger = rt;
    fallback_out->leftThumbstickX = lx;
    fallback_out->leftThumbstickY = ly;
    fallback_out->rightThumbstickX = rx;
    fallback_out->rightThumbstickY = ry;
}

static void queue_status_events_locked( struct gi_hub *h, uint32_t dev_idx, uint64_t ts,
                                        BOOL now_connected, struct gi_cb_event *out_events,
                                        uint32_t *out_count, uint32_t max_events )
{
    uint32_t i;
    GameInputDeviceStatus cur = now_connected ? GI_STATUS_ACTIVE : GameInputDeviceNoStatus;
    GameInputDeviceStatus prev = now_connected ? GameInputDeviceNoStatus : GI_STATUS_ACTIVE;

    for (i = 0; i < GI_MAX_CALLBACKS && *out_count < max_events; i++)
    {
        if (reg_matches( &h->callbacks[i], &h->devices[dev_idx] ) &&
            (h->callbacks[i].filter_status & (GameInputDeviceConnected | GameInputDeviceInputEnabled)))
        {
            struct gi_cb_event *ev = &out_events[(*out_count)++];
            ev->token = h->callbacks[i].token;
            ev->context = h->callbacks[i].context;
            ev->callback = h->callbacks[i].callback;
            ev->device_index = dev_idx;
            ev->timestamp = ts;
            ev->current_status = cur;
            ev->previous_status = prev;
        }
    }
}

static void update_pad_slot_locked( struct gi_hub *h, uint32_t dev_idx, BOOL connected,
                                    enum gi_pad_source src, uint32_t ev_slot,
                                    const GameInputGamepadState *pad, uint64_t ts,
                                    struct gi_cb_event *events, uint32_t *ev_count, uint32_t max_events )
{
    struct gi_slot *slot = &h->slots[dev_idx];
    BOOL was = slot->connected;

    slot->connected = connected;
    slot->source = connected ? src : GI_SRC_NONE;
    slot->evdev_slot = ev_slot;

    if (connected && pad)
    {
        struct gi_reading *last = slot_newest( slot );
        if (!was || !last || memcmp( &last->gamepad, pad, sizeof(*pad) ) != 0)
        {
            struct gi_reading *r;
            slot->seq++;
            r = alloc_reading( &h->devices[dev_idx],
                               GameInputKindGamepad | GameInputKindUiNavigation,
                               slot->seq, ts );
            if (r)
            {
                r->gamepad = *pad;
                slot_push_reading( slot, r );
            }
            if (!h->logged_first_input && pad->buttons)
            {
                h->logged_first_input = TRUE;
                TRACE( "First gamepad input on slot %u (%s): buttons=%#x lt=%.2f rt=%.2f\n",
                       dev_idx, h->devices[dev_idx].name_buf, pad->buttons,
                       pad->leftTrigger, pad->rightTrigger );
            }
        }
    }

    if (was != connected)
    {
        TRACE( "Gamepad slot %u (%s) %s\n", dev_idx, h->devices[dev_idx].name_buf,
               connected ? "CONNECTED" : "DISCONNECTED" );
        queue_status_events_locked( h, dev_idx, ts, connected, events, ev_count, max_events );
    }
}

static void hub_poll_once( struct gi_hub *h, struct kbm_state *kbm )
{
    struct gi_unix_poll_params unix_poll;
    BOOL unix_ok = FALSE;
    BOOL pad_conn[GI_NUM_PADS];
    enum gi_pad_source pad_src[GI_NUM_PADS];
    uint32_t pad_ev_slot[GI_NUM_PADS];
    GameInputGamepadState pad_state[GI_NUM_PADS];
    GameInputKeyState keys[GI_MAX_KEYS];
    uint32_t key_count = 0;
    GameInputGamepadState fallback_pad = {0};
    v0_GameInputMouseState mouse;
    POINT pt = { 0, 0 };
    BOOL have_pad = FALSE;
    uint32_t i, ev_count = 0;
    struct gi_cb_event events[GI_MAX_EVENTS];
    uint64_t ts;

    memset( &unix_poll, 0, sizeof(unix_poll) );
    memset( pad_conn, 0, sizeof(pad_conn) );
    memset( pad_src, 0, sizeof(pad_src) );
    memset( pad_ev_slot, 0, sizeof(pad_ev_slot) );
    memset( pad_state, 0, sizeof(pad_state) );

    /* 1. Poll host devices OUTSIDE hub->cs */
    if (unix_call_ready && WINE_UNIX_CALL( unix_poll_gamepads, &unix_poll ) == STATUS_SUCCESS)
        unix_ok = TRUE;

    for (i = 0; i < GI_NUM_PADS; i++)
    {
        if (unix_ok && unix_poll.pads[i].connected)
        {
            pad_conn[i] = TRUE;
            pad_src[i] = GI_SRC_EVDEV;
            pad_ev_slot[i] = i;
            pad_state[i].buttons = (GameInputGamepadButtons)unix_poll.pads[i].buttons;
            pad_state[i].leftTrigger = unix_poll.pads[i].left_trigger;
            pad_state[i].rightTrigger = unix_poll.pads[i].right_trigger;
            pad_state[i].leftThumbstickX = unix_poll.pads[i].left_x;
            pad_state[i].leftThumbstickY = unix_poll.pads[i].left_y;
            pad_state[i].rightThumbstickX = unix_poll.pads[i].right_x;
            pad_state[i].rightThumbstickY = unix_poll.pads[i].right_y;
            have_pad = TRUE;
        }
        else
        {
            XINPUT_STATE xst;
            memset( &xst, 0, sizeof(xst) );
            if (gi_xinput_get_state( i, &xst ) == ERROR_SUCCESS)
            {
                pad_conn[i] = TRUE;
                pad_src[i] = GI_SRC_XINPUT;
                pad_state[i].buttons = xinput_buttons_to_gi( xst.Gamepad.wButtons );
                pad_state[i].leftTrigger = (float)xst.Gamepad.bLeftTrigger / 255.0f;
                pad_state[i].rightTrigger = (float)xst.Gamepad.bRightTrigger / 255.0f;
                pad_state[i].leftThumbstickX = norm_xinput_axis( xst.Gamepad.sThumbLX );
                pad_state[i].leftThumbstickY = norm_xinput_axis( xst.Gamepad.sThumbLY );
                pad_state[i].rightThumbstickX = norm_xinput_axis( xst.Gamepad.sThumbRX );
                pad_state[i].rightThumbstickY = norm_xinput_axis( xst.Gamepad.sThumbRY );
                have_pad = TRUE;
            }
        }
    }

    /* Keep a single player-one device through physical pad hotplug. Preserve
     * the real source for rumble, and avoid sending the same keys twice. */
    if (h->kbm_enabled)
    {
        if (!pad_conn[0]) pad_src[0] = GI_SRC_KEYBOARD;
        pad_conn[0] = TRUE;
        have_pad = TRUE;
        if (kbm) kbm_poll( kbm, &pad_state[0] );
    }
    else sample_keyboard( keys, &key_count, &fallback_pad );

    memset( &mouse, 0, sizeof(mouse) );
    GetCursorPos( &pt );
    if (GetAsyncKeyState( VK_LBUTTON ) & 0x8000) mouse.buttons |= GameInputMouseLeftButton;
    if (GetAsyncKeyState( VK_RBUTTON ) & 0x8000) mouse.buttons |= GameInputMouseRightButton;
    if (GetAsyncKeyState( VK_MBUTTON ) & 0x8000) mouse.buttons |= GameInputMouseMiddleButton;
    if (GetAsyncKeyState( VK_XBUTTON1 ) & 0x8000) mouse.buttons |= GameInputMouseButton4;
    if (GetAsyncKeyState( VK_XBUTTON2 ) & 0x8000) mouse.buttons |= GameInputMouseButton5;

    ts = get_timestamp_us();

    /* 2. Commit readings & collect pending/transition callback events under lock */
    EnterCriticalSection( &h->cs );

    /* Drain any queued AsyncEnumeration events first */
    if (h->pending_count)
    {
        uint32_t take = h->pending_count < GI_MAX_EVENTS ? h->pending_count : GI_MAX_EVENTS;
        memcpy( events, h->pending, take * sizeof(*events) );
        ev_count = take;
        h->pending_count = 0;
    }

    /* Update physical gamepad slots 0..3 */
    for (i = 0; i < GI_NUM_PADS; i++)
    {
        if (pad_conn[i] && pad_src[i] == GI_SRC_EVDEV)
        {
            struct gi_device *dev = &h->devices[i];
            if (unix_poll.pads[i].vendor_id) dev->info.vendorId = unix_poll.pads[i].vendor_id;
            if (unix_poll.pads[i].product_id) dev->info.productId = unix_poll.pads[i].product_id;
            dev->info.revisionNumber = unix_poll.pads[i].revision;
            dev->info.capabilities = unix_poll.pads[i].wireless ? GameInputDeviceCapabilityWireless
                                                                : GameInputDeviceCapabilityNone;
            if (unix_poll.pads[i].name[0])
            {
                snprintf( dev->name_buf, sizeof(dev->name_buf), "%s", unix_poll.pads[i].name );
                dev->display_name.sizeInBytes = (uint32_t)strlen( dev->name_buf );
                dev->display_name.codePointCount = dev->display_name.sizeInBytes;
            }
        }
        update_pad_slot_locked( h, i, pad_conn[i], pad_src[i], pad_ev_slot[i], &pad_state[i],
                                ts, events, &ev_count, GI_MAX_EVENTS );
    }

    /* Only offer the legacy stand-in when all normal slots are empty. */
    update_pad_slot_locked( h, GI_DEV_FALLBACK, !have_pad, GI_SRC_KEYBOARD, 0, &fallback_pad,
                            ts, events, &ev_count, GI_MAX_EVENTS );

    /* Update keyboard device */
    {
        struct gi_slot *kslot = &h->slots[GI_DEV_KEYBOARD];
        struct gi_reading *last = slot_newest( kslot );
        BOOL was = kslot->connected;
        BOOL changed = !was || !last || last->key_count != key_count ||
                       (key_count && memcmp( last->keys, keys, key_count * sizeof(*keys) ) != 0);
        kslot->connected = TRUE;
        if (changed)
        {
            struct gi_reading *r;
            kslot->seq++;
            r = alloc_reading( &h->devices[GI_DEV_KEYBOARD], GameInputKindKeyboard, kslot->seq, ts );
            if (r)
            {
                r->key_count = key_count;
                if (key_count) memcpy( r->keys, keys, key_count * sizeof(*keys) );
                slot_push_reading( kslot, r );
            }
        }
        if (!was)
            queue_status_events_locked( h, GI_DEV_KEYBOARD, ts, TRUE, events, &ev_count, GI_MAX_EVENTS );
    }

    /* Update mouse device */
    {
        struct gi_slot *mslot = &h->slots[GI_DEV_MOUSE];
        struct gi_reading *last = slot_newest( mslot );
        BOOL was = mslot->connected;
        if (h->have_cursor)
        {
            h->mouse_x += (int64_t)(pt.x - h->last_cursor.x);
            h->mouse_y += (int64_t)(pt.y - h->last_cursor.y);
        }
        h->last_cursor = pt;
        h->have_cursor = TRUE;
        mouse.positionX = h->mouse_x;
        mouse.positionY = h->mouse_y;

        mslot->connected = TRUE;
        if (!was || !last || memcmp( &last->mouse, &mouse, sizeof(mouse) ) != 0)
        {
            struct gi_reading *r;
            mslot->seq++;
            r = alloc_reading( &h->devices[GI_DEV_MOUSE], GameInputKindMouse, mslot->seq, ts );
            if (r)
            {
                r->mouse = mouse;
                slot_push_reading( mslot, r );
            }
        }
        if (!was)
            queue_status_events_locked( h, GI_DEV_MOUSE, ts, TRUE, events, &ev_count, GI_MAX_EVENTS );
    }

    LeaveCriticalSection( &h->cs );

    /* 3. Deliver callbacks OUTSIDE lock */
    if (ev_count)
        hub_deliver_events( h, events, ev_count );
}

static DWORD WINAPI hub_poll_thread_proc( void *param )
{
    struct gi_hub *h = param;
    struct kbm_state kbm = {0};

    if (h->kbm_enabled) kbm_init( &kbm );
    while (WaitForSingleObject( h->stop_event, GI_POLL_MS ) == WAIT_TIMEOUT)
        hub_poll_once( h, &kbm );
    if (h->kbm_enabled) kbm_destroy( &kbm );
    return 0;
}

/* ------------------------------------------------------------------
 * IGameInputDispatcher
 * ------------------------------------------------------------------ */

struct gi_dispatcher
{
    IGameInputDispatcher iface;
    LONG                 ref;
    HANDLE               event;
};

static inline struct gi_dispatcher *disp_from_iface( IGameInputDispatcher *iface )
{
    return CONTAINING_RECORD( iface, struct gi_dispatcher, iface );
}

static HRESULT WINAPI disp_QueryInterface( IGameInputDispatcher *iface, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualGUID( riid, &IID_IUnknown ) || IsEqualGUID( riid, &IID_IGameInputDispatcher ))
    {
        *out = iface;
        IGameInputDispatcher_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI disp_AddRef( IGameInputDispatcher *iface )
{
    return InterlockedIncrement( &disp_from_iface( iface )->ref );
}

static ULONG WINAPI disp_Release( IGameInputDispatcher *iface )
{
    struct gi_dispatcher *d = disp_from_iface( iface );
    ULONG ref = InterlockedDecrement( &d->ref );
    if (!ref)
    {
        if (d->event) CloseHandle( d->event );
        HeapFree( GetProcessHeap(), 0, d );
    }
    return ref;
}

static bool WINAPI disp_Dispatch( IGameInputDispatcher *iface, uint64_t quota_ms )
{
    return false;
}

static HRESULT WINAPI disp_OpenWaitHandle( IGameInputDispatcher *iface, HANDLE *handle )
{
    struct gi_dispatcher *d = disp_from_iface( iface );
    if (!handle) return E_POINTER;
    if (!DuplicateHandle( GetCurrentProcess(), d->event, GetCurrentProcess(), handle, 0, FALSE, DUPLICATE_SAME_ACCESS ))
        return HRESULT_FROM_WIN32( GetLastError() );
    return S_OK;
}

static const IGameInputDispatcherVtbl gi_disp_vtbl =
{
    disp_QueryInterface,
    disp_AddRef,
    disp_Release,
    disp_Dispatch,
    disp_OpenWaitHandle,
};

/* ------------------------------------------------------------------
 * v0_IGameInput methods
 * ------------------------------------------------------------------ */

static HRESULT WINAPI gi_QueryInterface( v0_IGameInput *iface, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualGUID( riid, &IID_IUnknown ) || IsEqualGUID( riid, &IID_v0_IGameInput ))
    {
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI gi_AddRef( v0_IGameInput *iface )
{
    return 1;
}

static ULONG WINAPI gi_Release( v0_IGameInput *iface )
{
    return 1;
}

static uint64_t WINAPI gi_GetCurrentTimestamp( v0_IGameInput *iface )
{
    return get_timestamp_us();
}

static HRESULT WINAPI gi_GetCurrentReading( v0_IGameInput *iface, GameInputKind kind,
                                            v0_IGameInputDevice *device, v0_IGameInputReading **out )
{
    struct gi_hub *h = hub_from_iface( iface );
    struct gi_reading *found = NULL;
    HRESULT hr = GAMEINPUT_E_READING_NOT_FOUND;

    if (!out) return E_INVALIDARG;
    *out = NULL;

    EnterCriticalSection( &h->cs );
    if (device)
    {
        uint32_t idx;
        if (!hub_device_valid( h, device, &idx ))
        {
            hr = E_INVALIDARG;
        }
        else if (!h->slots[idx].connected)
        {
            hr = GAMEINPUT_E_DEVICE_DISCONNECTED;
        }
        else
        {
            struct gi_reading *r = slot_newest( &h->slots[idx] );
            if (r && (r->kind & kind))
                found = r;
        }
    }
    else
    {
        uint32_t i;
        for (i = 0; i < GI_MAX_DEVICES; i++)
        {
            struct gi_reading *r;
            if (!h->slots[i].connected) continue;
            r = slot_newest( &h->slots[i] );
            if (r && (r->kind & kind))
            {
                if (!found || r->timestamp >= found->timestamp)
                    found = r;
            }
        }
    }

    if (found)
    {
        v0_IGameInputReading_AddRef( &found->iface );
        *out = &found->iface;
        hr = S_OK;
    }
    LeaveCriticalSection( &h->cs );
    return hr;
}

static HRESULT gi_get_relative_reading( v0_IGameInput *iface, v0_IGameInputReading *ref_iface,
                                        GameInputKind kind, v0_IGameInputDevice *device,
                                        v0_IGameInputReading **out, BOOL forward )
{
    struct gi_hub *h = hub_from_iface( iface );
    struct gi_reading *ref_r, *found = NULL;
    struct gi_slot *slot;
    uint32_t dev_idx, i;
    HRESULT hr = GAMEINPUT_E_READING_NOT_FOUND;

    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!ref_iface) return E_INVALIDARG;

    ref_r = reading_from_iface( ref_iface );
    if (!ref_r->device || !hub_device_valid( h, &ref_r->device->iface, &dev_idx ))
        return E_INVALIDARG;
    if (device && device != &ref_r->device->iface)
        return E_INVALIDARG;

    EnterCriticalSection( &h->cs );
    slot = &h->slots[dev_idx];
    if (!slot->hist_count || ref_r->seq < slot_at( slot, 0 )->seq)
    {
        hr = GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
    }
    else if (forward)
    {
        for (i = 0; i < slot->hist_count; i++)
        {
            struct gi_reading *cand = slot_at( slot, i );
            if (cand->seq > ref_r->seq && (cand->kind & kind))
            {
                found = cand;
                break;
            }
        }
    }
    else
    {
        for (i = slot->hist_count; i > 0; i--)
        {
            struct gi_reading *cand = slot_at( slot, i - 1 );
            if (cand->seq < ref_r->seq && (cand->kind & kind))
            {
                found = cand;
                break;
            }
        }
    }

    if (found)
    {
        v0_IGameInputReading_AddRef( &found->iface );
        *out = &found->iface;
        hr = S_OK;
    }
    LeaveCriticalSection( &h->cs );
    return hr;
}

static HRESULT WINAPI gi_GetNextReading( v0_IGameInput *iface, v0_IGameInputReading *ref_r, GameInputKind kind,
                                         v0_IGameInputDevice *device, v0_IGameInputReading **out )
{
    return gi_get_relative_reading( iface, ref_r, kind, device, out, TRUE );
}

static HRESULT WINAPI gi_GetPreviousReading( v0_IGameInput *iface, v0_IGameInputReading *ref_r, GameInputKind kind,
                                             v0_IGameInputDevice *device, v0_IGameInputReading **out )
{
    return gi_get_relative_reading( iface, ref_r, kind, device, out, FALSE );
}

static HRESULT WINAPI gi_GetTemporalReading( v0_IGameInput *iface, uint64_t ts, v0_IGameInputDevice *device,
                                             v0_IGameInputReading **out )
{
    struct gi_hub *h = hub_from_iface( iface );
    struct gi_reading *found = NULL;
    struct gi_slot *slot;
    uint32_t dev_idx, i;
    HRESULT hr = GAMEINPUT_E_READING_NOT_FOUND;

    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!hub_device_valid( h, device, &dev_idx )) return E_INVALIDARG;

    EnterCriticalSection( &h->cs );
    slot = &h->slots[dev_idx];
    for (i = slot->hist_count; i > 0; i--)
    {
        struct gi_reading *cand = slot_at( slot, i - 1 );
        if (cand->timestamp <= ts)
        {
            found = cand;
            break;
        }
    }
    if (found)
    {
        v0_IGameInputReading_AddRef( &found->iface );
        *out = &found->iface;
        hr = S_OK;
    }
    LeaveCriticalSection( &h->cs );
    return hr;
}

static HRESULT WINAPI gi_RegisterReadingCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                  GameInputKind kind, float threshold, void *ctx,
                                                  v0_GameInputReadingCallback cb, GameInputCallbackToken *tok )
{
    TRACE( "(device=%p, kind=%#x) -> E_NOTIMPL\n", device, kind );
    if (tok) *tok = 0;
    return E_NOTIMPL;
}

static HRESULT WINAPI gi_RegisterDeviceCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                 GameInputKind kind, GameInputDeviceStatus filter,
                                                 GameInputEnumerationKind enum_kind, void *ctx,
                                                 v0_GameInputDeviceCallback cb, GameInputCallbackToken *tok )
{
    struct gi_hub *h = hub_from_iface( iface );
    struct gi_cb_event inline_events[GI_MAX_DEVICES];
    uint32_t inline_count = 0, i;
    GameInputCallbackToken t;
    struct gi_cb_reg *reg = NULL;
    struct gi_device *filter_dev = NULL;
    uint64_t ts;

    if (!cb) return E_INVALIDARG;
    if (device)
    {
        uint32_t idx;
        if (!hub_device_valid( h, device, &idx )) return E_INVALIDARG;
        filter_dev = &h->devices[idx];
    }

    t = (GameInputCallbackToken)InterlockedIncrement64( &h->next_token );
    ts = get_timestamp_us();

    EnterCriticalSection( &h->cs );
    for (i = 0; i < GI_MAX_CALLBACKS; i++)
    {
        if (!h->callbacks[i].active)
        {
            reg = &h->callbacks[i];
            break;
        }
    }
    if (!reg)
    {
        LeaveCriticalSection( &h->cs );
        return E_OUTOFMEMORY;
    }

    reg->active = TRUE;
    reg->token = t;
    reg->filter_device = filter_dev;
    reg->filter_kind = kind;
    reg->filter_status = filter;
    reg->context = ctx;
    reg->callback = cb;

    if (enum_kind != GameInputNoEnumeration &&
        (filter & (GameInputDeviceConnected | GameInputDeviceInputEnabled)))
    {
        for (i = 0; i < GI_MAX_DEVICES; i++)
        {
            if (h->slots[i].connected && reg_matches( reg, &h->devices[i] ))
            {
                struct gi_cb_event ev;
                ev.token = t;
                ev.context = ctx;
                ev.callback = cb;
                ev.device_index = i;
                ev.timestamp = ts;
                ev.current_status = GI_STATUS_ACTIVE;
                ev.previous_status = GameInputDeviceNoStatus;

                if (enum_kind == GameInputAsyncEnumeration)
                {
                    if (h->pending_count < GI_MAX_EVENTS)
                        h->pending[h->pending_count++] = ev;
                }
                else
                {
                    inline_events[inline_count++] = ev;
                }
            }
        }
    }
    LeaveCriticalSection( &h->cs );

    TRACE( "(device=%p, kind=%#x, filter=%#x, enum=%d) -> tok=%I64u inline=%u\n",
           device, kind, filter, enum_kind, t, inline_count );

    if (tok) *tok = t;
    if (inline_count)
        hub_deliver_events( h, inline_events, inline_count );
    return S_OK;
}

static HRESULT WINAPI gi_RegisterSystemButtonCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                       GameInputSystemButtons filter, void *ctx,
                                                       v0_GameInputSystemButtonCallback cb,
                                                       GameInputCallbackToken *tok )
{
    struct gi_hub *h = hub_from_iface( iface );
    if (tok) *tok = (GameInputCallbackToken)InterlockedIncrement64( &h->next_token );
    return S_OK;
}

static HRESULT WINAPI gi_RegisterKeyboardLayoutCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                         void *ctx, v0_GameInputKeyboardLayoutCallback cb,
                                                         GameInputCallbackToken *tok )
{
    struct gi_hub *h = hub_from_iface( iface );
    if (tok) *tok = (GameInputCallbackToken)InterlockedIncrement64( &h->next_token );
    return S_OK;
}

static void hub_forget_token_locked( struct gi_hub *h, GameInputCallbackToken tok )
{
    uint32_t i, w = 0;
    for (i = 0; i < GI_MAX_CALLBACKS; i++)
        if (h->callbacks[i].active && h->callbacks[i].token == tok)
            h->callbacks[i].active = FALSE;

    for (i = 0; i < h->pending_count; i++)
        if (h->pending[i].token != tok)
            h->pending[w++] = h->pending[i];
    h->pending_count = w;
}

static void WINAPI gi_StopCallback( v0_IGameInput *iface, GameInputCallbackToken tok )
{
    struct gi_hub *h = hub_from_iface( iface );
    EnterCriticalSection( &h->cs );
    hub_forget_token_locked( h, tok );
    LeaveCriticalSection( &h->cs );
}

static bool WINAPI gi_UnregisterCallback( v0_IGameInput *iface, GameInputCallbackToken tok, uint64_t timeout_us )
{
    struct gi_hub *h = hub_from_iface( iface );
    DWORD tid = GetCurrentThreadId();
    uint64_t deadline = timeout_us ? (get_timestamp_us() + timeout_us) : 0;
    bool ok = true;

    EnterCriticalSection( &h->cs );
    hub_forget_token_locked( h, tok );

    for (;;)
    {
        uint32_t i;
        BOOL running = FALSE, on_self = FALSE;
        for (i = 0; i < h->running_count; i++)
        {
            if (h->running[i].token == tok)
            {
                running = TRUE;
                if (h->running[i].tid == tid) on_self = TRUE;
            }
        }
        if (on_self) { ok = false; break; }
        if (!running) { ok = true; break; }

        if (timeout_us)
        {
            uint64_t now = get_timestamp_us();
            DWORD wait_ms;
            if (now >= deadline) { ok = false; break; }
            wait_ms = (DWORD)((deadline - now + 999) / 1000);
            if (!SleepConditionVariableCS( &h->cb_done_cv, &h->cs, wait_ms ? wait_ms : 1 ))
            {
                if (GetLastError() == ERROR_TIMEOUT) { ok = false; break; }
            }
        }
        else
        {
            SleepConditionVariableCS( &h->cb_done_cv, &h->cs, INFINITE );
        }
    }
    LeaveCriticalSection( &h->cs );
    return ok;
}

static HRESULT WINAPI gi_CreateDispatcher( v0_IGameInput *iface, IGameInputDispatcher **out )
{
    struct gi_dispatcher *d;
    if (!out) return E_POINTER;
    d = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*d) );
    if (!d) return E_OUTOFMEMORY;
    d->iface.lpVtbl = &gi_disp_vtbl;
    d->ref = 1;
    d->event = CreateEventW( NULL, TRUE, FALSE, NULL );
    *out = &d->iface;
    return S_OK;
}

static HRESULT WINAPI gi_CreateAggregateDevice( v0_IGameInput *iface, GameInputKind kind, v0_IGameInputDevice **out )
{
    struct gi_hub *h = hub_from_iface( iface );
    uint32_t i;
    if (!out) return E_POINTER;
    EnterCriticalSection( &h->cs );
    for (i = 0; i < GI_MAX_DEVICES; i++)
    {
        if (h->slots[i].connected && (h->devices[i].info.supportedInput & kind))
        {
            *out = &h->devices[i].iface;
            LeaveCriticalSection( &h->cs );
            return S_OK;
        }
    }
    LeaveCriticalSection( &h->cs );
    *out = NULL;
    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static HRESULT WINAPI gi_FindDeviceFromId( v0_IGameInput *iface, const APP_LOCAL_DEVICE_ID *val,
                                           v0_IGameInputDevice **out )
{
    struct gi_hub *h = hub_from_iface( iface );
    uint32_t i;
    if (!out || !val) return E_INVALIDARG;
    for (i = 0; i < GI_MAX_DEVICES; i++)
    {
        if (memcmp( &h->devices[i].info.deviceId, val, sizeof(*val) ) == 0)
        {
            *out = &h->devices[i].iface;
            return S_OK;
        }
    }
    *out = NULL;
    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static HRESULT WINAPI gi_FindDeviceFromObject( v0_IGameInput *iface, IUnknown *val, v0_IGameInputDevice **out )
{
    if (out) *out = NULL;
    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static HRESULT WINAPI gi_FindDeviceFromPlatformHandle( v0_IGameInput *iface, HANDLE val, v0_IGameInputDevice **out )
{
    if (out) *out = NULL;
    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static HRESULT WINAPI gi_FindDeviceFromPlatformString( v0_IGameInput *iface, const WCHAR *val, v0_IGameInputDevice **out )
{
    if (out) *out = NULL;
    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static HRESULT WINAPI gi_EnableOemDeviceSupport( v0_IGameInput *iface, uint16_t vid, uint16_t pid,
                                                 uint8_t iface_num, uint8_t collection )
{
    return S_OK;
}

static void WINAPI gi_SetFocusPolicy( v0_IGameInput *iface, GameInputFocusPolicy policy ) {}

static const v0_IGameInputVtbl gi_root_vtbl =
{
    gi_QueryInterface,
    gi_AddRef,
    gi_Release,
    gi_GetCurrentTimestamp,
    gi_GetCurrentReading,
    gi_GetNextReading,
    gi_GetPreviousReading,
    gi_GetTemporalReading,
    gi_RegisterReadingCallback,
    gi_RegisterDeviceCallback,
    gi_RegisterSystemButtonCallback,
    gi_RegisterKeyboardLayoutCallback,
    gi_StopCallback,
    gi_UnregisterCallback,
    gi_CreateDispatcher,
    gi_CreateAggregateDevice,
    gi_FindDeviceFromId,
    gi_FindDeviceFromObject,
    gi_FindDeviceFromPlatformHandle,
    gi_FindDeviceFromPlatformString,
    gi_EnableOemDeviceSupport,
    gi_SetFocusPolicy,
};

static BOOL CALLBACK init_hub_once( INIT_ONCE *once, void *param, void **ctx )
{
    struct gi_hub *h;
    WCHAR value[2];
    uint32_t i;

    h = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h) );
    if (!h) return FALSE;
    h->iface.lpVtbl = &gi_root_vtbl;
    InitializeCriticalSection( &h->cs );
    InitializeConditionVariable( &h->cb_done_cv );
    h->next_token = 1;
    h->stop_event = CreateEventW( NULL, TRUE, FALSE, NULL );
    for (i = 0; i < GI_MAX_DEVICES; i++)
        init_gi_device( h, i );

    /* Prime connected devices & initial readings before returning from GameInputCreate */
    h->kbm_enabled = GetEnvironmentVariableW( L"WINE_GAMEINPUT_KBM", value, ARRAY_SIZE(value) ) == 1
                     && value[0] == '1';
    hub_poll_once( h, NULL );
    h->poll_thread = CreateThread( NULL, 0, hub_poll_thread_proc, h, 0, NULL );
    g_hub = h;
    return TRUE;
}

HRESULT WINAPI GameInputCreate( v0_IGameInput **out )
{
    TRACE( "(%p)\n", out );
    if (!out) return E_INVALIDARG;

    if (!InitOnceExecuteOnce( &g_hub_once, init_hub_once, NULL, NULL ) || !g_hub)
    {
        *out = NULL;
        return E_OUTOFMEMORY;
    }

    *out = &g_hub->iface;
    return S_OK;
}

HRESULT WINAPI DllGetClassObject( REFCLSID clsid, REFIID riid, void **out )
{
    FIXME( "clsid %s, riid %s, out %p stub!\n", debugstr_guid(clsid), debugstr_guid(riid), out );
    return CLASS_E_CLASSNOTAVAILABLE;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls( inst );
        unix_call_ready = (__wine_init_unix_call() == STATUS_SUCCESS);
        TRACE( "gameinput attached (unix_call_ready=%d)\n", unix_call_ready );
    }
    else if (reason == DLL_PROCESS_DETACH && !reserved && g_hub)
    {
        if (g_hub->stop_event) SetEvent( g_hub->stop_event );
        if (g_hub->poll_thread) WaitForSingleObject( g_hub->poll_thread, 250 );
    }
    return TRUE;
}
