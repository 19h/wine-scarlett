/*
 * Microsoft GameInput API native Linux evdev gamepad & rumble backend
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

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#ifdef HAVE_LINUX_INPUT_H
# include <linux/input.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "wine/debug.h"

#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(ginput);

#ifdef HAVE_LINUX_INPUT_H

/* GameInputGamepadButtons bit values (matching include/gameinput.idl) */
#define GI_BTN_MENU            0x0001u
#define GI_BTN_VIEW            0x0002u
#define GI_BTN_A               0x0004u
#define GI_BTN_B               0x0008u
#define GI_BTN_X               0x0010u
#define GI_BTN_Y               0x0020u
#define GI_BTN_DPAD_UP         0x0040u
#define GI_BTN_DPAD_DOWN       0x0080u
#define GI_BTN_DPAD_LEFT       0x0100u
#define GI_BTN_DPAD_RIGHT      0x0200u
#define GI_BTN_LEFT_SHOULDER   0x0400u
#define GI_BTN_RIGHT_SHOULDER  0x0800u
#define GI_BTN_LEFT_STICK      0x1000u
#define GI_BTN_RIGHT_STICK     0x2000u

#define BIT_TEST(arr, bit) (((arr)[(bit) / 8] >> ((bit) % 8)) & 1)

struct evdev_slot
{
    int      fd;
    int      writable;
    char     path[64];
    char     name[128];
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t revision;
    uint16_t wireless;
    int      swap_xy;
    int      has_rumble;
    int      ff_id;
    int      lx_axis;
    int      ly_axis;
    int      rx_axis;
    int      ry_axis;
    int      lt_axis;
    int      rt_axis;
    int      hatx_axis;
    int      haty_axis;
    struct input_absinfo absinfo[ABS_CNT];
    unsigned char abs_present[(ABS_CNT + 7) / 8];
};

static pthread_mutex_t g_evdev_lock = PTHREAD_MUTEX_INITIALIZER;
static struct evdev_slot g_slots[GI_UNIX_MAX_PADS];
static uint64_t pending_rumble[GI_UNIX_MAX_PADS];
static int g_slots_inited;
static uint64_t g_last_scan_ms;

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000l);
}

static void evdev_slots_init(void)
{
    int i;
    if (g_slots_inited) return;
    for (i = 0; i < GI_UNIX_MAX_PADS; i++)
    {
        g_slots[i].fd = -1;
        g_slots[i].ff_id = -1;
    }
    g_slots_inited = 1;
}

static void close_slot( struct evdev_slot *s )
{
    if (s->fd >= 0)
    {
        if (s->ff_id >= 0)
            ioctl( s->fd, EVIOCRMFF, s->ff_id );
        close( s->fd );
    }
    memset( s, 0, sizeof(*s) );
    s->fd = -1;
    s->ff_id = -1;
}

static int path_already_open( const char *path )
{
    int i;
    for (i = 0; i < GI_UNIX_MAX_PADS; i++)
    {
        if (g_slots[i].fd >= 0 && strcmp( g_slots[i].path, path ) == 0)
            return 1;
    }
    return 0;
}

static int find_free_slot(void)
{
    int i;
    for (i = 0; i < GI_UNIX_MAX_PADS; i++)
        if (g_slots[i].fd < 0) return i;
    return -1;
}

