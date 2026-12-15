/*
 * Xbox Audio Processing Unit client (xapu.dll)
 *
 * Implements the Xbox Scarlett hardware audio decoder / pitch-ramped
 * sample-rate converter ABI (XApuConnect, XApuDisconnect, XApuEnqueueCommand,
 * XApuDequeueResult, XApuGetResultCount, XApuGetUtilization).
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
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wine/debug.h"
#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(xapu);

/* Documented XAPU HRESULTs */
#define XAPU_E_QUEUE_FULL      ((HRESULT)0x8AC81000)
#define XAPU_E_PENDING_RESULTS ((HRESULT)0x8AC81001)
#define XAPU_E_INVALID_COMMAND ((HRESULT)0x8AC81002)
#define XAPU_E_INVALID_STREAM  ((HRESULT)0x8AC81003)
#define XAPU_E_ALREADY_ACTIVE  ((HRESULT)0x8AC81005)
#define XAPU_E_BAD_PACKET      ((HRESULT)0x8AC81008)

/* XApuProcessType */
#define XAPU_PROC_DECODE_OPUS         1u
#define XAPU_PROC_DECODE_CONVERT_OPUS 2u
#define XAPU_PROC_CONVERT_PCM         3u

/* Command kinds */
#define XAPU_CMD_ACTIVATE   1u
#define XAPU_CMD_DEACTIVATE 2u
#define XAPU_CMD_PROCESS    3u
#define XAPU_CMD_NOTIFY     4u
#define XAPU_CMD_RESET      5u

/* Command options */
#define XAPU_CMD_OPT_SIGNAL        1u
#define XAPU_CMD_OPT_FLUSH         2u
#define XAPU_CMD_OPT_RESET_DECODER 4u

/* Connect options */
#define XAPU_CONN_OPT_DEINTERLEAVED_INPUT  2u
#define XAPU_CONN_OPT_DEINTERLEAVED_OUTPUT 4u
#define XAPU_CONN_OPT_RESULT_EVENT         8u

/* XApuStateOptions */
#define XAPU_STATE_OUTPUT_READY          1u
#define XAPU_STATE_NEED_MORE_INPUT       2u
#define XAPU_STATE_MORE_OUTPUT_AVAILABLE 4u

static BOOL unix_ready;

struct xapu_connect_input
{
    uint32_t process;
    uint32_t streams;
    uint32_t commands_per_stream;
    uint32_t memory;
    uint32_t frames_per_output;
    uint32_t options;
};

struct xapu_connect_output
{
    void  *memory;
    HANDLE result_event;
};

#pragma pack(push, 1)

struct xapu_command_id
{
    uint32_t kind;
    uint32_t stream;
    uint32_t sequence;
    uint32_t options;
    uint64_t context;
};

struct xapu_activate
{
    struct xapu_command_id id;
    uint32_t               channels;
    uint32_t               init_length;
    const void            *init;
    float                  start_pitch;
    uint32_t               processing_length;
    void                  *processing;
};

struct xapu_process
{
    struct xapu_command_id id;
    float                  pitch_ramp;
    float                  target_pitch;
    uint32_t               first_frame;
    uint32_t               frame_count;
    uint32_t               input_length;
    const uint8_t         *input;
    uint32_t               output_length;
    uint8_t               *output;
};

struct xapu_result
{
    struct xapu_command_id id;
    uint32_t               state;
    uint64_t               state_data;
    uint64_t               usec;
    HRESULT                error;
    uint32_t               frames;
    uint32_t               output_length;
    uint8_t               *output;
    float                  pitch;
    uint32_t               input_length;
    const uint8_t         *input;
};

#pragma pack(pop)

/* Per-stream float buffer & pitch-ramped linear sample-rate converter */
struct xapu_fbuf
{
    float  *data;
    size_t  len;
    size_t  cap;
};

struct xapu_stream
{
    void            *decoder;
    bool             active;
    uint32_t         channels;
    bool             has_converter;
    float            start_pitch;
    float            pitch;
    double           pos;
    struct xapu_fbuf in_buf;
    struct xapu_fbuf out_buf;
};

