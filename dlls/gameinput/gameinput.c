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
#include <string.h>

#define COBJMACROS
#include "initguid.h"
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "xinput.h"

#include "gameinput.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ginput);

typedef DWORD (WINAPI *PFN_XInputGetState)( DWORD, XINPUT_STATE * );
typedef DWORD (WINAPI *PFN_XInputSetState)( DWORD, XINPUT_VIBRATION * );

static PFN_XInputGetState pXInputGetState;
static PFN_XInputSetState pXInputSetState;
static BOOL xinput_probed;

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
    return (uint64_t)((cnt.QuadPart * 1000000ll) / (freq.QuadPart ? freq.QuadPart : 1));
}

/* ------------------------------------------------------------------
 * v0_IGameInputDevice (backed by XInput slot 0..3 or virtual gamepad)
 * ------------------------------------------------------------------ */

struct gi_device
{
    v0_IGameInputDevice   iface;
    LONG                  ref;
    DWORD                 xinput_idx;
    v0_GameInputDeviceInfo info;
    GameInputGamepadInfo  gamepad_info;
    GameInputString       display_name;
};

static inline struct gi_device *device_from_iface( v0_IGameInputDevice *iface )
{
    return CONTAINING_RECORD( iface, struct gi_device, iface );
}

static HRESULT WINAPI device_QueryInterface( v0_IGameInputDevice *iface, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualGUID( riid, &IID_IUnknown ) || IsEqualGUID( riid, &IID_v0_IGameInputDevice ))
    {
        *out = iface;
        v0_IGameInputDevice_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI device_AddRef( v0_IGameInputDevice *iface )
{
    struct gi_device *dev = device_from_iface( iface );
    return InterlockedIncrement( &dev->ref );
}

static ULONG WINAPI device_Release( v0_IGameInputDevice *iface )
{
    struct gi_device *dev = device_from_iface( iface );
    ULONG ref = InterlockedDecrement( &dev->ref );
    if (!ref) HeapFree( GetProcessHeap(), 0, dev );
    return ref;
}

static const v0_GameInputDeviceInfo * WINAPI device_GetDeviceInfo( v0_IGameInputDevice *iface )
{
    struct gi_device *dev = device_from_iface( iface );
    return &dev->info;
}

static GameInputDeviceStatus WINAPI device_GetDeviceStatus( v0_IGameInputDevice *iface )
{
    struct gi_device *dev = device_from_iface( iface );
    XINPUT_STATE st;
    if (gi_xinput_get_state( dev->xinput_idx, &st ) == ERROR_SUCCESS)
        return GameInputDeviceConnected | GameInputDeviceInputEnabled | GameInputDeviceOutputEnabled;
    return GameInputDeviceNoStatus;
}

static void WINAPI device_GetBatteryState( v0_IGameInputDevice *iface, GameInputBatteryState *state )
{
    if (!state) return;
    memset( state, 0, sizeof(*state) );
    state->status = GameInputBatteryIdle;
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
    XINPUT_VIBRATION vib;
    if (!params)
    {
        vib.wLeftMotorSpeed = 0;
        vib.wRightMotorSpeed = 0;
    }
    else
    {
        float lf = params->lowFrequency < 0.0f ? 0.0f : (params->lowFrequency > 1.0f ? 1.0f : params->lowFrequency);
        float hf = params->highFrequency < 0.0f ? 0.0f : (params->highFrequency > 1.0f ? 1.0f : params->highFrequency);
        vib.wLeftMotorSpeed = (WORD)(lf * 65535.0f);
        vib.wRightMotorSpeed = (WORD)(hf * 65535.0f);
    }
    gi_xinput_set_state( dev->xinput_idx, &vib );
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

static struct gi_device *create_gi_device( DWORD xinput_idx )
{
    static const char dev_name[] = "Xbox Wireless Controller";
    struct gi_device *dev = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dev) );
    if (!dev) return NULL;
    dev->iface.lpVtbl = &gi_device_vtbl;
    dev->ref = 1;
    dev->xinput_idx = xinput_idx;
    dev->display_name.sizeInBytes = sizeof(dev_name) - 1;
    dev->display_name.codePointCount = sizeof(dev_name) - 1;
    dev->display_name.data = dev_name;
    dev->info.infoSize = sizeof(dev->info);
    dev->info.deviceId.value[0] = (BYTE)(0xA0 + xinput_idx);
    dev->info.deviceRootId.value[0] = (BYTE)(0xA0 + xinput_idx);
    dev->info.deviceFamily = GameInputFamilyXboxOne;
    dev->info.capabilities = GameInputDeviceCapabilityWireless;
    dev->info.supportedInput = GameInputKindGamepad | GameInputKindUiNavigation;
    dev->info.supportedRumbleMotors = GameInputRumbleLowFrequency | GameInputRumbleHighFrequency;
    dev->info.vendorId = 0x045E;
    dev->info.productId = 0x0B12;
    dev->info.displayName = &dev->display_name;
    dev->info.gamepadInfo = &dev->gamepad_info;
    return dev;
}