static int probe_evdev_device( const char *path, struct evdev_slot *slot )
{
    unsigned char key_bits[(KEY_MAX + 7) / 8];
    unsigned char abs_bits[(ABS_CNT + 7) / 8];
    unsigned char ff_bits[(FF_MAX + 7) / 8];
    struct input_id id;
    int fd, writable = 1, a;

    fd = open( path, O_RDWR | O_NONBLOCK | O_CLOEXEC );
    if (fd < 0)
    {
        writable = 0;
        fd = open( path, O_RDONLY | O_NONBLOCK | O_CLOEXEC );
        if (fd < 0) return 0;
    }

    memset( key_bits, 0, sizeof(key_bits) );
    memset( abs_bits, 0, sizeof(abs_bits) );
    if (ioctl( fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits ) < 0 ||
        ioctl( fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits ) < 0)
    {
        close( fd );
        return 0;
    }

    /* Require standard gamepad face buttons + main analog stick to exclude
     * keyboards, mice, touchpads, and media remotes. */
    if (!BIT_TEST( key_bits, BTN_SOUTH ) ||
        (!BIT_TEST( key_bits, BTN_EAST ) && !BIT_TEST( key_bits, BTN_START )) ||
        !BIT_TEST( abs_bits, ABS_X ) || !BIT_TEST( abs_bits, ABS_Y ))
    {
        close( fd );
        return 0;
    }

    memset( slot, 0, sizeof(*slot) );
    slot->fd = fd;
    slot->writable = writable;
    slot->ff_id = -1;
    snprintf( slot->path, sizeof(slot->path), "%s", path );
    memcpy( slot->abs_present, abs_bits, sizeof(abs_bits) );

    if (ioctl( fd, EVIOCGNAME(sizeof(slot->name) - 1), slot->name ) < 0)
        snprintf( slot->name, sizeof(slot->name), "Linux Gamepad" );
    slot->name[sizeof(slot->name) - 1] = 0;

    memset( &id, 0, sizeof(id) );
    if (ioctl( fd, EVIOCGID, &id ) >= 0)
    {
        slot->vendor_id = id.vendor;
        slot->product_id = id.product;
        slot->revision = id.version;
        slot->wireless = (id.bustype == BUS_BLUETOOTH) ? 1 : 0;
    }

    /* Linux hid-playstation maps Square to BTN_WEST (0x134) and Triangle to
     * BTN_NORTH (0x133), opposite of Xbox where BTN_X=0x133 and BTN_Y=0x134. */
    slot->swap_xy = (slot->vendor_id == 0x054c) ? 1 : 0;

    for (a = 0; a < ABS_CNT; a++)
    {
        if (BIT_TEST( abs_bits, a ))
            ioctl( fd, EVIOCGABS(a), &slot->absinfo[a] );
    }

    /* Detect axis layout:
     *  - Xbox Bluetooth (hid-microsoft 045e:0b22/0b13/02fd/0b20):
     *      ABS_BRAKE=LT, ABS_GAS=RT, ABS_Z=RX, ABS_RZ=RY
     *  - Xbox USB (xpad) / PlayStation (hid-playstation) / standard Linux:
     *      ABS_RX=RX, ABS_RY=RY, ABS_Z=LT, ABS_RZ=RT
     *  - Generic dual-stick without ABS_RX/ABS_RY:
     *      ABS_Z=RX, ABS_RZ=RY */
    slot->lx_axis = ABS_X;
    slot->ly_axis = ABS_Y;
    if (BIT_TEST( abs_bits, ABS_BRAKE ) && BIT_TEST( abs_bits, ABS_GAS ))
    {
        slot->lt_axis = ABS_BRAKE;
        slot->rt_axis = ABS_GAS;
        slot->rx_axis = BIT_TEST( abs_bits, ABS_RX ) ? ABS_RX : (BIT_TEST( abs_bits, ABS_Z ) ? ABS_Z : -1);
        slot->ry_axis = BIT_TEST( abs_bits, ABS_RY ) ? ABS_RY : (BIT_TEST( abs_bits, ABS_RZ ) ? ABS_RZ : -1);
    }
    else if (BIT_TEST( abs_bits, ABS_RX ) && BIT_TEST( abs_bits, ABS_RY ))
    {
        slot->rx_axis = ABS_RX;
        slot->ry_axis = ABS_RY;
        slot->lt_axis = BIT_TEST( abs_bits, ABS_Z ) ? ABS_Z : -1;
        slot->rt_axis = BIT_TEST( abs_bits, ABS_RZ ) ? ABS_RZ : -1;
    }
    else
    {
        slot->rx_axis = BIT_TEST( abs_bits, ABS_Z ) ? ABS_Z : -1;
        slot->ry_axis = BIT_TEST( abs_bits, ABS_RZ ) ? ABS_RZ : -1;
        slot->lt_axis = -1;
        slot->rt_axis = -1;
    }
    slot->hatx_axis = BIT_TEST( abs_bits, ABS_HAT0X ) ? ABS_HAT0X : -1;
    slot->haty_axis = BIT_TEST( abs_bits, ABS_HAT0Y ) ? ABS_HAT0Y : -1;

    memset( ff_bits, 0, sizeof(ff_bits) );
    if (writable && ioctl( fd, EVIOCGBIT(EV_FF, sizeof(ff_bits)), ff_bits ) >= 0 &&
        BIT_TEST( ff_bits, FF_RUMBLE ))
    {
        slot->has_rumble = 1;
    }

    TRACE( "Opened evdev gamepad %s: '%s' vid=%04x pid=%04x bus=%s axes(rx=%d ry=%d lt=%d rt=%d) rumble=%d\n",
           slot->path, slot->name, slot->vendor_id, slot->product_id,
           slot->wireless ? "bt" : "usb",
           slot->rx_axis, slot->ry_axis, slot->lt_axis, slot->rt_axis, slot->has_rumble );
    return 1;
}

static void scan_evdev_devices(void)
{
    int idx;
    char path[64];

    for (idx = 0; idx < 64; idx++)
    {
        int free_slot = find_free_slot();
        if (free_slot < 0) break;
        snprintf( path, sizeof(path), "/dev/input/event%d", idx );
        if (path_already_open( path )) continue;
        if (probe_evdev_device( path, &g_slots[free_slot] ))
            __atomic_store_n( &pending_rumble[free_slot], 0, __ATOMIC_RELAXED );
    }
}

