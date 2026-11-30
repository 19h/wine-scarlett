/*
 * Xbox Hardware Audio DSP client (chad.dll)
 *
 * Implements the Xbox Scarlett hardware audio DSP ABI
 * (XDspConnectWithMaximumStreamLimit, XDspConnect, XDspDisconnect,
 * XDspActivate, XDspDeactivate, XDspSubmitCommand) with partitioned
 * overlap-save FFT convolution for mono 1024-frame convolution streams.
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

#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(chad);

#define XDSP_KIND_CONVOLUTION        1u
#define XDSP_OPT_STEREO              (2u | 8u)
#define XDSP_OPT_NOT_FOR_CONVOLUTION 4u

#define XDSP_FFT_N   2048u
#define XDSP_BLK_N   1024u
#define XDSP_TRAILER 0xFFFFACE1u
#define XDSP_GAIN    2.0f

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#pragma pack(push, 1)
struct xdsp_stream_desc
{
    uint32_t     kind;
    uint32_t     options;
    uint32_t     frames;
    uint32_t     channels;
    uint32_t     ir_floats;
    const float *ir;
};
#pragma pack(pop)

struct xdsp_status
{
    volatile LONG    submitted;
    volatile LONG    completed;
    uint32_t         reserved;
    volatile HRESULT result;
};

struct xdsp_command
{
    float        gains[2];
    const float *input;
    float       *output;
    uint64_t     reserved;
};

struct xdsp_fft_tables
{
    float    cos_tab[XDSP_FFT_N / 2];
    float    sin_tab[XDSP_FFT_N / 2];
    uint16_t rev[XDSP_FFT_N];
};

static INIT_ONCE g_fft_once = INIT_ONCE_STATIC_INIT;
static struct xdsp_fft_tables g_fft;

static BOOL CALLBACK fft_init_once( INIT_ONCE *once, void *param, void **ctx )
{
    uint32_t i, k;
    for (i = 0; i < XDSP_FFT_N; i++)
    {
        uint32_t v = i, r = 0, b;
        for (b = 0; b < 11; b++)
        {
            r = (r << 1) | (v & 1u);
            v >>= 1;
        }
        g_fft.rev[i] = (uint16_t)r;
    }
    for (k = 0; k < XDSP_FFT_N / 2; k++)
    {
        double a = -2.0 * M_PI * (double)k / (double)XDSP_FFT_N;
        g_fft.cos_tab[k] = (float)cos( a );
        g_fft.sin_tab[k] = (float)sin( a );
    }
    return TRUE;
}

static void fft_run( float re[XDSP_FFT_N], float im[XDSP_FFT_N], bool inverse )
{
    uint32_t i, len;
    float sign = inverse ? -1.0f : 1.0f;

    InitOnceExecuteOnce( &g_fft_once, fft_init_once, NULL, NULL );

    for (i = 0; i < XDSP_FFT_N; i++)
    {
        uint32_t j = g_fft.rev[i];
        if (i < j)
        {
            float tr = re[i], ti = im[i];
            re[i] = re[j];
            im[i] = im[j];
            re[j] = tr;
            im[j] = ti;
        }
    }

    for (len = 2; len <= XDSP_FFT_N; len <<= 1)
    {
        uint32_t half = len >> 1;
        uint32_t step = XDSP_FFT_N / len;
        uint32_t start;
        for (start = 0; start < XDSP_FFT_N; start += len)
        {
            uint32_t k;
            for (k = 0; k < half; k++)
            {
                float wr = g_fft.cos_tab[k * step];
                float wi = sign * g_fft.sin_tab[k * step];
                uint32_t a = start + k;
                uint32_t b = a + half;
                float br = re[b] * wr - im[b] * wi;
                float bi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - br;
                im[b] = im[a] - bi;
                re[a] += br;
                im[a] += bi;
            }
        }
    }
}

struct xdsp_convolver
{
    size_t parts;
    float *h_re;
    float *h_im;
    float *x_re;
    float *x_im;
    size_t head;
    size_t quiet;
};

static struct xdsp_convolver *convolver_create( const float *ir, uint32_t ir_floats )
{
    struct xdsp_convolver *c;
    size_t blocks, parts, k, bin, total_bins;
    uint32_t trailer_word = 0;

    if (!ir || ir_floats == 0 || (ir_floats % XDSP_FFT_N) != 0)
        return NULL;

    blocks = ir_floats / XDSP_FFT_N;
    memcpy( &trailer_word, &ir[(blocks - 1) * XDSP_FFT_N], sizeof(trailer_word) );
    if (trailer_word == XDSP_TRAILER)
        blocks--;

    while (blocks > 0)
    {
        const float *blk = &ir[(blocks - 1) * XDSP_FFT_N];
        bool all_zero = true;
        uint32_t i;
        for (i = 0; i < XDSP_FFT_N; i++)
        {
            if (blk[i] != 0.0f)
            {
                all_zero = false;
                break;
            }
        }
        if (!all_zero) break;
        blocks--;
    }

    parts = blocks ? blocks : 1;
    total_bins = parts * XDSP_BLK_N;

    c = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c) );
    if (!c) return NULL;

    c->h_re = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total_bins * sizeof(float) );
    c->h_im = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total_bins * sizeof(float) );
    c->x_re = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total_bins * sizeof(float) );
    c->x_im = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total_bins * sizeof(float) );
    if (!c->h_re || !c->h_im || !c->x_re || !c->x_im)
    {
        HeapFree( GetProcessHeap(), 0, c->h_re );
        HeapFree( GetProcessHeap(), 0, c->h_im );
        HeapFree( GetProcessHeap(), 0, c->x_re );
        HeapFree( GetProcessHeap(), 0, c->x_im );
        HeapFree( GetProcessHeap(), 0, c );
        return NULL;
    }

    for (k = 0; k < blocks; k++)
    {
        const float *blk = &ir[k * XDSP_FFT_N];
        for (bin = 0; bin < XDSP_BLK_N; bin++)
        {
            float r = blk[2 * bin];
            float im = blk[2 * bin + 1];
            c->h_re[k * XDSP_BLK_N + bin] = isfinite( r ) ? r : 0.0f;
            c->h_im[k * XDSP_BLK_N + bin] = isfinite( im ) ? im : 0.0f;
        }
    }

    c->parts = parts;
    c->head = 0;
    c->quiet = parts;
    return c;
}

static void convolver_destroy( struct xdsp_convolver *c )
{
    if (!c) return;
    HeapFree( GetProcessHeap(), 0, c->h_re );
    HeapFree( GetProcessHeap(), 0, c->h_im );
    HeapFree( GetProcessHeap(), 0, c->x_re );
    HeapFree( GetProcessHeap(), 0, c->x_im );
    HeapFree( GetProcessHeap(), 0, c );
}

static void convolver_process( struct xdsp_convolver *c, const float *input, float *output, float gain )
{
    float re[XDSP_FFT_N], im[XDSP_FFT_N];
    float yr[XDSP_FFT_N], yi[XDSP_FFT_N];
    bool silent = true;
    size_t i, k, bin, slot;
    float scale;

    for (i = 0; i < XDSP_BLK_N; i++)
    {
        if (input[i] != 0.0f && isfinite( input[i] ))
        {
            silent = false;
            break;
        }
    }

    c->head = (c->head + 1) % c->parts;
    slot = c->head * XDSP_BLK_N;

    if (silent)
    {
        if (c->quiet < c->parts) c->quiet++;
        memset( &c->x_re[slot], 0, XDSP_BLK_N * sizeof(float) );
        memset( &c->x_im[slot], 0, XDSP_BLK_N * sizeof(float) );
        if (c->quiet >= c->parts)
        {
            memset( output, 0, XDSP_BLK_N * sizeof(float) );
            return;
        }
    }
    else
    {
        c->quiet = 0;
        for (i = 0; i < XDSP_BLK_N; i++)
            re[i] = isfinite( input[i] ) ? input[i] : 0.0f;
        memset( &re[XDSP_BLK_N], 0, XDSP_BLK_N * sizeof(float) );
        memset( im, 0, sizeof(im) );
        fft_run( re, im, false );
        memcpy( &c->x_re[slot], re, XDSP_BLK_N * sizeof(float) );
        memcpy( &c->x_im[slot], im, XDSP_BLK_N * sizeof(float) );
    }

    memset( yr, 0, sizeof(yr) );
    memset( yi, 0, sizeof(yi) );
    for (k = 0; k < c->parts; k++)
    {
        size_t xoff = ((c->head + c->parts - k) % c->parts) * XDSP_BLK_N;
        size_t hoff = k * XDSP_BLK_N;
        const float *xr = &c->x_re[xoff];
        const float *xi = &c->x_im[xoff];
        const float *hr = &c->h_re[hoff];
        const float *hi = &c->h_im[hoff];
        for (bin = 0; bin < XDSP_BLK_N; bin++)
        {
            yr[bin] += xr[bin] * hr[bin] - xi[bin] * hi[bin];
            yi[bin] += xr[bin] * hi[bin] + xi[bin] * hr[bin];
        }
    }

    for (bin = 1; bin < XDSP_BLK_N; bin++)
    {
        yr[XDSP_FFT_N - bin] = yr[bin];
        yi[XDSP_FFT_N - bin] = -yi[bin];
    }
    yi[0] = 0.0f;

    fft_run( yr, yi, true );

    scale = gain / (float)XDSP_FFT_N;
    for (i = 0; i < XDSP_BLK_N; i++)
        output[i] = yr[XDSP_BLK_N + i] * scale;
}

static void apply_gain_ramp( float *output, uint32_t frames, uint32_t channels, const float gains[2] )
{
    float begin = gains[0], end = gains[1];
    float step;
    uint32_t i, c;

    if ((begin == 1.0f && end == 1.0f) || frames == 0)
        return;

    if (channels == 0) channels = 1;
    step = (end - begin) / (float)frames;
    for (i = 0; i < frames; i++)
    {
        float scale = begin + (float)i * step;
        for (c = 0; c < channels; c++)
            output[i * channels + c] *= scale;
    }
}

struct xdsp_session
{
    CRITICAL_SECTION cs;
    uint32_t         max_streams;
    uint32_t         active;
};

struct xdsp_stream
{
    struct xdsp_session   *dsp;
    uint32_t               frames;
    uint32_t               channels;
    struct xdsp_status     status;
    struct xdsp_convolver *convolver;
};

static bool stream_desc_valid( const struct xdsp_stream_desc *desc )
{
    bool shape;
    if (desc->kind == XDSP_KIND_CONVOLUTION)
    {
        shape = (desc->channels >= 1 && desc->channels <= 2) &&
                (desc->frames == 0x200 || desc->frames == 0x400) &&
                ((desc->options & XDSP_OPT_NOT_FOR_CONVOLUTION) == 0);
    }
    else
    {
        shape = (desc->channels == 1) &&
                (desc->frames == 0x200 || desc->frames == 0x400 || desc->frames == 0x800);
    }
    return shape && (((desc->options & XDSP_OPT_STEREO) == 0) || desc->channels == 2);
}

HRESULT WINAPI XDspConnectWithMaximumStreamLimit( void *base, uint32_t base_length, uint32_t ir_seconds,
                                                  uint32_t max_streams, uint32_t max_channels,
                                                  struct xdsp_session **out_dsp )
{
    struct xdsp_session *dsp;

    TRACE( "(base=%p, len=%#x, ir_sec=%u, max_streams=%u, max_ch=%u, out=%p)\n",
           base, base_length, ir_seconds, max_streams, max_channels, out_dsp );

    if (!base || base_length < 0x10000 || base_length > 0x1F400000 ||
        ir_seconds > 0x80 || max_streams > 0x100 || max_channels > 2)
        return E_INVALIDARG;
    if (!out_dsp)
        return E_POINTER;

    dsp = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dsp) );
    if (!dsp) return E_OUTOFMEMORY;

    InitializeCriticalSection( &dsp->cs );
    dsp->max_streams = max_streams;
    dsp->active = 0;

    *out_dsp = dsp;
    return S_OK;
}

HRESULT WINAPI XDspConnect( void *base, uint32_t base_length, uint32_t ir_seconds,
                            uint32_t max_channels, struct xdsp_session **out_dsp )
{
    return XDspConnectWithMaximumStreamLimit( base, base_length, ir_seconds, 0x100, max_channels, out_dsp );
}

HRESULT WINAPI XDspDisconnect( struct xdsp_session *dsp )
{
    TRACE( "(%p)\n", dsp );
    if (!dsp) return E_INVALIDARG;

    DeleteCriticalSection( &dsp->cs );
    HeapFree( GetProcessHeap(), 0, dsp );
    return S_OK;
}

HRESULT WINAPI XDspActivate( struct xdsp_session *dsp, const struct xdsp_stream_desc *desc_ptr,
                             const struct xdsp_status **out_status, struct xdsp_stream **out_stream )
{
    struct xdsp_stream_desc desc;
    struct xdsp_stream *st;

    TRACE( "(dsp=%p, desc=%p, out_status=%p, out_stream=%p)\n", dsp, desc_ptr, out_status, out_stream );

    if (!out_status || !out_stream) return E_POINTER;
    if (!dsp || !desc_ptr) return E_INVALIDARG;

    memcpy( &desc, desc_ptr, sizeof(desc) );
    if (!stream_desc_valid( &desc )) return E_INVALIDARG;

    EnterCriticalSection( &dsp->cs );
    if (dsp->active >= dsp->max_streams)
    {
        LeaveCriticalSection( &dsp->cs );
        return E_OUTOFMEMORY;
    }
    dsp->active++;
    LeaveCriticalSection( &dsp->cs );

    st = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*st) );
    if (!st)
    {
        EnterCriticalSection( &dsp->cs );
        dsp->active--;
        LeaveCriticalSection( &dsp->cs );
        return E_OUTOFMEMORY;
    }

    st->dsp = dsp;
    st->frames = desc.frames;
    st->channels = desc.channels;
    st->status.result = S_OK;

    if (desc.kind == XDSP_KIND_CONVOLUTION && desc.channels == 1 &&
        desc.frames == XDSP_BLK_N && desc.ir != NULL)
    {
        st->convolver = convolver_create( desc.ir, desc.ir_floats );
    }

    TRACE( "Activated DSP stream %p (kind=%u opt=%#x frames=%u ch=%u ir_floats=%u convolver=%p)\n",
           st, desc.kind, desc.options, desc.frames, desc.channels, desc.ir_floats, st->convolver );

    *out_status = &st->status;
    *out_stream = st;
    return S_OK;
}

HRESULT WINAPI XDspDeactivate( struct xdsp_stream *st )
{
    struct xdsp_session *dsp;

    TRACE( "(%p)\n", st );
    if (!st) return E_INVALIDARG;

    dsp = st->dsp;
    convolver_destroy( st->convolver );
    HeapFree( GetProcessHeap(), 0, st );

    if (dsp)
    {
        EnterCriticalSection( &dsp->cs );
        if (dsp->active > 0) dsp->active--;
        LeaveCriticalSection( &dsp->cs );
    }
    return S_OK;
}

HRESULT WINAPI XDspSubmitCommand( struct xdsp_stream *st, const struct xdsp_command *cmd, uint32_t *out_ticket )
{
    uint32_t samples;
    LONG next;

    if (!st || !cmd) return E_INVALIDARG;

    samples = st->frames * st->channels;
    if (cmd->output && cmd->input && st->convolver)
    {
        convolver_process( st->convolver, cmd->input, cmd->output, XDSP_GAIN );
        apply_gain_ramp( cmd->output, st->frames, st->channels, cmd->gains );
    }
    else if (cmd->output && samples)
    {
        memset( cmd->output, 0, samples * sizeof(float) );
    }

    next = st->status.submitted + 1;
    InterlockedExchange( &st->status.submitted, next );
    InterlockedExchange( (volatile LONG *)&st->status.result, S_OK );
    InterlockedExchange( &st->status.completed, next );

    if (out_ticket) *out_ticket = (uint32_t)next;
    return S_OK;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls( inst );
    return TRUE;
}
