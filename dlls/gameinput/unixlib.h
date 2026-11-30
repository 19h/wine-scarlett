/*
 * Microsoft GameInput API Linux evdev Unix library interface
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

#ifndef __WINE_GAMEINPUT_UNIXLIB_H
#define __WINE_GAMEINPUT_UNIXLIB_H

#include <stdint.h>
#include "wine/unixlib.h"

#define GI_UNIX_MAX_PADS 4

struct gi_unix_pad_state
{
    uint32_t connected;
    uint32_t buttons;      /* GameInputGamepadButtons bitmask */
    float    left_trigger;
    float    right_trigger;
    float    left_x;
    float    left_y;
    float    right_x;
    float    right_y;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t revision;
    uint16_t wireless;
    char     name[128];
};

struct gi_unix_poll_params
{
    struct gi_unix_pad_state pads[GI_UNIX_MAX_PADS];
};

struct gi_unix_rumble_params
{
    uint32_t slot;
    uint16_t low_frequency;
    uint16_t high_frequency;
};

enum gi_unix_funcs
{
    unix_poll_gamepads,
    unix_set_rumble,
};

#endif /* __WINE_GAMEINPUT_UNIXLIB_H */