struct xapu_session
{
    CRITICAL_SECTION    cs;
    uint8_t            *memory;
    size_t              memory_size;
    HANDLE              event;
    uint32_t            options;
    uint32_t            process;
    uint32_t            chunk;
    uint32_t            num_streams;
    uint32_t            per_stream;
    struct xapu_stream *streams;
    uint32_t           *queued;
    struct xapu_result *results;
    uint32_t            res_cap;
    uint32_t            res_head;
    uint32_t            res_tail;
    uint32_t            res_count;
    uint32_t            commands;
    uint32_t            dequeued;
    UINT                failed;
    bool                heard;
    float               pcm[2 * XAPU_MAX_OPUS_FRAMES];
};

static float clamp_pitch( float p )
{
    if (!isfinite( p )) return 1.0f;
    if (p < 0.125f) return 0.125f;
    if (p > 8.0f) return 8.0f;
    return p;
}

static bool fbuf_append( struct xapu_fbuf *b, const float *src, size_t count )
{
    if (!count) return true;
    if (b->len + count > b->cap)
    {
        size_t new_cap = b->cap ? b->cap * 2 : 2048;
        float *p;
        while (new_cap < b->len + count) new_cap *= 2;
        p = b->data ? HeapReAlloc( GetProcessHeap(), 0, b->data, new_cap * sizeof(float) )
                    : HeapAlloc( GetProcessHeap(), 0, new_cap * sizeof(float) );
        if (!p) return false;
        b->data = p;
        b->cap = new_cap;
    }
    if (src) memcpy( b->data + b->len, src, count * sizeof(float) );
    else memset( b->data + b->len, 0, count * sizeof(float) );
    b->len += count;
    return true;
}

static void fbuf_drain( struct xapu_fbuf *b, size_t count )
{
    if (count >= b->len)
    {
        b->len = 0;
        return;
    }
    memmove( b->data, b->data + count, (b->len - count) * sizeof(float) );
    b->len -= count;
}

