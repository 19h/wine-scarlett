/* XAPU host codec interface. SPDX-License-Identifier: LGPL-2.1-or-later */
#include "wine/unixlib.h"

#define XAPU_MAX_OPUS_FRAMES 5760u

enum xapu_call { opus_init, opus_decode };

struct opus_init_params
{
    UINT64 decoder;
    UINT channels, size;
};

struct opus_decode_params
{
    UINT64 decoder, input, output;
    UINT length, frames;
};
