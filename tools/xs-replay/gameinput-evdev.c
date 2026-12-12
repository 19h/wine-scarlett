/*
 * Exercise the built GameInput Unix backend with simulated devices only.
 * Link with --wrap for each host operation below. See README.md.
 *
 * Copyright 2026 Wine GameOS contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include "config.h"
#include <assert.h>
#include <errno.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "wine/debug.h"
#include "../../dlls/gameinput/unixlib.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int scanning, resume, disconnected, outputs;
static struct ff_effect effect;
static struct input_event play;
static time_t seconds;

int __cdecl __wine_dbg_output( const char *str ) { return 0; }
int __cdecl __wine_dbg_header( enum __wine_debug_class cls, struct __wine_debug_channel *channel,
                               const char *function ) { return -1; }

int __wrap_clock_gettime( clockid_t id, struct timespec *ts )
{
    *ts = (struct timespec){seconds, 0};
    return 0;
}

int __wrap_open( const char *path, int flags, ... )
{
    if (!strcmp( path, "/dev/input/event0" )) return 100;
    if (!strcmp( path, "/dev/input/event1" ) && seconds == 2)
    {
        pthread_mutex_lock( &lock );
        scanning = 1;
        pthread_cond_signal( &cv );
        while (!resume) pthread_cond_wait( &cv, &lock );
        pthread_mutex_unlock( &lock );
    }
    errno = ENOENT;
    return -1;
}

int __wrap_close( int fd )
{
    assert( fd == 100 );
    return 0;
}

ssize_t __wrap_read( int fd, void *data, size_t count )
{
    assert( fd == 100 );
    errno = disconnected ? ENODEV : EAGAIN;
    return -1;
}

ssize_t __wrap_write( int fd, const void *data, size_t count )
{
    assert( fd == 100 && count == sizeof(play) );
    memcpy( &play, data, count );
    ++outputs;
    return count;
}

static void set_bit( unsigned char *bits, int bit )
{
    bits[bit / 8] |= 1u << (bit % 8);
}

int __wrap_ioctl( int fd, unsigned long op, ... )
{
    va_list ap;
    void *data;

    assert( fd == 100 );
    if (op == EVIOCRMFF) return 0;
    va_start( ap, op );
    data = va_arg( ap, void * );
    va_end( ap );
    if (op == EVIOCSFF)
    {
        effect = *(struct ff_effect *)data;
        ((struct ff_effect *)data)->id = 7;
        return 0;
    }

    memset( data, 0, _IOC_SIZE(op) );
    if (_IOC_NR(op) == _IOC_NR(EVIOCGBIT(EV_KEY, 0)))
    {
        set_bit( data, BTN_SOUTH );
        set_bit( data, BTN_EAST );
    }
    else if (_IOC_NR(op) == _IOC_NR(EVIOCGBIT(EV_ABS, 0)))
    {
        set_bit( data, ABS_X );
        set_bit( data, ABS_Y );
    }
    else if (_IOC_NR(op) == _IOC_NR(EVIOCGBIT(EV_FF, 0))) set_bit( data, FF_RUMBLE );
    return 0;
}

static void *poll_pads( void *arg )
{
    struct gi_unix_poll_params state;

    assert( !__wine_unix_call_funcs[unix_poll_gamepads]( &state ) );
    assert( state.pads[0].connected == !disconnected );
    return NULL;
}

static void rumble( uint16_t low, uint16_t high )
{
    struct gi_unix_rumble_params params = {0, low, high};

    assert( !__wine_unix_call_funcs[unix_set_rumble]( &params ) );
}

int main(void)
{
    pthread_t thread;

    alarm( 5 );
    seconds = 1;
    poll_pads( NULL );
    seconds = 2;
    assert( !pthread_create( &thread, NULL, poll_pads, NULL ) );
    pthread_mutex_lock( &lock );
    while (!scanning) pthread_cond_wait( &cv, &lock );
    /* The poller cannot finish discovery until both calls have returned. */
    rumble( 1, 2 );
    rumble( 0xffff, 0x8001 );
    assert( !outputs );
    resume = 1;
    pthread_cond_signal( &cv );
    pthread_mutex_unlock( &lock );
    pthread_join( thread, NULL );

    poll_pads( NULL );
    assert( outputs == 1 && effect.id == -1 && effect.type == FF_RUMBLE );
    assert( effect.u.rumble.strong_magnitude == 0xffff && effect.u.rumble.weak_magnitude == 0x8001 );
    assert( play.type == EV_FF && play.code == 7 && play.value == 1 );
    rumble( 1, 1 );
    rumble( 0, 0 );
    poll_pads( NULL );
    assert( outputs == 2 && effect.id == 7 && !effect.replay.length && !play.value );
    disconnected = 1;
    poll_pads( NULL );
    rumble( 3, 4 );
    disconnected = 0;
    ++seconds;
    poll_pads( NULL );
    poll_pads( NULL );
    assert( outputs == 2 );
    rumble( 0, 1 );
    poll_pads( NULL );
    assert( outputs == 3 && effect.id == -1 && play.value == 1 );
    puts( "GameInput passed blocked discovery, coalescing, stop and slot replacement" );
    return 0;
}