static void fbuf_free( struct xapu_fbuf *b )
{
    if (b->data) HeapFree( GetProcessHeap(), 0, b->data );
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void stream_deactivate( struct xapu_stream *st )
{
    if (st->decoder) HeapFree( GetProcessHeap(), 0, st->decoder );
    fbuf_free( &st->in_buf );
    fbuf_free( &st->out_buf );
    memset( st, 0, sizeof(*st) );
}

static HRESULT init_decoder( struct xapu_stream *st, UINT channels )
{
    struct opus_init_params params = {0};

    params.channels = channels;
    params.decoder = (ULONG_PTR)st->decoder;
    if (!st->decoder)
    {
        if (!unix_ready || WINE_UNIX_CALL( opus_init, &params )) return E_NOTIMPL;
        if (!(st->decoder = HeapAlloc( GetProcessHeap(), 0, params.size ))) return E_OUTOFMEMORY;
        params.decoder = (ULONG_PTR)st->decoder;
    }
    if (!WINE_UNIX_CALL( opus_init, &params )) return S_OK;
    stream_deactivate( st );
    return E_FAIL;
}

/* Decode the entire packet to advance prediction history even for preroll.
 * Enqueue serializes access to the connection's scratch space. */
static HRESULT decode_packet( struct xapu_session *s, struct xapu_stream *st,
                              const struct xapu_process *cmd, const float **samples, UINT *frames )
{
    struct opus_decode_params params = {0};
    UINT first, i;

    params.decoder = (ULONG_PTR)st->decoder;
    params.input = (ULONG_PTR)cmd->input;
    params.length = cmd->input_length;
    params.output = (ULONG_PTR)s->pcm;
    if (WINE_UNIX_CALL( opus_decode, &params ))
    {
        if (!s->failed++) WARN( "Invalid Opus packet, process %u, length %u.\n", s->process, params.length );
        return XAPU_E_BAD_PACKET;
    }
    first = min( cmd->first_frame, params.frames );
    *frames = min( cmd->frame_count, params.frames - first );
    *samples = s->pcm + first * st->channels;
    if (!s->heard && TRACE_ON(xapu))
        for (i = 0; i < *frames * st->channels; ++i)
            if (fabsf( (*samples)[i] ) > 0.0001f)
            {
                TRACE( "Opus PCM active, process %u, channels %u, frames %u.\n", s->process, st->channels, *frames );
                s->heard = true;
                break;
            }
    return S_OK;
}

static size_t converter_run( struct xapu_stream *st, float target, float ramp )
{
    size_t ch = st->channels;
    size_t frames = st->in_buf.len / ch;
    size_t used;
    float tgt = isfinite( target ) ? clamp_pitch( target ) : st->pitch;
    float r = fabsf( isfinite( ramp ) ? ramp : 0.0f );
    float tmp[2];

    while ((size_t)st->pos + 1 < frames)
    {
        size_t i = (size_t)st->pos;
        float t = (float)(st->pos - (double)i);
        size_t c;
        for (c = 0; c < ch; c++)
        {
            float a = st->in_buf.data[i * ch + c];
            float b = st->in_buf.data[(i + 1) * ch + c];
            tmp[c] = a + (b - a) * t;
        }
        if (!fbuf_append( &st->out_buf, tmp, ch )) break;
        st->pos += (double)st->pitch;
        if (r == 0.0f) st->pitch = tgt;
        else if (st->pitch < tgt) st->pitch = (st->pitch + r < tgt) ? (st->pitch + r) : tgt;
        else st->pitch = (st->pitch - r > tgt) ? (st->pitch - r) : tgt;
    }

    used = (size_t)st->pos;
    if (used > frames) used = frames;
    fbuf_drain( &st->in_buf, used * ch );
    st->pos -= (double)used;
    if (st->pos < 0.0) st->pos = 0.0;
    return used;
}

static void write_f32_unaligned( uint8_t *dst, float val )
{
    memcpy( dst, &val, sizeof(val) );
}

static float read_f32_unaligned( const uint8_t *src )
{
    float val;
    memcpy( &val, src, sizeof(val) );
    return val;
}

static void process_decode_only( struct xapu_session *s, struct xapu_stream *st,
                                 const struct xapu_process *cmd, struct xapu_result *res )
{
    UINT frames, max_out_frames, bytes, i;
    const float *samples;

    res->input = cmd->input;
    res->input_length = cmd->input_length;
    res->output = cmd->output;

    if (!cmd->input || !cmd->output || cmd->input_length == 0)
    {
        res->error = E_INVALIDARG;
        return;
    }

    if (FAILED( res->error = decode_packet( s, st, cmd, &samples, &frames ) )) return;
    max_out_frames = cmd->output_length / (4u * st->channels);
    if (frames > max_out_frames) frames = max_out_frames;

    bytes = frames * st->channels * 4u;
    if (st->channels == 2 && (s->options & XAPU_CONN_OPT_DEINTERLEAVED_OUTPUT))
    {
        for (i = 0; i < frames; ++i)
        {
            write_f32_unaligned( cmd->output + i * 4, samples[2 * i] );
            write_f32_unaligned( cmd->output + (frames + i) * 4, samples[2 * i + 1] );
        }
    }
    else if (bytes) memcpy( cmd->output, samples, bytes );

    res->frames = frames;
    res->output_length = bytes;
    res->state = frames ? XAPU_STATE_OUTPUT_READY : 0;
}

static void process_convert( struct xapu_session *s, struct xapu_stream *st,
                             const struct xapu_process *cmd, struct xapu_result *res )
{
    size_t ch = st->channels;
    size_t unconverted_before = st->in_buf.len / ch;
    size_t added_frames = 0;
    size_t used, used_here, ready, chunk, give, room, left, kept, i, c;
    bool deinterleaved_out = ((s->options & XAPU_CONN_OPT_DEINTERLEAVED_OUTPUT) != 0) && (ch == 2);
    bool flush = (cmd->id.options & XAPU_CMD_OPT_FLUSH) != 0;

    res->input = cmd->input;
    res->input_length = cmd->input_length;
    res->output = cmd->output;

    if ((!cmd->input && cmd->input_length) || !cmd->output)
    {
        res->error = E_INVALIDARG;
        return;
    }

    if (s->process == XAPU_PROC_DECODE_CONVERT_OPUS)
    {
        if (cmd->input_length > 0)
        {
            const float *samples;
            UINT count;

            if (FAILED( res->error = decode_packet( s, st, cmd, &samples, &count ) )) return;
            if (!fbuf_append( &st->in_buf, samples, (size_t)count * ch ))
            {
                res->error = E_OUTOFMEMORY;
                return;
            }
            added_frames = count;
        }
    }
    else /* XAPU_PROC_CONVERT_PCM */
    {
        size_t total_floats = cmd->input_length / 4;
        size_t count = total_floats / ch;
        bool deinterleaved_in = ((s->options & XAPU_CONN_OPT_DEINTERLEAVED_INPUT) != 0) && (ch == 2);
        if (count > 0)
        {
            for (i = 0; i < count; i++)
            {
                float frame[2];
                if (deinterleaved_in)
                {
                    frame[0] = read_f32_unaligned( cmd->input + i * 4 );
                    frame[1] = read_f32_unaligned( cmd->input + (count + i) * 4 );
                }
                else
                {
                    for (c = 0; c < ch; c++)
                        frame[c] = read_f32_unaligned( cmd->input + (i * ch + c) * 4 );
                }
                if (!fbuf_append( &st->in_buf, frame, ch )) break;
            }
            added_frames = count;
        }
    }

    used = converter_run( st, cmd->target_pitch, cmd->pitch_ramp );
    used_here = used < (unconverted_before + added_frames) ? used : (unconverted_before + added_frames);

    chunk = s->chunk;
    ready = st->out_buf.len / ch;
    if (ready >= chunk) give = chunk;
    else if (flush) give = ready;
    else give = 0;

    room = cmd->output_length / 4;
    if (deinterleaved_out)
    {
        size_t cap = room > chunk ? (room - chunk) : 0;
        if (cap > chunk) cap = chunk;
        if (give > cap) give = cap;
    }
    else
    {
        size_t cap = room / ch;
        if (give > cap) give = cap;
    }

    for (i = 0; i < give; i++)
    {
        if (deinterleaved_out)
        {
            write_f32_unaligned( cmd->output + i * 4, st->out_buf.data[2 * i] );
            write_f32_unaligned( cmd->output + (chunk + i) * 4, st->out_buf.data[2 * i + 1] );
        }
        else
        {
            for (c = 0; c < ch; c++)
                write_f32_unaligned( cmd->output + (i * ch + c) * 4, st->out_buf.data[i * ch + c] );
        }
    }
    if (give) fbuf_drain( &st->out_buf, give * ch );

    left = st->out_buf.len / ch;
    kept = st->in_buf.len / ch;

    res->frames = (uint32_t)give;
    if (give == 0) res->output_length = 0;
    else if (deinterleaved_out) res->output_length = (uint32_t)((chunk + give) * 4);
    else res->output_length = (uint32_t)(give * ch * 4);
    res->pitch = st->pitch;
    res->state = (give > 0 ? XAPU_STATE_OUTPUT_READY : 0) |
                 (left >= chunk ? XAPU_STATE_MORE_OUTPUT_AVAILABLE : XAPU_STATE_NEED_MORE_INPUT);
    res->state_data = ((uint64_t)(left < 0xffff ? left : 0xffff)) |
                      (((uint64_t)(used_here < 0xffff ? used_here : 0xffff)) << 16) |
                      (((uint64_t)(kept < 0xffff ? kept : 0xffff)) << 48);
}

HRESULT WINAPI XApuConnect( const struct xapu_connect_input *input,
                            struct xapu_connect_output *output,
                            struct xapu_session **out )
{
    struct xapu_session *s;
    uint32_t cap;

    TRACE( "(in=%p, out=%p, handle=%p)\n", input, output, out );
    if (!input || !output || !out) return E_INVALIDARG;

    if (input->streams < 1 || input->streams > 500 ||
        input->commands_per_stream < 1 || input->commands_per_stream > 16 ||
        input->memory == 0)
        return E_INVALIDARG;

    if (input->process == XAPU_PROC_DECODE_OPUS)
    {
        if (input->frames_per_output != 0) return E_INVALIDARG;
    }
    else if (input->process == XAPU_PROC_DECODE_CONVERT_OPUS || input->process == XAPU_PROC_CONVERT_PCM)
    {
        uint32_t f = input->frames_per_output;
        if (f != 256 && f != 480 && f != 512 && f != 960 && f != 1024)
            return E_INVALIDARG;
    }
    else
    {
        WARN( "Unknown XApuProcessType %u\n", input->process );
        return E_NOTIMPL;
    }

    s = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s) );
    if (!s) return E_OUTOFMEMORY;

    s->memory = VirtualAlloc( NULL, input->memory, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE );
    if (!s->memory)
    {
        HeapFree( GetProcessHeap(), 0, s );
        return E_OUTOFMEMORY;
    }
    s->memory_size = input->memory;

    if (input->options & XAPU_CONN_OPT_RESULT_EVENT)
    {
        s->event = CreateEventW( NULL, FALSE, FALSE, NULL );
        if (!s->event)
        {
            VirtualFree( s->memory, 0, MEM_RELEASE );
            HeapFree( GetProcessHeap(), 0, s );
            return E_OUTOFMEMORY;
        }
    }

    cap = input->streams * input->commands_per_stream + 64;
    s->streams = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, input->streams * sizeof(*s->streams) );
    s->queued = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, input->streams * sizeof(*s->queued) );
    s->results = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(*s->results) );
    if (!s->streams || !s->queued || !s->results)
    {
        if (s->event) CloseHandle( s->event );
        VirtualFree( s->memory, 0, MEM_RELEASE );
        HeapFree( GetProcessHeap(), 0, s->streams );
        HeapFree( GetProcessHeap(), 0, s->queued );
        HeapFree( GetProcessHeap(), 0, s->results );
        HeapFree( GetProcessHeap(), 0, s );
        return E_OUTOFMEMORY;
    }

    InitializeCriticalSection( &s->cs );
    s->options = input->options;
    s->process = input->process;
    s->chunk = input->frames_per_output;
    s->num_streams = input->streams;
    s->per_stream = input->commands_per_stream;
    s->res_cap = cap;

    output->memory = s->memory;
    output->result_event = s->event;
    *out = s;

    TRACE( "Connected XAPU: proc=%u streams=%u cmds/s=%u mem=%u chunk=%u opt=%#x -> mem=%p ev=%p\n",
           input->process, input->streams, input->commands_per_stream,
           input->memory, input->frames_per_output, input->options, s->memory, s->event );
    return S_OK;
}

