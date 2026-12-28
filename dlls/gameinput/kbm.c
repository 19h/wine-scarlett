/*
 * Opt-in keyboard and mouse controls for GameInput
 *
 * Copyright 2026 Wine GameOS contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>
#include <stdlib.h>
#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "hidusage.h"
#include "gameinput.h"
#include "kbm.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ginput);

static BOOL key_down( int vk )
{
    return !!(GetAsyncKeyState( vk ) & 0x8000);
}

/* Raw input registration is process-wide. Leave existing mouse clients
 * alone, including clients which register the entire generic desktop page. */
static BOOL can_register_mouse( HWND owner )
{
    RAWINPUTDEVICE devices[16];
    UINT i, count = ARRAY_SIZE(devices);

    if (GetRegisteredRawInputDevices( devices, &count, sizeof(*devices) ) == ~0u) return FALSE;
    for (i = 0; i < count; ++i)
    {
        if (devices[i].usUsagePage != HID_USAGE_PAGE_GENERIC) continue;
        if (!devices[i].usUsage) return FALSE;
        if (devices[i].usUsage == HID_USAGE_GENERIC_MOUSE)
            return owner && devices[i].hwndTarget == owner;
    }
    return !owner;
}

void kbm_init( struct kbm_state *state )
{
    RAWINPUTDEVICE mouse = {HID_USAGE_PAGE_GENERIC, HID_USAGE_GENERIC_MOUSE};
    char value[16], *end;
    unsigned int len;
    long speed;

    state->speed = 1.0f;
    len = GetEnvironmentVariableA( "WINE_GAMEINPUT_MOUSE_SPEED", value, sizeof(value) );
    if (len && len < sizeof(value))
    {
        speed = strtol( value, &end, 10 );
        if (!*end && speed >= 1 && speed <= 1000) state->speed = speed / 100.0f;
    }
    state->invert_y = GetEnvironmentVariableA( "WINE_GAMEINPUT_INVERT_Y", value, sizeof(value) ) == 1
                      && value[0] == '1';

    /* The poller owns this queue. Never drain the application's messages. */
    if (can_register_mouse( NULL ))
    {
        mouse.hwndTarget = CreateWindowW( L"STATIC", NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL );
        if (mouse.hwndTarget && RegisterRawInputDevices( &mouse, 1, sizeof(mouse) ))
            state->window = mouse.hwndTarget;
        else if (mouse.hwndTarget) DestroyWindow( mouse.hwndTarget );
    }
    if (!state->window) WARN( "Raw mouse unavailable, use IJKL for camera control.\n" );
    TRACE( "Keyboard gamepad enabled, raw mouse %p, speed %.2f.\n", state->window, state->speed );
}

static void release_capture( struct kbm_state *state )
{
    RECT clip;

    if (state->clipped && GetClipCursor( &clip ) && EqualRect( &clip, &state->clip ))
        ClipCursor( &state->previous_clip );
    state->clipped = FALSE;
    state->target = NULL;
    state->x = state->y = 0;
    state->wheel_until = state->last_motion = state->last_poll = 0;
    state->left_until = state->right_until = 0;
}

void kbm_destroy( struct kbm_state *state )
{
    RAWINPUTDEVICE mouse = {HID_USAGE_PAGE_GENERIC, HID_USAGE_GENERIC_MOUSE, RIDEV_REMOVE};

    release_capture( state );
    if (!state->window) return;
    if (can_register_mouse( state->window )) RegisterRawInputDevices( &mouse, 1, sizeof(mouse) );
    DestroyWindow( state->window );
}

static void request_capture(void)
{
    WCHAR path[MAX_PATH];
    DWORD len = GetEnvironmentVariableW( L"WINE_GAMEINPUT_CAPTURE", path, ARRAY_SIZE(path) );
    HANDLE file;

    if (!len || len >= ARRAY_SIZE(path)) return;
    file = CreateFileW( path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL );
    if (file != INVALID_HANDLE_VALUE)
    {
        CloseHandle( file );
        WARN( "F7 capture requested\n" );
    }
    else if (GetLastError() != ERROR_FILE_EXISTS) WARN( "F7 capture failed, error %lu\n", GetLastError() );
}