/* ------------------------------------------------------------------
 * v0_IGameInputReading
 * ------------------------------------------------------------------ */

struct gi_reading
{
    v0_IGameInputReading  iface;
    LONG                  ref;
    GameInputKind         kind;
    uint64_t              seq;
    uint64_t              timestamp;
    struct gi_device     *device;
    GameInputGamepadState gamepad;
    v0_GameInputMouseState mouse;
};

static inline struct gi_reading *reading_from_iface( v0_IGameInputReading *iface )
{
    return CONTAINING_RECORD( iface, struct gi_reading, iface );
}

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
    struct gi_reading *r = reading_from_iface( iface );
    return InterlockedIncrement( &r->ref );
}

static ULONG WINAPI reading_Release( v0_IGameInputReading *iface )
{
    struct gi_reading *r = reading_from_iface( iface );
    ULONG ref = InterlockedDecrement( &r->ref );
    if (!ref)
    {
        if (r->device) v0_IGameInputDevice_Release( &r->device->iface );
        HeapFree( GetProcessHeap(), 0, r );
    }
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
    if (r->device)
    {
        v0_IGameInputDevice_AddRef( &r->device->iface );
        *device = &r->device->iface;
    }
    else *device = NULL;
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
static uint32_t WINAPI reading_GetKeyCount( v0_IGameInputReading *iface ) { return 0; }
static uint32_t WINAPI reading_GetKeyState( v0_IGameInputReading *iface, uint32_t count, GameInputKeyState *state ) { return 0; }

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
    if (!state) return false;
    memset( state, 0, sizeof(*state) );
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

static float norm_axis( SHORT v )
{
    return (v < 0) ? ((float)v / 32768.0f) : ((float)v / 32767.0f);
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
 * v0_IGameInput
 * ------------------------------------------------------------------ */

struct gi_root
{
    v0_IGameInput     iface;
    LONG              ref;
    LONG64            seq;
    LONG64            next_token;
    struct gi_device *devices[4];
};

static inline struct gi_root *root_from_iface( v0_IGameInput *iface )
{
    return CONTAINING_RECORD( iface, struct gi_root, iface );
}

static HRESULT WINAPI gi_QueryInterface( v0_IGameInput *iface, REFIID riid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualGUID( riid, &IID_IUnknown ) || IsEqualGUID( riid, &IID_v0_IGameInput ))
    {
        *out = iface;
        v0_IGameInput_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI gi_AddRef( v0_IGameInput *iface )
{
    return InterlockedIncrement( &root_from_iface( iface )->ref );
}

static ULONG WINAPI gi_Release( v0_IGameInput *iface )
{
    struct gi_root *g = root_from_iface( iface );
    ULONG ref = InterlockedDecrement( &g->ref );
    if (!ref)
    {
        int i;
        for (i = 0; i < 4; i++)
            if (g->devices[i]) v0_IGameInputDevice_Release( &g->devices[i]->iface );
        HeapFree( GetProcessHeap(), 0, g );
    }
    return ref;
}

static uint64_t WINAPI gi_GetCurrentTimestamp( v0_IGameInput *iface )
{
    return get_timestamp_us();
}

static HRESULT WINAPI gi_GetCurrentReading( v0_IGameInput *iface, GameInputKind kind,
                                            v0_IGameInputDevice *device, v0_IGameInputReading **out )
{
    struct gi_root *g = root_from_iface( iface );
    struct gi_reading *r;

    if (!out) return E_POINTER;
    *out = NULL;

    if (kind & (GameInputKindGamepad | GameInputKindUiNavigation))
    {
        DWORD idx = device ? device_from_iface( device )->xinput_idx : 0;
        XINPUT_STATE st;
        memset( &st, 0, sizeof(st) );
        if (idx >= 4) return GAMEINPUT_E_DEVICE_NOT_FOUND;
        if (gi_xinput_get_state( idx, &st ) != ERROR_SUCCESS && device)
            return GAMEINPUT_E_READING_NOT_FOUND;

        r = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r) );
        if (!r) return E_OUTOFMEMORY;
        r->iface.lpVtbl = &gi_reading_vtbl;
        r->ref = 1;
        r->kind = GameInputKindGamepad | GameInputKindUiNavigation;
        r->seq = (uint64_t)InterlockedIncrement64( &g->seq );
        r->timestamp = get_timestamp_us();
        r->device = g->devices[idx];
        if (r->device) v0_IGameInputDevice_AddRef( &r->device->iface );
        r->gamepad.buttons = xinput_buttons_to_gi( st.Gamepad.wButtons );
        r->gamepad.leftTrigger = (float)st.Gamepad.bLeftTrigger / 255.0f;
        r->gamepad.rightTrigger = (float)st.Gamepad.bRightTrigger / 255.0f;
        r->gamepad.leftThumbstickX = norm_axis( st.Gamepad.sThumbLX );
        r->gamepad.leftThumbstickY = norm_axis( st.Gamepad.sThumbLY );
        r->gamepad.rightThumbstickX = norm_axis( st.Gamepad.sThumbRX );
        r->gamepad.rightThumbstickY = norm_axis( st.Gamepad.sThumbRY );
        *out = &r->iface;
        return S_OK;
    }

    if (kind & GameInputKindMouse)
    {
        POINT pt = { 0, 0 };
        GetCursorPos( &pt );
        r = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r) );
        if (!r) return E_OUTOFMEMORY;
        r->iface.lpVtbl = &gi_reading_vtbl;
        r->ref = 1;
        r->kind = GameInputKindMouse;
        r->seq = (uint64_t)InterlockedIncrement64( &g->seq );
        r->timestamp = get_timestamp_us();
        r->mouse.positionX = pt.x;
        r->mouse.positionY = pt.y;
        if (GetAsyncKeyState( VK_LBUTTON ) & 0x8000) r->mouse.buttons |= GameInputMouseLeftButton;
        if (GetAsyncKeyState( VK_RBUTTON ) & 0x8000) r->mouse.buttons |= GameInputMouseRightButton;
        if (GetAsyncKeyState( VK_MBUTTON ) & 0x8000) r->mouse.buttons |= GameInputMouseMiddleButton;
        *out = &r->iface;
        return S_OK;
    }

    return GAMEINPUT_E_READING_NOT_FOUND;
}