HRESULT WINAPI XApuDisconnect( struct xapu_session *s )
{
    uint32_t i;
    TRACE( "(%p)\n", s );
    if (!s) return E_INVALIDARG;

    for (i = 0; i < s->num_streams; i++)
        stream_deactivate( &s->streams[i] );

    DeleteCriticalSection( &s->cs );
    if (s->event) CloseHandle( s->event );
    if (s->memory) VirtualFree( s->memory, 0, MEM_RELEASE );
    HeapFree( GetProcessHeap(), 0, s->streams );
    HeapFree( GetProcessHeap(), 0, s->queued );
    HeapFree( GetProcessHeap(), 0, s->results );
    HeapFree( GetProcessHeap(), 0, s );
    return S_OK;
}

HRESULT WINAPI XApuEnqueueCommand( struct xapu_session *s, const void *cmd_ptr, uint32_t *total )
{
    struct xapu_command_id id;
    struct xapu_result res;
    struct xapu_stream *st;

    if (!s || !cmd_ptr) return E_INVALIDARG;
    memcpy( &id, cmd_ptr, sizeof(id) );

    EnterCriticalSection( &s->cs );
    if (id.stream >= s->num_streams)
    {
        LeaveCriticalSection( &s->cs );
        return XAPU_E_INVALID_STREAM;
    }
    if (s->queued[id.stream] >= s->per_stream || s->res_count >= s->res_cap)
    {
        LeaveCriticalSection( &s->cs );
        return XAPU_E_QUEUE_FULL;
    }

    memset( &res, 0, sizeof(res) );
    res.id = id;
    res.error = S_OK;
    res.pitch = 1.0f;
    st = &s->streams[id.stream];

    switch (id.kind)
    {
    case XAPU_CMD_ACTIVATE:
    {
        struct xapu_activate act;
        memcpy( &act, cmd_ptr, sizeof(act) );
        if (st->active)
        {
            res.error = XAPU_E_ALREADY_ACTIVE;
        }
        else if (act.channels < 1 || act.channels > 2)
        {
            res.error = E_INVALIDARG;
        }
        else
        {
            memset( st, 0, sizeof(*st) );
            if (s->process != XAPU_PROC_CONVERT_PCM &&
                FAILED( res.error = init_decoder( st, act.channels ) )) break;
            st->active = true;
            st->channels = act.channels;
            st->has_converter = (s->process != XAPU_PROC_DECODE_OPUS);
            st->start_pitch = clamp_pitch( act.start_pitch );
            st->pitch = st->start_pitch;
            res.pitch = st->pitch;
        }
        break;
    }
    case XAPU_CMD_DEACTIVATE:
        stream_deactivate( st );
        break;
    case XAPU_CMD_RESET:
        if (st->decoder && FAILED( res.error = init_decoder( st, st->channels ) )) break;
        if (st->active && st->has_converter && !(id.options & XAPU_CMD_OPT_RESET_DECODER))
        {
            st->in_buf.len = 0;
            st->out_buf.len = 0;
            st->pos = 0.0;
            st->pitch = st->start_pitch;
        }
        break;
    case XAPU_CMD_NOTIFY:
        break;
    case XAPU_CMD_PROCESS:
    {
        struct xapu_process proc;
        memcpy( &proc, cmd_ptr, sizeof(proc) );
        if (!st->active)
            res.error = XAPU_E_INVALID_STREAM;
        else if (!st->has_converter)
            process_decode_only( s, st, &proc, &res );
        else
            process_convert( s, st, &proc, &res );
        break;
    }
    default:
        LeaveCriticalSection( &s->cs );
        return XAPU_E_INVALID_COMMAND;
    }

    s->queued[id.stream]++;
    s->commands++;
    s->results[s->res_tail] = res;
    s->res_tail = (s->res_tail + 1) % s->res_cap;
    s->res_count++;
    if (total) *total = s->commands;
    LeaveCriticalSection( &s->cs );

    if ((id.options & XAPU_CMD_OPT_SIGNAL) && s->event)
        SetEvent( s->event );
    return S_OK;
}