static void update_capture( struct kbm_state *state )
{
    HWND hwnd = GetForegroundWindow();
    DWORD pid = 0;
    BOOL f6, f7, f8;
    RECT rect;

    if (hwnd) GetWindowThreadProcessId( hwnd, &pid );
    if (pid != GetCurrentProcessId() || IsIconic( hwnd ) || !IsWindowVisible( hwnd )
        || !GetClientRect( hwnd, &rect ) || !InflateRect( &rect, -1, -1 ) || IsRectEmpty( &rect ))
    {
        release_capture( state );
        state->f6 = state->f7 = state->f8 = FALSE;
        return;
    }

    f6 = key_down( VK_F6 );
    f7 = key_down( VK_F7 );
    f8 = key_down( VK_F8 );
    if (f8 && !state->f8) state->paused = !state->paused;
    if (!state->paused && f6 && !state->f6) state->driving = !state->driving;
    state->f6 = f6;
    if (!state->paused && f7 && !state->f7) request_capture();
    state->f7 = f7;
    state->f8 = f8;
    if (state->paused)
    {
        release_capture( state );
        return;
    }

    /* Inset by one pixel so a fullscreen clip isn't treated as an unclip.
     * Relative reports continue at the edge without warping the cursor. */
    if (state->target != hwnd) release_capture( state );
    MapWindowPoints( hwnd, NULL, (POINT *)&rect, 2 );
    if (state->window && (!state->clipped || !EqualRect( &state->clip, &rect )))
    {
        if ((state->clipped || GetClipCursor( &state->previous_clip )) && ClipCursor( &rect ))
        {
            state->clip = rect;
            state->clipped = TRUE;
        }
    }
    state->target = hwnd;
}

static void sample_mouse( struct kbm_state *state, ULONGLONG now, GameInputGamepadState *pad )
{
    float dx = 0, dy = 0, dt, magnitude, scale;
    RAWINPUT input;
    MSG msg;
    UINT size;

    while (state->window && PeekMessageW( &msg, state->window, 0, 0, PM_REMOVE ))
    {
        size = sizeof(input);
        if (msg.message == WM_INPUT && state->target && state->last_poll
            && GetRawInputData( (HRAWINPUT)msg.lParam, RID_INPUT, &input, &size, sizeof(input.header) ) != ~0u
            && input.header.dwType == RIM_TYPEMOUSE)
        {
            const RAWMOUSE *mouse = &input.data.mouse;

            /* A click can start and finish between two guest frame polls. */
            if (mouse->usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) state->right_until = now + 65;
            if (mouse->usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN) state->left_until = now + 65;
            if (!(mouse->usFlags & MOUSE_MOVE_ABSOLUTE))
            {
                dx += mouse->lLastX;
                dy += mouse->lLastY;
            }
            if (mouse->usButtonFlags & RI_MOUSE_WHEEL)
            {
                state->wheel = (SHORT)mouse->usButtonData > 0 ? GameInputGamepadDPadUp : GameInputGamepadDPadDown;
                state->wheel_until = now + 65;
            }
        }
        DispatchMessageW( &msg );
    }
    if (!state->target) return;
    if (now < state->wheel_until) pad->buttons |= state->wheel;
    if (now < state->left_until) pad->leftTrigger = 1;
    if (now < state->right_until) pad->rightTrigger = 1;

    /* Mouse counts describe distance, sticks describe velocity. Filter over
     * time instead of polls and explicitly centre when reports cease. */
    dt = min( now - state->last_poll, 100 );
    state->last_poll = now;
    if (dx || dy) state->last_motion = now;
    if (now - state->last_motion >= 55)
    {
        state->x = state->y = 0;
        return;
    }
    state->x = (state->x * 20 + dx * state->speed) / (20 + dt);
    state->y = (state->y * 20 + dy * state->speed) / (20 + dt);
    magnitude = sqrtf( state->x * state->x + state->y * state->y );
    if (magnitude < 0.005f) return;
    /* Radial floor crosses a console stick dead zone without distorting
     * diagonal angles. Full deflection at 1000 counts/s at 100% speed. */
    scale = (0.25f + 0.75f * min( magnitude, 1.0f )) / magnitude;
    pad->rightThumbstickX = state->x * scale;
    pad->rightThumbstickY = state->y * (state->invert_y ? scale : -scale);
}