static HRESULT WINAPI gi_GetNextReading( v0_IGameInput *iface, v0_IGameInputReading *ref_r, GameInputKind kind,
                                         v0_IGameInputDevice *device, v0_IGameInputReading **out )
{
    if (out) *out = NULL;
    return GAMEINPUT_E_READING_NOT_FOUND;
}

static HRESULT WINAPI gi_GetPreviousReading( v0_IGameInput *iface, v0_IGameInputReading *ref_r, GameInputKind kind,
                                             v0_IGameInputDevice *device, v0_IGameInputReading **out )
{
    if (out) *out = NULL;
    return GAMEINPUT_E_READING_NOT_FOUND;
}

static HRESULT WINAPI gi_GetTemporalReading( v0_IGameInput *iface, uint64_t ts, v0_IGameInputDevice *device,
                                             v0_IGameInputReading **out )
{
    if (out) *out = NULL;
    return GAMEINPUT_E_READING_NOT_FOUND;
}

static HRESULT WINAPI gi_RegisterReadingCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                  GameInputKind kind, float threshold, void *ctx,
                                                  v0_GameInputReadingCallback cb, GameInputCallbackToken *tok )
{
    struct gi_root *g = root_from_iface( iface );
    if (tok) *tok = (GameInputCallbackToken)InterlockedIncrement64( &g->next_token );
    return S_OK;
}