static float normalize_stick( const struct input_absinfo *ai, int invert )
{
    double min_v = (double)ai->minimum;
    double max_v = (double)ai->maximum;
    double half = 0.5 * (max_v - min_v);
    double center = 0.5 * (max_v + min_v);
    double norm, abs_n;
    const double dz = 0.06;

    if (half <= 0.0) return 0.0f;
    norm = ((double)ai->value - center) / half;
    if (norm < -1.0) norm = -1.0;
    if (norm > 1.0) norm = 1.0;
    abs_n = norm < 0.0 ? -norm : norm;
    if (abs_n < dz) return 0.0f;
    norm = (norm > 0.0 ? 1.0 : -1.0) * ((abs_n - dz) / (1.0 - dz));
    if (invert) norm = -norm;
    return (float)norm;
}

static float normalize_trigger( const struct input_absinfo *ai )
{
    double span = (double)ai->maximum - (double)ai->minimum;
    double norm;

    if (span <= 0.0) return 0.0f;
    norm = ((double)ai->value - (double)ai->minimum) / span;
    if (norm < 0.02) return 0.0f;
    if (norm > 1.0) norm = 1.0;
    return (float)norm;
}

static int read_slot_state( struct evdev_slot *s, struct gi_unix_pad_state *out )
{
    struct input_event evs[32];
    unsigned char key_bits[(KEY_MAX + 7) / 8];
    struct input_absinfo ai;
    ssize_t n;
    uint32_t btns = 0;

    if (s->fd < 0) return 0;

    /* Drain pending events and detect device disconnect immediately. */
    for (;;)
    {
        n = read( s->fd, evs, sizeof(evs) );
        if (n > 0) continue;
        if (n == 0) break;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        TRACE( "Evdev gamepad %s disconnected (errno=%d)\n", s->path, errno );
        close_slot( s );
        return 0;
    }

    memset( key_bits, 0, sizeof(key_bits) );
    if (ioctl( s->fd, EVIOCGKEY(sizeof(key_bits)), key_bits ) < 0)
    {
        TRACE( "Evdev gamepad %s EVIOCGKEY failed (errno=%d), closing\n", s->path, errno );
        close_slot( s );
        return 0;
    }

    if (BIT_TEST( key_bits, BTN_SOUTH )) btns |= GI_BTN_A;
    if (BIT_TEST( key_bits, BTN_EAST ))  btns |= GI_BTN_B;
    if (!s->swap_xy)
    {
        if (BIT_TEST( key_bits, BTN_NORTH )) btns |= GI_BTN_X;
        if (BIT_TEST( key_bits, BTN_WEST ))  btns |= GI_BTN_Y;
    }
    else
    {
        if (BIT_TEST( key_bits, BTN_WEST ))  btns |= GI_BTN_X;
        if (BIT_TEST( key_bits, BTN_NORTH )) btns |= GI_BTN_Y;
    }
    if (BIT_TEST( key_bits, BTN_TL ))     btns |= GI_BTN_LEFT_SHOULDER;
    if (BIT_TEST( key_bits, BTN_TR ))     btns |= GI_BTN_RIGHT_SHOULDER;
    if (BIT_TEST( key_bits, BTN_START ))  btns |= GI_BTN_MENU;
    if (BIT_TEST( key_bits, BTN_SELECT ) || BIT_TEST( key_bits, KEY_BACK ))
        btns |= GI_BTN_VIEW;
    if (BIT_TEST( key_bits, BTN_THUMBL )) btns |= GI_BTN_LEFT_STICK;
    if (BIT_TEST( key_bits, BTN_THUMBR )) btns |= GI_BTN_RIGHT_STICK;
    if (BIT_TEST( key_bits, BTN_DPAD_UP ))    btns |= GI_BTN_DPAD_UP;
    if (BIT_TEST( key_bits, BTN_DPAD_DOWN ))  btns |= GI_BTN_DPAD_DOWN;
    if (BIT_TEST( key_bits, BTN_DPAD_LEFT ))  btns |= GI_BTN_DPAD_LEFT;
    if (BIT_TEST( key_bits, BTN_DPAD_RIGHT )) btns |= GI_BTN_DPAD_RIGHT;

    memset( out, 0, sizeof(*out) );
    out->connected = 1;
    out->vendor_id = s->vendor_id;
    out->product_id = s->product_id;
    out->revision = s->revision;
    out->wireless = s->wireless;
    snprintf( out->name, sizeof(out->name), "%s", s->name );

    if (s->lx_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->lx_axis), &ai ) >= 0)
        out->left_x = normalize_stick( &ai, 0 );
    if (s->ly_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->ly_axis), &ai ) >= 0)
        out->left_y = normalize_stick( &ai, 1 );
    if (s->rx_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->rx_axis), &ai ) >= 0)
        out->right_x = normalize_stick( &ai, 0 );
    if (s->ry_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->ry_axis), &ai ) >= 0)
        out->right_y = normalize_stick( &ai, 1 );

    if (s->lt_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->lt_axis), &ai ) >= 0)
        out->left_trigger = normalize_trigger( &ai );
    else if (BIT_TEST( key_bits, BTN_TL2 ))
        out->left_trigger = 1.0f;

    if (s->rt_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->rt_axis), &ai ) >= 0)
        out->right_trigger = normalize_trigger( &ai );
    else if (BIT_TEST( key_bits, BTN_TR2 ))
        out->right_trigger = 1.0f;

    if (s->hatx_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->hatx_axis), &ai ) >= 0)
    {
        if (ai.value < 0) btns |= GI_BTN_DPAD_LEFT;
        else if (ai.value > 0) btns |= GI_BTN_DPAD_RIGHT;
    }
    if (s->haty_axis >= 0 && ioctl( s->fd, EVIOCGABS(s->haty_axis), &ai ) >= 0)
    {
        if (ai.value < 0) btns |= GI_BTN_DPAD_UP;
        else if (ai.value > 0) btns |= GI_BTN_DPAD_DOWN;
    }

    out->buttons = btns;
    return 1;
}