static void normalize_stick( float *x, float *y )
{
    float length = sqrtf( *x * *x + *y * *y );

    if (length <= 1.0f) return;
    *x /= length;
    *y /= length;
}

static void merge_stick( float *x, float *y, float kx, float ky )
{
    if (kx * kx + ky * ky > *x * *x + *y * *y)
    {
        *x = kx;
        *y = ky;
    }
}

void kbm_poll( struct kbm_state *state, GameInputGamepadState *pad )
{
    static const struct
    {
        int vk;
        GameInputGamepadButtons button;
    } bindings[] =
    {
        {VK_RETURN, GameInputGamepadA}, {VK_SHIFT, GameInputGamepadA},
        {VK_BACK, GameInputGamepadB}, {'B', GameInputGamepadB},
        {'E', GameInputGamepadX}, {'X', GameInputGamepadX},
        {'F', GameInputGamepadY}, {'Y', GameInputGamepadY},
        {'Q', GameInputGamepadLeftShoulder}, {VK_XBUTTON1, GameInputGamepadLeftShoulder},
        {'R', GameInputGamepadRightShoulder}, {VK_XBUTTON2, GameInputGamepadRightShoulder},
        {VK_CONTROL, GameInputGamepadLeftThumbstick},
        {VK_MBUTTON, GameInputGamepadRightThumbstick}, {'V', GameInputGamepadRightThumbstick},
        {VK_TAB, GameInputGamepadView}, {'M', GameInputGamepadView},
        {VK_ESCAPE, GameInputGamepadMenu}, {'P', GameInputGamepadMenu},
        {VK_UP, GameInputGamepadDPadUp}, {VK_DOWN, GameInputGamepadDPadDown},
        {VK_LEFT, GameInputGamepadDPadLeft}, {VK_RIGHT, GameInputGamepadDPadRight},
    };
    GameInputGamepadState keys = {0};
    float x, y;
    unsigned int i;

    update_capture( state );
    sample_mouse( state, GetTickCount64(), &keys );
    if (!state->target) return;

    for (i = 0; i < ARRAY_SIZE(bindings); ++i)
        if (key_down( bindings[i].vk )) keys.buttons |= bindings[i].button;
    if (key_down( VK_SPACE )) keys.buttons |= state->driving ? GameInputGamepadRightShoulder : GameInputGamepadX;
    keys.leftThumbstickX = key_down( 'D' ) - key_down( 'A' );
    if (!state->driving) keys.leftThumbstickY = key_down( 'W' ) - key_down( 'S' );
    normalize_stick( &keys.leftThumbstickX, &keys.leftThumbstickY );
    if (key_down( 'G' ))
    {
        keys.leftThumbstickX *= 0.45f;
        keys.leftThumbstickY *= 0.45f;
    }
    x = key_down( 'L' ) - key_down( 'J' );
    y = key_down( 'I' ) - key_down( 'K' );
    normalize_stick( &x, &y );
    merge_stick( &keys.rightThumbstickX, &keys.rightThumbstickY, x, y );

    if (keys.leftTrigger || key_down( VK_RBUTTON ) || key_down( 'Z' ) || (state->driving && key_down( 'S' )))
        pad->leftTrigger = 1;
    if (keys.rightTrigger || key_down( VK_LBUTTON ) || key_down( 'C' ) || (state->driving && key_down( 'W' )))
        pad->rightTrigger = 1;
    pad->buttons |= keys.buttons;
    merge_stick( &pad->leftThumbstickX, &pad->leftThumbstickY, keys.leftThumbstickX, keys.leftThumbstickY );
    merge_stick( &pad->rightThumbstickX, &pad->rightThumbstickY, keys.rightThumbstickX, keys.rightThumbstickY );
}
