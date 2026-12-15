/* XAPU host Opus decoder. SPDX-License-Identifier: LGPL-2.1-or-later */
#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "wine/debug.h"
#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(xapu);

static pthread_once_t once = PTHREAD_ONCE_INIT;
static int (*decoder_size)( int );
static int (*decoder_init)( void *, int, int );
static int (*decode_float)( void *, const unsigned char *, int, float *, int, int );

static void load_opus(void)
{
    void *lib = dlopen( "libopus.so.0", RTLD_NOW | RTLD_LOCAL );

    if (lib && (decoder_size = dlsym( lib, "opus_decoder_get_size" )) &&
        (decoder_init = dlsym( lib, "opus_decoder_init" )) &&
        (decode_float = dlsym( lib, "opus_decode_float" ))) return;
    ERR( "Could not load Opus decoder: %s\n", dlerror() );
    if (lib) dlclose( lib );
}

static NTSTATUS init_decoder( void *args )
{
    struct opus_init_params *params = args;
    int size;

    pthread_once( &once, load_opus );
    if (!decode_float) return STATUS_DLL_NOT_FOUND;
    if (!params->decoder)
    {
        if ((size = decoder_size( params->channels )) <= 0) return STATUS_INVALID_PARAMETER;
        params->size = size;
    }
    else if (decoder_init( (void *)(ULONG_PTR)params->decoder, 48000, params->channels ))
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

static NTSTATUS decode_packet( void *args )
{
    struct opus_decode_params *params = args;
    int frames;

    if (!params->length || params->length > INT_MAX) return STATUS_INVALID_PARAMETER;
    frames = decode_float( (void *)(ULONG_PTR)params->decoder, (const unsigned char *)(ULONG_PTR)params->input,
                           params->length, (float *)(ULONG_PTR)params->output, XAPU_MAX_OPUS_FRAMES, 0 );
    if (frames <= 0) return STATUS_INVALID_PARAMETER;
    params->frames = frames;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] = { init_decoder, decode_packet };
#ifdef _WIN64
const unixlib_entry_t __wine_unix_call_wow64_funcs[] = { init_decoder, decode_packet };
#endif