static HRESULT WINAPI gi_RegisterDeviceCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                 GameInputKind kind, GameInputDeviceStatus filter,
                                                 GameInputEnumerationKind enum_kind, void *ctx,
                                                 v0_GameInputDeviceCallback cb, GameInputCallbackToken *tok )
{
    struct gi_root *g = root_from_iface( iface );
    GameInputCallbackToken t = (GameInputCallbackToken)InterlockedIncrement64( &g->next_token );
    if (tok) *tok = t;

    if (cb && enum_kind != GameInputNoEnumeration && (kind & GameInputKindGamepad))
    {
        int i;
        uint64_t ts = get_timestamp_us();
        for (i = 0; i < 4; i++)
        {
            XINPUT_STATE st;
            if (g->devices[i] && gi_xinput_get_state( i, &st ) == ERROR_SUCCESS)
            {
                cb( t, ctx, &g->devices[i]->iface, ts,
                    GameInputDeviceConnected | GameInputDeviceInputEnabled, GameInputDeviceNoStatus );
            }
        }
    }
    return S_OK;
}

static HRESULT WINAPI gi_RegisterSystemButtonCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                       GameInputSystemButtons filter, void *ctx,
                                                       v0_GameInputSystemButtonCallback cb,
                                                       GameInputCallbackToken *tok )
{
    struct gi_root *g = root_from_iface( iface );
    if (tok) *tok = (GameInputCallbackToken)InterlockedIncrement64( &g->next_token );
    return S_OK;
}

static HRESULT WINAPI gi_RegisterKeyboardLayoutCallback( v0_IGameInput *iface, v0_IGameInputDevice *device,
                                                         void *ctx, v0_GameInputKeyboardLayoutCallback cb,
                                                         GameInputCallbackToken *tok )
{
    struct gi_root *g = root_from_iface( iface );
    if (tok) *tok = (GameInputCallbackToken)InterlockedIncrement64( &g->next_token );
    return S_OK;
}

static void WINAPI gi_StopCallback( v0_IGameInput *iface, GameInputCallbackToken tok ) {}
static bool WINAPI gi_UnregisterCallback( v0_IGameInput *iface, GameInputCallbackToken tok, uint64_t timeout_ms )
{
    return true;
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
    struct gi_root *g = root_from_iface( iface );
    if (!out) return E_POINTER;
    if (g->devices[0])
    {
        v0_IGameInputDevice_AddRef( &g->devices[0]->iface );
        *out = &g->devices[0]->iface;
        return S_OK;
    }
    *out = NULL;
    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static HRESULT WINAPI gi_FindDeviceFromId( v0_IGameInput *iface, const APP_LOCAL_DEVICE_ID *val,
                                           v0_IGameInputDevice **out )
{
    struct gi_root *g = root_from_iface( iface );
    int i;
    if (!out || !val) return E_POINTER;
    for (i = 0; i < 4; i++)
    {
        if (g->devices[i] && memcmp( &g->devices[i]->info.deviceId, val, sizeof(*val) ) == 0)
        {
            v0_IGameInputDevice_AddRef( &g->devices[i]->iface );
            *out = &g->devices[i]->iface;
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

HRESULT WINAPI GameInputCreate( v0_IGameInput **out )
{
    struct gi_root *g;
    int i;

    TRACE( "(%p)\n", out );
    if (!out) return E_POINTER;

    g = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*g) );
    if (!g) return E_OUTOFMEMORY;
    g->iface.lpVtbl = &gi_root_vtbl;
    g->ref = 1;
    g->next_token = 1;
    for (i = 0; i < 4; i++)
        g->devices[i] = create_gi_device( i );

    *out = &g->iface;
    return S_OK;
}

HRESULT WINAPI DllGetClassObject( REFCLSID clsid, REFIID riid, void **out )
{
    FIXME( "clsid %s, riid %s, out %p stub!\n", debugstr_guid(clsid), debugstr_guid(riid), out );
    return CLASS_E_CLASSNOTAVAILABLE;
}
