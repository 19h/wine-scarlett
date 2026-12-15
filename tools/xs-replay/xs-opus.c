/* XAPU command ABI regression test. SPDX-License-Identifier: LGPL-2.1-or-later
 * Build with x86_64-w64-mingw32-gcc -o xs-opus.exe xs-opus.c
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>

/* A 10 ms synthetic stereo tone (440/880 Hz), encoded with libopus. */
static const BYTE tone[] = {
    0xf4, 0x7e, 0xfa, 0xc5, 0x3f, 0xed, 0x45, 0xde, 0x27, 0x0d, 0x26, 0x41, 0x8d, 0xd1, 0x52, 0x9d,
    0x8d, 0xe7, 0x3a, 0xcb, 0x2d, 0xdf, 0x29, 0xf5, 0x5b, 0x5f, 0xcd, 0x9a, 0xa7, 0x69, 0xe1, 0x2b,
    0xbf, 0x6e, 0xa9, 0xa0, 0x48, 0xd1, 0x1f, 0x6b, 0xd9, 0xf3, 0xc9, 0xb9, 0x68, 0x23, 0xf7, 0xd9,
    0xbb, 0x0e, 0x0e, 0x79, 0x90, 0x98, 0xe2, 0x30, 0x1a, 0x91, 0x28, 0xd7, 0x06, 0x95, 0x9f, 0x24,
    0xa8, 0xc6, 0x40, 0xd0, 0x31, 0x6b, 0xe2, 0x26, 0x51, 0x45, 0x8a, 0xa9, 0x3f, 0x32, 0xd2, 0xaf,
    0xa5, 0x21, 0x68, 0x1e, 0xac, 0xf7, 0xbe, 0x33, 0x83, 0xcd, 0x18, 0xca, 0xe3, 0x55, 0x06, 0x24,
    0xba, 0x14, 0xc6, 0x48, 0x37, 0x32, 0x83, 0xd8, 0x82, 0xa4, 0x50, 0xa0, 0x11, 0x34, 0x9e, 0x0c,
    0x5d, 0x43, 0x96, 0x5d, 0x43, 0x96, 0xda, 0xd5, 0xb0, 0x83, 0x33, 0x3b, 0x44, 0x39, 0xf4, 0x44,
    0x39, 0xf4, 0x11, 0xf4, 0x6f, 0x54, 0x89, 0x4b, 0x5e, 0xc8, 0xc8, 0xea, 0x54, 0xba, 0xa3, 0x3a,
    0xce, 0x64, 0xd5, 0x03, 0x03, 0x18, 0x72, 0xf2, 0x25, 0xf6, 0xef, 0x18, 0xc5, 0x3c, 0x2f, 0x6f,
    0x79, 0x91, 0x16, 0x19, 0x00, 0x93, 0x77, 0xd6, 0x5e, 0xc1, 0x54, 0x84, 0xbf, 0xb1, 0x7d, 0xd5,
    0x30, 0xab, 0xd4, 0x62, 0x5a, 0x8f, 0x18, 0x49, 0x2e, 0x44, 0x65, 0x6b, 0x04, 0x96, 0x17, 0x87,
    0xbc, 0x02, 0x51, 0x10, 0x5a, 0xf5, 0xac, 0xcf, 0x1d, 0x9f, 0xab, 0xd8, 0x10, 0x0e, 0xa3, 0xbb,
    0xd7, 0x6f, 0xb2,
};

static HRESULT (WINAPI *connect_apu)(void *, void *, void **);
static HRESULT (WINAPI *enqueue)(void *, void *, void *);
static HRESULT (WINAPI *dequeue)(void *, void *);
static HRESULT (WINAPI *disconnect_apu)(void *);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#pragma pack(push,1)
struct command
{
    UINT kind, stream, sequence, options;
    UINT64 context;
    union
    {
        struct { UINT channels, length; void *init; float pitch; UINT size; void *data; } activate;
        struct { float ramp, target; UINT first, count, size; BYTE *input; UINT capacity; BYTE *output; } process;
    };
};
struct result
{
    BYTE id[24];
    UINT state;
    UINT64 data, usec;
    HRESULT error;
    UINT frames, size;
    BYTE *output;
    float pitch;
    UINT length;
    BYTE *input;
};
#pragma pack(pop)