/* The polling thread owns the evdev handles. Never wait for device
 * discovery or a force-feedback ioctl on the caller's input thread.
 * Zero motor levels are an explicit stop, distinct from no update. */
static NTSTATUS set_rumble( void *args )
{
    const struct gi_unix_rumble_params *params = args;
    uint64_t request;

    if (!params || params->slot >= GI_UNIX_MAX_PADS) return STATUS_INVALID_PARAMETER;

    request = (1ULL << 32) | ((uint64_t)params->low_frequency << 16) | params->high_frequency;
    __atomic_store_n( &pending_rumble[params->slot], request, __ATOMIC_RELAXED );
    return STATUS_SUCCESS;
}

static void flush_rumble( unsigned int slot )
{
    struct evdev_slot *s = &g_slots[slot];
    struct ff_effect effect = {0};
    struct input_event play = {0};
    uint64_t request;

    request = __atomic_exchange_n( &pending_rumble[slot], 0, __ATOMIC_RELAXED );
    if (!request || s->fd < 0 || !s->has_rumble) return;

    effect.type = FF_RUMBLE;
    effect.id = s->ff_id;
    effect.u.rumble.strong_magnitude = (uint16_t)(request >> 16);
    effect.u.rumble.weak_magnitude = (uint16_t)request;
    effect.replay.length = (uint32_t)request ? 5000 : 0;
    if (ioctl( s->fd, EVIOCSFF, &effect ) < 0) return;

    s->ff_id = effect.id;
    play.type = EV_FF;
    play.code = effect.id;
    play.value = !!(uint32_t)request;
    if (write( s->fd, &play, sizeof(play) ) < 0)
        WARN( "Evdev rumble write failed on %s (errno=%d)\n", s->path, errno );
}

static NTSTATUS poll_gamepads( void *args )
{
    struct gi_unix_poll_params *params = args;
    uint64_t now;
    int i;

    if (!params) return STATUS_INVALID_PARAMETER;
    memset( params, 0, sizeof(*params) );

    pthread_mutex_lock( &g_evdev_lock );
    evdev_slots_init();
    /* Consume even disconnected slots before reusing them for a new pad. */
    for (i = 0; i < GI_UNIX_MAX_PADS; ++i) flush_rumble( i );
    now = monotonic_ms();
    if (g_last_scan_ms == 0 || now - g_last_scan_ms >= 500)
    {
        scan_evdev_devices();
        g_last_scan_ms = now;
    }
    for (i = 0; i < GI_UNIX_MAX_PADS; i++)
    {
        if (g_slots[i].fd >= 0)
            read_slot_state( &g_slots[i], &params->pads[i] );
    }
    pthread_mutex_unlock( &g_evdev_lock );
    return STATUS_SUCCESS;
}

#else /* HAVE_LINUX_INPUT_H */

static NTSTATUS poll_gamepads( void *args )
{
    struct gi_unix_poll_params *params = args;
    if (params) memset( params, 0, sizeof(*params) );
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS set_rumble( void *args )
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* HAVE_LINUX_INPUT_H */

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    poll_gamepads,
    set_rumble,
};

#ifdef _WIN64

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    poll_gamepads,
    set_rumble,
};

#endif /* _WIN64 */
