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

#ifndef __WINE_GAMEINPUT_KBM_H
#define __WINE_GAMEINPUT_KBM_H

/* Owned exclusively by the hub's polling thread. */
struct kbm_state
{
    HWND window, target;
    RECT clip, previous_clip;
    BOOL clipped;
    BOOL paused, driving, invert_y, f6, f7, f8;
    float speed;
    ULONGLONG last_poll, last_motion, wheel_until;
    ULONGLONG left_until, right_until;
    float x, y;
    GameInputGamepadButtons wheel;
};

void kbm_init( struct kbm_state *state );
void kbm_poll( struct kbm_state *state, GameInputGamepadState *pad );
void kbm_destroy( struct kbm_state *state );

#endif