uint32_t WINAPI XApuGetResultCount( struct xapu_session *s, uint32_t *total )
{
    uint32_t cnt;
    if (!s) return 0;
    EnterCriticalSection( &s->cs );
    if (total) *total = s->dequeued;
    cnt = s->res_count;
    LeaveCriticalSection( &s->cs );
    return cnt;
}

HRESULT WINAPI XApuDequeueResult( struct xapu_session *s, void *out_result )
{
    struct xapu_result res;
    if (!s || !out_result) return E_INVALIDARG;

    EnterCriticalSection( &s->cs );
    if (s->res_count == 0)
    {
        LeaveCriticalSection( &s->cs );
        return XAPU_E_PENDING_RESULTS;
    }
    res = s->results[s->res_head];
    s->res_head = (s->res_head + 1) % s->res_cap;
    s->res_count--;
    if (res.id.stream < s->num_streams && s->queued[res.id.stream] > 0)
        s->queued[res.id.stream]--;
    s->dequeued++;
    LeaveCriticalSection( &s->cs );

    memcpy( out_result, &res, sizeof(res) );
    return S_OK;
}

HRESULT WINAPI XApuGetUtilization( struct xapu_session *s, void *util )
{
    if (util) memset( util, 0, 32 );
    return S_OK;
}

BOOL WINAPI DllMain( HINSTANCE inst, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls( inst );
        unix_ready = !__wine_init_unix_call();
    }
    return TRUE;
}