static struct result submit(void *session, struct command *cmd, UINT kind)
{
    struct result res;
    cmd->kind = kind;
    ++cmd->sequence;
    CHECK(enqueue(session, cmd, NULL) == S_OK);
    CHECK(dequeue(session, &res) == S_OK);
    CHECK(!memcmp(res.id, cmd, sizeof(res.id)));
    return res;
}

static void check_stream(UINT mode, UINT channels, UINT planar, float *reference)
{
    UINT config[] = {mode, 2, 4, 16384, mode == 1 ? 0 : 256, planar ? 4 : 0};
    void *session, *out[2];
    struct command cmd = {0};
    struct result res;
    BYTE *data, *dst;
    UINT i, c, frames = mode == 1 ? 451 : 256;
    float sample, energy = 0;

    CHECK(connect_apu(config, out, &session) == S_OK);
    data = out[0];
    dst = data + 2049;
    memcpy(data, tone, sizeof(tone));
    cmd.activate.channels = channels;
    cmd.activate.pitch = 1;
    CHECK(submit(session, &cmd, 1).error == S_OK);
    cmd.process.ramp = 0;
    cmd.process.target = 1;
    cmd.process.first = 17;
    cmd.process.count = 451;
    cmd.process.input = data;
    cmd.process.size = sizeof(tone);
    cmd.process.output = dst;
    cmd.process.capacity = 4096;
    memset(dst, 0xcd, 4096);
    res = submit(session, &cmd, 3);
    CHECK(res.error == S_OK && res.frames == frames && res.size == frames * channels * 4);
    CHECK(dst[res.size] == 0xcd);
    for (i = 0; i < frames; ++i)
        for (c = 0; c < channels; ++c)
        {
            memcpy(&sample, dst + (planar ? c * frames + i : i * channels + c) * 4, 4);
            CHECK(isfinite(sample));
            energy += sample * sample;
            if (mode == 1 && !planar) reference[i * channels + c] = sample;
            else CHECK(fabsf(sample - reference[i * channels + c]) < 0.00001f);
        }
    CHECK(submit(session, &cmd, 5).error == S_OK);
    memset(dst, 0, 4096);
    res = submit(session, &cmd, 3);
    CHECK(res.error == S_OK && res.frames == frames);
    for (i = 0; i < frames; ++i)
    {
        memcpy(&sample, dst + (planar ? i : i * channels) * 4, 4);
        CHECK(sample == reference[i * channels]);
    }
    if (mode == 2)
    {
        cmd.options = 2;
        cmd.process.input = NULL;
        cmd.process.size = 0;
        res = submit(session, &cmd, 3);
        CHECK(res.error == S_OK && res.frames == 194);
        /* The first chunk can be silent due to encoder lookahead. */
        for (i = 0; i < res.frames; ++i)
            for (c = 0; c < channels; ++c)
            {
                memcpy(&sample, dst + (planar ? c * 256 + i : i * channels + c) * 4, 4);
                CHECK(sample == reference[(i + 256) * channels + c]);
                energy += sample * sample;
            }
    }
    CHECK(energy > 0.01f);
    cmd.options = 0;
    cmd.process.input = data;
    cmd.process.size = 1;
    data[0] = 3;
    CHECK(submit(session, &cmd, 3).error == (HRESULT)0x8ac81008);
    CHECK(submit(session, &cmd, 2).error == S_OK);
    CHECK(disconnect_apu(session) == S_OK);
    printf("process=%u channels=%u planar=%u energy=%f\n", mode, channels, planar, energy);
}

int main(void)
{
    HMODULE dll = LoadLibraryA("xapu.dll");
    float reference[960];
    UINT channels;

    CHECK(dll);
    connect_apu = (void *)GetProcAddress(dll, "XApuConnect");
    disconnect_apu = (void *)GetProcAddress(dll, "XApuDisconnect");
    enqueue = (void *)GetProcAddress(dll, "XApuEnqueueCommand");
    dequeue = (void *)GetProcAddress(dll, "XApuDequeueResult");
    CHECK(connect_apu && disconnect_apu && enqueue && dequeue);
    for (channels = 1; channels <= 2; ++channels)
    {
        check_stream(1, channels, 0, reference);
        check_stream(2, channels, 0, reference);
        if (channels == 2)
        {
            check_stream(1, channels, 1, reference);
            check_stream(2, channels, 1, reference);
        }
    }
    return 0;
}
