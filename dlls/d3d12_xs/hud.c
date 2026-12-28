/*
 * Xbox Series X|S Direct3D 12 Runtime - Realtime Top-Right FPS & Shader Debugging Metrics HUD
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

#include "d3d12_xs_private.h"
#include <stdio.h>
#include <string.h>

/* Canvas geometry:
 *   scale=2 (sc_width >= 2400 && sc_height >= 1200): 768 x 576 (row pitch 3072, 256-byte aligned)
 *   scale=1 (smaller swapchains >= 404 x 308):       384 x 288 (row pitch 1536, 256-byte aligned)
 * Every upload slot is allocated at the scale=2 size once so window resizes never reallocate. */
#define XS_HUD_BASE_W      384u
#define XS_HUD_BASE_H      296u
#define XS_HUD_MAX_SCALE   2u
#define XS_HUD_MAX_W       (XS_HUD_BASE_W * XS_HUD_MAX_SCALE)
#define XS_HUD_MAX_H       (XS_HUD_BASE_H * XS_HUD_MAX_SCALE)
#define XS_HUD_HIST_LEN    120u

struct xs_hud_state
{
    struct xs_hud_frame last;
    bool                has_frame;
    double              hist_ms[XS_HUD_HIST_LEN];
    UINT32              hist_pos;
    UINT32              hist_count;
    LONG                prev_sh_xlat;
    LONG                delta_sh_xlat;
    ULONGLONG           last_frame_tick_ms;
};

struct xs_hud_canvas
{
    UINT32     *pixels;
    UINT32      w;
    UINT32      h;
    DXGI_FORMAT fmt;
};

bool xs_hud_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *opt = XS_GETENV("XS_HUD");
        on = !opt || strcmp(opt, "0");
    }
    return on != 0;
}

static UINT32 xs_hud_choose_scale(UINT32 sc_w, UINT32 sc_h)
{
    static int forced = -1;
    if (forced < 0)
    {
        const char *opt = XS_GETENV("XS_HUD_SCALE");
        if (opt && opt[0] == '1') forced = 1;
        else if (opt && opt[0] == '2') forced = 2;
        else forced = 0;
    }
    if (forced > 0) return (UINT32)forced;
    return (sc_w >= 2400u && sc_h >= 1200u) ? 2u : 1u;
}

/* Complete ASCII 0x20..0x7E 5x7 bitmap font (bit 4 = leftmost column, 7 rows). */
static const BYTE xs_hud_font[95][7] =
{
    /* 0x20 ' ' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x21 '!' */ {0x04,0x04,0x04,0x04,0x04,0x00,0x04},
    /* 0x22 '"' */ {0x0a,0x0a,0x0a,0x00,0x00,0x00,0x00},
    /* 0x23 '#' */ {0x0a,0x0a,0x1f,0x0a,0x1f,0x0a,0x0a},
    /* 0x24 '$' */ {0x04,0x0f,0x14,0x0e,0x05,0x1e,0x04},
    /* 0x25 '%' */ {0x18,0x19,0x02,0x04,0x08,0x13,0x03},
    /* 0x26 '&' */ {0x08,0x14,0x14,0x08,0x15,0x12,0x0d},
    /* 0x27 ''' */ {0x04,0x04,0x08,0x00,0x00,0x00,0x00},
    /* 0x28 '(' */ {0x02,0x04,0x08,0x08,0x08,0x04,0x02},
    /* 0x29 ')' */ {0x08,0x04,0x02,0x02,0x02,0x04,0x08},
    /* 0x2a '*' */ {0x00,0x04,0x15,0x0e,0x15,0x04,0x00},
    /* 0x2b '+' */ {0x00,0x04,0x04,0x1f,0x04,0x04,0x00},
    /* 0x2c ',' */ {0x00,0x00,0x00,0x00,0x04,0x04,0x08},
    /* 0x2d '-' */ {0x00,0x00,0x00,0x1f,0x00,0x00,0x00},
    /* 0x2e '.' */ {0x00,0x00,0x00,0x00,0x00,0x0c,0x0c},
    /* 0x2f '/' */ {0x01,0x01,0x02,0x04,0x08,0x10,0x10},
    /* 0x30 '0' */ {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e},
    /* 0x31 '1' */ {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
    /* 0x32 '2' */ {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f},
    /* 0x33 '3' */ {0x1f,0x02,0x04,0x02,0x01,0x11,0x0e},
    /* 0x34 '4' */ {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02},
    /* 0x35 '5' */ {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
    /* 0x36 '6' */ {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e},
    /* 0x37 '7' */ {0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
    /* 0x38 '8' */ {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e},
    /* 0x39 '9' */ {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c},
    /* 0x3a ':' */ {0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00},
    /* 0x3b ';' */ {0x00,0x04,0x04,0x00,0x04,0x04,0x08},
    /* 0x3c '<' */ {0x02,0x04,0x08,0x10,0x08,0x04,0x02},
    /* 0x3d '=' */ {0x00,0x00,0x1f,0x00,0x1f,0x00,0x00},
    /* 0x3e '>' */ {0x08,0x04,0x02,0x01,0x02,0x04,0x08},
    /* 0x3f '?' */ {0x0e,0x11,0x01,0x02,0x04,0x00,0x04},
    /* 0x40 '@' */ {0x0e,0x11,0x17,0x15,0x17,0x10,0x0e},
    /* 0x41 'A' */ {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11},
    /* 0x42 'B' */ {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
    /* 0x43 'C' */ {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e},
    /* 0x44 'D' */ {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c},
    /* 0x45 'E' */ {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f},
    /* 0x46 'F' */ {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
    /* 0x47 'G' */ {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f},
    /* 0x48 'H' */ {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
    /* 0x49 'I' */ {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e},
    /* 0x4a 'J' */ {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
    /* 0x4b 'K' */ {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
    /* 0x4c 'L' */ {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
    /* 0x4d 'M' */ {0x11,0x1b,0x15,0x15,0x11,0x11,0x11},
    /* 0x4e 'N' */ {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
    /* 0x4f 'O' */ {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e},
    /* 0x50 'P' */ {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
    /* 0x51 'Q' */ {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d},
    /* 0x52 'R' */ {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
    /* 0x53 'S' */ {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e},
    /* 0x54 'T' */ {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
    /* 0x55 'U' */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0e},
    /* 0x56 'V' */ {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
    /* 0x57 'W' */ {0x11,0x11,0x11,0x15,0x15,0x15,0x0a},
    /* 0x58 'X' */ {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
    /* 0x59 'Y' */ {0x11,0x11,0x11,0x0a,0x04,0x04,0x04},
    /* 0x5a 'Z' */ {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f},
    /* 0x5b '[' */ {0x0e,0x08,0x08,0x08,0x08,0x08,0x0e},
    /* 0x5c '\' */ {0x10,0x10,0x08,0x04,0x02,0x01,0x01},
    /* 0x5d ']' */ {0x0e,0x02,0x02,0x02,0x02,0x02,0x0e},
    /* 0x5e '^' */ {0x04,0x0a,0x11,0x00,0x00,0x00,0x00},
    /* 0x5f '_' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x1f},
    /* 0x60 '`' */ {0x08,0x04,0x02,0x00,0x00,0x00,0x00},
    /* 0x61 'a' */ {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f},
    /* 0x62 'b' */ {0x10,0x10,0x16,0x19,0x11,0x11,0x1e},
    /* 0x63 'c' */ {0x00,0x00,0x0e,0x10,0x10,0x11,0x0e},
    /* 0x64 'd' */ {0x01,0x01,0x0d,0x13,0x11,0x11,0x0f},
    /* 0x65 'e' */ {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e},
    /* 0x66 'f' */ {0x06,0x09,0x08,0x1c,0x08,0x08,0x08},
    /* 0x67 'g' */ {0x00,0x00,0x0f,0x11,0x0f,0x01,0x0e},
    /* 0x68 'h' */ {0x10,0x10,0x16,0x19,0x11,0x11,0x11},
    /* 0x69 'i' */ {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e},
    /* 0x6a 'j' */ {0x02,0x00,0x06,0x02,0x02,0x12,0x0c},
    /* 0x6b 'k' */ {0x10,0x10,0x12,0x14,0x18,0x14,0x12},
    /* 0x6c 'l' */ {0x0c,0x04,0x04,0x04,0x04,0x04,0x0e},
    /* 0x6d 'm' */ {0x00,0x00,0x1a,0x15,0x15,0x11,0x11},
    /* 0x6e 'n' */ {0x00,0x00,0x16,0x19,0x11,0x11,0x11},
    /* 0x6f 'o' */ {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e},
    /* 0x70 'p' */ {0x00,0x00,0x1e,0x11,0x1e,0x10,0x10},
    /* 0x71 'q' */ {0x00,0x00,0x0d,0x13,0x0f,0x01,0x01},
    /* 0x72 'r' */ {0x00,0x00,0x16,0x19,0x10,0x10,0x10},
    /* 0x73 's' */ {0x00,0x00,0x0e,0x10,0x0e,0x01,0x1e},
    /* 0x74 't' */ {0x08,0x08,0x1c,0x08,0x08,0x09,0x06},
    /* 0x75 'u' */ {0x00,0x00,0x11,0x11,0x11,0x13,0x0d},
    /* 0x76 'v' */ {0x00,0x00,0x11,0x11,0x11,0x0a,0x04},
    /* 0x77 'w' */ {0x00,0x00,0x11,0x11,0x15,0x15,0x0a},
    /* 0x78 'x' */ {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11},
    /* 0x79 'y' */ {0x00,0x00,0x11,0x11,0x0f,0x01,0x0e},
    /* 0x7a 'z' */ {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f},
    /* 0x7b '{' */ {0x02,0x04,0x04,0x08,0x04,0x04,0x02},
    /* 0x7c '|' */ {0x04,0x04,0x04,0x04,0x04,0x04,0x04},
    /* 0x7d '}' */ {0x08,0x04,0x04,0x02,0x04,0x04,0x08},
    /* 0x7e '~' */ {0x00,0x00,0x08,0x15,0x02,0x00,0x00},
};

static inline UINT32 hud_pack(DXGI_FORMAT fmt, BYTE r, BYTE g, BYTE b)
{
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
        return (UINT32)b | ((UINT32)g << 8) | ((UINT32)r << 16) | 0xff000000u;
    if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        UINT32 r10 = ((UINT32)r * 1023u + 127u) / 255u;
        UINT32 g10 = ((UINT32)g * 1023u + 127u) / 255u;
        UINT32 b10 = ((UINT32)b * 1023u + 127u) / 255u;
        return r10 | (g10 << 10) | (b10 << 20) | 0xc0000000u;
    }
    return (UINT32)r | ((UINT32)g << 8) | ((UINT32)b << 16) | 0xff000000u;
}

static void hud_fill_rect(const struct xs_hud_canvas *c, UINT32 x0, UINT32 y0, UINT32 rw, UINT32 rh, UINT32 px)
{
    UINT32 x, y, x1, y1;

    if (x0 >= c->w || y0 >= c->h || !rw || !rh) return;
    x1 = (x0 + rw > c->w) ? c->w : (x0 + rw);
    y1 = (y0 + rh > c->h) ? c->h : (y0 + rh);
    for (y = y0; y < y1; ++y)
    {
        UINT32 *row = c->pixels + y * c->w;
        for (x = x0; x < x1; ++x) row[x] = px;
    }
}

static void hud_hline_dotted(const struct xs_hud_canvas *c, UINT32 x0, UINT32 x1, UINT32 y, UINT32 step, UINT32 px)
{
    UINT32 x;
    if (y >= c->h || x0 >= c->w) return;
    if (x1 > c->w) x1 = c->w;
    if (!step) step = 1;
    for (x = x0; x < x1; x += step)
        c->pixels[y * c->w + x] = px;
}

static UINT32 hud_draw_text(const struct xs_hud_canvas *c, UINT32 x, UINT32 y, UINT32 scale, UINT32 px, const char *s)
{
    UINT32 adv;

    if (!scale) scale = 1;
    adv = 6u * scale;
    while (*s && x + 5u * scale <= c->w)
    {
        unsigned char ch = (unsigned char)*s++;
        if (ch >= 0x20 && ch <= 0x7e && ch != ' ')
        {
            const BYTE *glyph = xs_hud_font[ch - 0x20];
            UINT32 r, col, sy, sx;
            for (r = 0; r < 7u; ++r)
            {
                BYTE bits = glyph[r];
                UINT32 py0 = y + r * scale;
                if (!bits || py0 >= c->h) continue;
                for (col = 0; col < 5u; ++col)
                {
                    if (!(bits & (0x10u >> col))) continue;
                    for (sy = 0; sy < scale && py0 + sy < c->h; ++sy)
                    {
                        UINT32 *row = c->pixels + (py0 + sy) * c->w + x + col * scale;
                        for (sx = 0; sx < scale; ++sx) row[sx] = px;
                    }
                }
            }
        }
        x += adv;
    }
    return x;
}

/* Draw a section title with a subtle divider rule extending to the right edge of the panel. */
static UINT32 hud_draw_section(const struct xs_hud_canvas *c, UINT32 pad, UINT32 y, UINT32 scale,
        UINT32 col_title, UINT32 col_rule, const char *title)
{
    UINT32 nx = hud_draw_text(c, pad, y, scale, col_title, title);
    UINT32 rule_x = nx + 4u * scale;
    UINT32 rule_y = y + 3u * scale;
    if (rule_x < c->w - pad)
        hud_fill_rect(c, rule_x, rule_y, c->w - pad - rule_x, scale, col_rule);
    return y + 8u * scale;
}

/* Draw a label in muted gray followed by a value in the chosen highlight color, returning next x. */
static UINT32 hud_kv(const struct xs_hud_canvas *c, UINT32 x, UINT32 y, UINT32 scale,
        UINT32 col_k, UINT32 col_v, const char *k, const char *v)
{
    x = hud_draw_text(c, x, y, scale, col_k, k);
    x = hud_draw_text(c, x, y, scale, col_v, v);
    return x;
}

static UINT32 hud_fps_color(DXGI_FORMAT fmt, double fps)
{
    if (fps >= 48.0) return hud_pack(fmt, 64, 230, 120);   /* emerald */
    if (fps >= 28.0) return hud_pack(fmt, 165, 232, 72);   /* lime */
    if (fps >= 15.0) return hud_pack(fmt, 248, 198, 52);   /* amber */
    return hud_pack(fmt, 248, 82, 82);                     /* coral red */
}

static UINT32 hud_ms_color(DXGI_FORMAT fmt, double ms)
{
    if (ms <= 18.0) return hud_pack(fmt, 64, 230, 120);
    if (ms <= 35.0) return hud_pack(fmt, 165, 232, 72);
    if (ms <= 70.0) return hud_pack(fmt, 248, 198, 52);
    if (ms <= 130.0) return hud_pack(fmt, 248, 132, 48);
    return hud_pack(fmt, 248, 72, 72);
}

static UINT32 hud_warn_color(DXGI_FORMAT fmt, double ms, double warn_ms, double hot_ms)
{
    if (ms >= hot_ms)  return hud_pack(fmt, 248, 82, 82);
    if (ms >= warn_ms) return hud_pack(fmt, 248, 198, 52);
    return hud_pack(fmt, 238, 242, 248);
}

static void fmt_count(char *buf, size_t sz, LONG v)
{
    if (v >= 1000000 || v <= -1000000)
        snprintf(buf, sz, "%.1fM", (double)v / 1000000.0);
    else if (v >= 10000 || v <= -10000)
        snprintf(buf, sz, "%.1fK", (double)v / 1000.0);
    else
        snprintf(buf, sz, "%ld", (long)v);
}

void xs_hud_on_frame(struct xs_cmd_queue *q, const struct xs_hud_frame *frame)
{
    struct xs_hud_state *h;
    LONG cur_xlat;

    if (!q || !frame || !xs_hud_enabled()) return;
    cur_xlat = __atomic_load_n(&xs_shader_stat_translated, __ATOMIC_RELAXED);

    EnterCriticalSection(&q->sc_lock);
    if (!q->hud)
        q->hud = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*q->hud));
    h = q->hud;
    if (h)
    {
        h->last = *frame;
        h->has_frame = true;
        h->delta_sh_xlat = cur_xlat - h->prev_sh_xlat;
        if (h->delta_sh_xlat < 0) h->delta_sh_xlat = 0;
        h->prev_sh_xlat = cur_xlat;
        h->last_frame_tick_ms = GetTickCount64();
        if (frame->wall_ms > 0.0)
        {
            h->hist_ms[h->hist_pos] = frame->wall_ms;
            h->hist_pos = (h->hist_pos + 1u) % XS_HUD_HIST_LEN;
            if (h->hist_count < XS_HUD_HIST_LEN) h->hist_count++;
        }
    }
    LeaveCriticalSection(&q->sc_lock);
}

void xs_hud_destroy_locked(struct xs_cmd_queue *q)
{
    UINT i;
    if (!q) return;
    for (i = 0; i < ARRAY_SIZE(q->hud_buffers); ++i)
    {
        if (q->hud_buffers[i])
        {
            ID3D12Resource_Release(q->hud_buffers[i]);
            q->hud_buffers[i] = NULL;
            q->hud_data[i] = NULL;
        }
    }
    if (q->hud)
    {
        HeapFree(GetProcessHeap(), 0, q->hud);
        q->hud = NULL;
    }
}

static bool hud_ensure_buffer_locked(struct xs_cmd_queue *q, UINT bb_idx)
{
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {0};

    if (q->hud_buffers[bb_idx]) return q->hud_data[bb_idx] != NULL;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (UINT64)XS_HUD_MAX_W * 4u * XS_HUD_MAX_H;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ID3D12Device2_CreateCommittedResource(q->dev->host_dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&q->hud_buffers[bb_idx])))
        return false;
    if (FAILED(ID3D12Resource_Map(q->hud_buffers[bb_idx], 0, NULL, (void **)&q->hud_data[bb_idx])))
    {
        ID3D12Resource_Release(q->hud_buffers[bb_idx]);
        q->hud_buffers[bb_idx] = NULL;
        q->hud_data[bb_idx] = NULL;
        return false;
    }
    return true;
}

static void hud_draw_sparkline(const struct xs_hud_canvas *c, const struct xs_hud_state *h,
        UINT32 x0, UINT32 y0, UINT32 gw, UINT32 gh, UINT32 scale)
{
    UINT32 bg_box = hud_pack(c->fmt, 18, 22, 32);
    UINT32 border = hud_pack(c->fmt, 46, 56, 74);
    UINT32 ref_60 = hud_pack(c->fmt, 42, 92, 62);
    UINT32 ref_30 = hud_pack(c->fmt, 96, 86, 40);
    UINT32 ref_100 = hud_pack(c->fmt, 108, 48, 48);
    UINT32 col_lbl = hud_pack(c->fmt, 130, 145, 165);
    double peak = 0.0, ceil_ms = 66.7;
    UINT32 i, n = h ? h->hist_count : 0;
    char lbl[24];

    hud_fill_rect(c, x0, y0, gw, gh, bg_box);
    hud_fill_rect(c, x0, y0, gw, 1u, border);
    hud_fill_rect(c, x0, y0 + gh - 1u, gw, 1u, border);
    hud_fill_rect(c, x0, y0, 1u, gh, border);
    hud_fill_rect(c, x0 + gw - 1u, y0, 1u, gh, border);

    for (i = 0; i < n; ++i)
        if (h->hist_ms[i] > peak) peak = h->hist_ms[i];
    if (peak > 280.0) ceil_ms = peak * 1.05;
    else if (peak > 140.0) ceil_ms = 300.0;
    else if (peak > 62.0) ceil_ms = 150.0;
    else ceil_ms = 66.7;

    /* Reference threshold lines: 16.7ms (60fps), 33.3ms (30fps), 100ms (10fps) */
    if (16.7 < ceil_ms)
    {
        UINT32 ry = y0 + gh - 2u - (UINT32)((16.7 / ceil_ms) * (double)(gh - 3u));
        hud_hline_dotted(c, x0 + 2u, x0 + gw - 2u, ry, 4u, ref_60);
    }
    if (33.3 < ceil_ms)
    {
        UINT32 ry = y0 + gh - 2u - (UINT32)((33.3 / ceil_ms) * (double)(gh - 3u));
        hud_hline_dotted(c, x0 + 2u, x0 + gw - 2u, ry, 4u, ref_30);
    }
    if (100.0 < ceil_ms)
    {
        UINT32 ry = y0 + gh - 2u - (UINT32)((100.0 / ceil_ms) * (double)(gh - 3u));
        hud_hline_dotted(c, x0 + 2u, x0 + gw - 2u, ry, 4u, ref_100);
    }

    if (n > 0)
    {
        UINT32 inner_w = gw - 4u;
        UINT32 inner_h = gh - 4u;
        UINT32 bar_w = inner_w / XS_HUD_HIST_LEN;
        UINT32 start = (n < XS_HUD_HIST_LEN) ? 0u : h->hist_pos;
        if (!bar_w) bar_w = 1u;
        for (i = 0; i < n; ++i)
        {
            UINT32 idx = (start + i) % XS_HUD_HIST_LEN;
            double v = h->hist_ms[idx];
            double frac = v / ceil_ms;
            UINT32 bh, bx;
            if (frac > 1.0) frac = 1.0;
            bh = (UINT32)(frac * (double)inner_h + 0.5);
            if (bh < 1u) bh = 1u;
            bx = x0 + 2u + (XS_HUD_HIST_LEN - n + i) * bar_w;
            if (bx + bar_w > x0 + gw - 2u) break;
            hud_fill_rect(c, bx, y0 + gh - 2u - bh, bar_w > 1u ? bar_w - 1u : 1u, bh, hud_ms_color(c->fmt, v));
        }
    }

    snprintf(lbl, sizeof(lbl), "%.0fms", ceil_ms);
    hud_draw_text(c, x0 + 3u * scale, y0 + 2u * scale, scale, col_lbl, lbl);
}

static void hud_draw_phase_bar(const struct xs_hud_canvas *c, const struct xs_hud_frame *f,
        UINT32 x0, UINT32 y0, UINT32 bw, UINT32 bh, UINT32 scale)
{
    static const BYTE rgb[6][3] = {
        { 52, 206, 238}, /* UP:  uploads */
        {216, 108, 242}, /* STG: stage + stage_sync */
        { 86, 148, 250}, /* EXC: exec (non-upload) */
        { 76, 212, 122}, /* DRW: draw + close */
        {246,  76,  76}, /* PSO: pso_wait */
        {242, 200,  64}, /* PRS: present + fence_wait */
    };
    static const char *const tags[6] = { "UP", "STG", "EXC", "DRW", "PSO", "PRS" };
    double vals[6], sum = 0.0;
    UINT32 i, cx = x0, ly;
    UINT32 col_track = hud_pack(c->fmt, 24, 30, 42);
    UINT32 col_txt = hud_pack(c->fmt, 170, 180, 196);

    vals[0] = f->ft_ms[XS_FT_UPLOADS];
    vals[1] = f->ft_ms[XS_FT_STAGE] + f->ft_ms[XS_FT_STAGE_SYNC];
    vals[2] = f->ft_ms[XS_FT_EXEC] > f->ft_ms[XS_FT_UPLOADS]
            ? (f->ft_ms[XS_FT_EXEC] - f->ft_ms[XS_FT_UPLOADS]) : 0.0;
    vals[3] = f->ft_ms[XS_FT_DRAW] + f->ft_ms[XS_FT_CLOSE];
    vals[4] = f->ft_ms[XS_FT_PSO_WAIT];
    vals[5] = f->ft_ms[XS_FT_PRESENT] + f->ft_ms[XS_FT_FENCE_WAIT];
    for (i = 0; i < 6u; ++i)
        if (vals[i] > 0.0) sum += vals[i];

    hud_fill_rect(c, x0, y0, bw, bh, col_track);
    if (sum > 0.001)
    {
        for (i = 0; i < 6u; ++i)
        {
            UINT32 sw;
            if (vals[i] <= 0.0) continue;
            sw = (UINT32)((vals[i] / sum) * (double)bw + 0.5);
            if (sw < 1u) sw = 1u;
            if (cx + sw > x0 + bw) sw = (x0 + bw > cx) ? (x0 + bw - cx) : 0u;
            if (!sw) break;
            hud_fill_rect(c, cx, y0, sw, bh, hud_pack(c->fmt, rgb[i][0], rgb[i][1], rgb[i][2]));
            cx += sw;
        }
    }

    /* Compact inline legend directly beneath the phase bar */
    ly = y0 + bh + 2u * scale;
    cx = x0;
    for (i = 0; i < 6u; ++i)
    {
        char item[24];
        UINT32 sw = 4u * scale;
        hud_fill_rect(c, cx, ly + scale, sw, 5u * scale, hud_pack(c->fmt, rgb[i][0], rgb[i][1], rgb[i][2]));
        cx += sw + 2u * scale;
        snprintf(item, sizeof(item), "%s:%2.0f%% ", tags[i], sum > 0.001 ? (vals[i] * 100.0 / sum) : 0.0);
        cx = hud_draw_text(c, cx, ly, scale, col_txt, item);
    }
}

/* Records the top-right HUD CopyTextureRegion into bb (which must be in COPY_DEST state).
 * Called with q->sc_lock held, after begin_present_copy_locked waited for bb_idx's fence. */
void xs_hud_record_locked(struct xs_cmd_queue *q, UINT bb_idx, ID3D12Resource *bb,
        DXGI_FORMAT sc_fmt, bool keepalive)
{
    struct xs_hud_canvas c;
    struct xs_hud_frame f;
    struct xs_device *dev;
    struct xs_hud_state *h;
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    D3D12_BOX box;
    UINT32 scale, w, h_px, margin, pad, row_h, y, x, dst_x, dst_y;
    UINT32 col_bg, col_bdr, col_sec, col_rule, col_k, col_v, col_good, col_warn, col_bad, col_cyan;
    double roll_fps = 0.0, avg_ms = 0.0, p99_ms = 0.0, inst_ms = 0.0, bw_mibs = 0.0;
    LONG pso_done = 0, pso_enq = 0, sh_mem, sh_dsk, sh_xlat, sh_fail, sh_gap, sh_dxlat = 0;
    LONG pso_drops, pso_lout, in3d, still_held, raw_cnt, raw_dirty, ret_cnt, gpuc;
    UINT64 vram_mib, rawp_mib, rawh_v_mib, rawh_s_mib, tr_head_mib, tr_sz_mib, spv_mib;
    const volatile LONG *done_a, *enq_a;
    char buf[96], tmp[32], tmp2[32];
    UINT32 i;

    if (!q || !q->dev || !bb) return;
    if (sc_fmt != DXGI_FORMAT_R8G8B8A8_UNORM && sc_fmt != DXGI_FORMAT_B8G8R8A8_UNORM
            && sc_fmt != DXGI_FORMAT_R10G10B10A2_UNORM)
        return;

    scale = xs_hud_choose_scale(q->sc_width, q->sc_height);
    w = XS_HUD_BASE_W * scale;
    h_px = XS_HUD_BASE_H * scale;
    margin = (scale >= 2u) ? 16u : 10u;
    if (q->sc_width < w + margin * 2u || q->sc_height < h_px + margin * 2u)
    {
        if (scale > 1u)
        {
            scale = 1u;
            w = XS_HUD_BASE_W;
            h_px = XS_HUD_BASE_H;
            margin = 10u;
        }
        if (q->sc_width < w + margin * 2u || q->sc_height < h_px + margin * 2u)
            return;
    }
    if (!hud_ensure_buffer_locked(q, bb_idx)) return;

    dev = q->dev;
    h = q->hud;
    if (h && h->has_frame)
    {
        f = h->last;
        sh_dxlat = h->delta_sh_xlat;
    }
    else
    {
        memset(&f, 0, sizeof(f));
        f.frame_num = q->present_count;
    }

    /* Rolling FPS (last ~250 ms window), mean ms, and P99 worst ms across history */
    if (h && h->hist_count > 0)
    {
        double win_ms = 0.0, total_ms = 0.0, worst1 = 0.0, worst2 = 0.0;
        UINT32 win_n = 0;
        for (i = 0; i < h->hist_count; ++i)
        {
            UINT32 idx = (h->hist_pos + XS_HUD_HIST_LEN - 1u - i) % XS_HUD_HIST_LEN;
            double v = h->hist_ms[idx];
            total_ms += v;
            if (v >= worst1) { worst2 = worst1; worst1 = v; }
            else if (v > worst2) { worst2 = v; }
            if (win_n < 30u && (win_n == 0u || win_ms < 250.0))
            {
                win_ms += v;
                win_n++;
            }
        }
        inst_ms = f.wall_ms;
        avg_ms = total_ms / (double)h->hist_count;
        p99_ms = (h->hist_count >= 50u) ? worst2 : worst1;
        if (win_ms > 0.01) roll_fps = (double)win_n * 1000.0 / win_ms;
    }
    if (f.wall_ms > 0.1)
        bw_mibs = ((double)(f.upload_bytes + f.upload_tex_bytes) / 1048576.0) / (f.wall_ms / 1000.0);

    /* Live atomic / volatile device counters (lock-free) */
    done_a = dev->precompile_done;
    enq_a = dev->precompile_enq;
    for (i = 0; i < 6u; ++i) { pso_done += done_a[i]; pso_enq += enq_a[i]; }
    sh_mem  = __atomic_load_n(&xs_shader_stat_mem_hits,   __ATOMIC_RELAXED);
    sh_dsk  = __atomic_load_n(&xs_shader_stat_disk_hits,  __ATOMIC_RELAXED);
    sh_xlat = __atomic_load_n(&xs_shader_stat_translated, __ATOMIC_RELAXED);
    sh_fail = __atomic_load_n(&xs_shader_stat_failed,     __ATOMIC_RELAXED);
    sh_gap  = __atomic_load_n(&xs_shader_stat_unhandled,  __ATOMIC_RELAXED);
    spv_mib = (UINT64)__atomic_load_n(&xs_shader_stat_spv_bytes, __ATOMIC_RELAXED) >> 20;
    pso_drops  = q->overlay_drops;
    pso_lout   = __atomic_load_n(&dev->last_frame_left_out, __ATOMIC_RELAXED);
    in3d       = __atomic_load_n(&dev->in_3d_world,         __ATOMIC_RELAXED);
    still_held = __atomic_load_n(&dev->sched_held,          __ATOMIC_RELAXED);
    raw_cnt    = (LONG)dev->raw_placed_count;
    raw_dirty  = (LONG)__atomic_load_n(&dev->raw_dirty_count, __ATOMIC_RELAXED);
    ret_cnt    = (LONG)dev->retired_count;
    gpuc       = __atomic_load_n(&dev->stage_gpu_copy_pending, __ATOMIC_RELAXED);
    vram_mib   = (UINT64)(dev->vram_placed_bytes > 0 ? dev->vram_placed_bytes : 0) >> 20;
    rawp_mib   = dev->local_raw_pool_bytes >> 20;
    rawh_v_mib = dev->raw_host_bytes[0] >> 20;
    rawh_s_mib = dev->raw_host_bytes[1] >> 20;
    tr_head_mib = dev->transient_head >> 20;
    tr_sz_mib   = dev->transient_size >> 20;

    /* Palette */
    c.pixels = (UINT32 *)q->hud_data[bb_idx];
    c.w = w;
    c.h = h_px;
    c.fmt = sc_fmt;
    col_bg   = hud_pack(sc_fmt,  11,  14,  21);
    col_bdr  = hud_pack(sc_fmt,  52,  66,  90);
    col_sec  = hud_pack(sc_fmt, 102, 198, 250);
    col_rule = hud_pack(sc_fmt,  36,  48,  68);
    col_k    = hud_pack(sc_fmt, 150, 162, 180);
    col_v    = hud_pack(sc_fmt, 238, 242, 248);
    col_good = hud_pack(sc_fmt,  68, 228, 122);
    col_warn = hud_pack(sc_fmt, 248, 198,  52);
    col_bad  = hud_pack(sc_fmt, 248,  80,  80);
    col_cyan = hud_pack(sc_fmt,  72, 214, 242);

    /* Background + crisp 1*scale frame border */
    hud_fill_rect(&c, 0, 0, w, h_px, col_bg);
    hud_fill_rect(&c, 0, 0, w, scale, col_bdr);
    hud_fill_rect(&c, 0, h_px - scale, w, scale, col_bdr);
    hud_fill_rect(&c, 0, 0, scale, h_px, col_bdr);
    hud_fill_rect(&c, w - scale, 0, scale, h_px, col_bdr);

    pad = 8u * scale;
    row_h = 9u * scale;
    y = pad;

    /* ---- HEADER: Large FPS / Stall indicator + Avg/P99 + Frame/Res/State ---- */
    if (keepalive)
    {
        double stall_s = (h && h->last_frame_tick_ms)
                ? (double)(GetTickCount64() - h->last_frame_tick_ms) / 1000.0 : 0.0;
        snprintf(buf, sizeof(buf), "WAIT %4.1fs", stall_s);
        hud_draw_text(&c, pad, y + scale, scale + 1u, col_bad, buf);
    }
    else
    {
        UINT32 fg_mult = xs_dlssg_get_hud_mult(dev);
        if (fg_mult > 1u)
        {
            double disp_fps = roll_fps * (double)fg_mult;
            snprintf(buf, sizeof(buf), "%5.1f FPS", disp_fps);
            x = hud_draw_text(&c, pad, y + scale, scale + 1u, hud_fps_color(sc_fmt, disp_fps), buf);
            snprintf(buf, sizeof(buf), " FG%ux(%.1f)", fg_mult, roll_fps);
            hud_draw_text(&c, x, y + 4u * scale, scale, col_cyan, buf);
        }
        else
        {
            snprintf(buf, sizeof(buf), "%5.1f FPS", roll_fps);
            x = hud_draw_text(&c, pad, y + scale, scale + 1u, hud_fps_color(sc_fmt, roll_fps), buf);
            snprintf(buf, sizeof(buf), " %5.1fms", inst_ms);
            hud_draw_text(&c, x, y + 4u * scale, scale, hud_ms_color(sc_fmt, inst_ms), buf);
        }
    }
    /* Right column of header: 2 stacked lines */
    {
        UINT32 rx = pad + 184u * scale;
        snprintf(buf, sizeof(buf), "AVG%5.1f P99%5.1f F#%I64u", avg_ms, p99_ms,
                (unsigned long long)(f.frame_num ? f.frame_num : q->present_count));
        hud_draw_text(&c, rx, y, scale, col_v, buf);
        if (q->capture_notice && GetTickCount64() < q->capture_notice_until)
            snprintf(buf, sizeof(buf), "F7 %s", q->capture_notice);
        else
            snprintf(buf, sizeof(buf), "%ux%u [%s]", q->sc_width, q->sc_height,
                    keepalive ? "PSO-WAIT" : (in3d >= 2 ? "3D" : (in3d == 1 ? "WORLD" : "LOAD")));
        x = hud_draw_text(&c, rx, y + row_h, scale,
                keepalive ? col_bad : (in3d >= 2 ? col_good : col_warn), buf);
        if (f.gpu_prof_active)
        {
            snprintf(buf, sizeof(buf), " GPU %.1fms", f.gpu_busy_ms);
            hud_draw_text(&c, x, y + row_h, scale, col_cyan, buf);
        }
    }
    y += 20u * scale;

    /* ---- GRAPHS: Frame-time sparkline + Phase budget stacked bar ---- */
    hud_draw_sparkline(&c, h, pad, y, w - pad * 2u, 24u * scale, scale);
    y += 27u * scale;
    hud_draw_phase_bar(&c, &f, pad, y, w - pad * 2u, 5u * scale, scale);
    y += 20u * scale;

    /* ---- SECTION 1: TIMING (ms) ---- */
    y = hud_draw_section(&c, pad, y, scale, col_sec, col_rule, "TIMING (ms)");
    {
        double lck_ms = f.ft_ms[XS_FT_DEVLOCK_WAIT] + f.ft_ms[XS_FT_UP_LOCK];
        /* Row 1: EXEC, CLOSE, DRAW, PRESENT */
        x = pad;
        snprintf(buf, sizeof(buf), "%5.1f(%ld) ", f.ft_ms[XS_FT_EXEC], (long)f.ft_calls[XS_FT_EXEC]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_EXEC], 25.0, 60.0), "EXEC ", buf);
        snprintf(buf, sizeof(buf), "%4.1f(%ld) ", f.ft_ms[XS_FT_CLOSE], (long)f.ft_calls[XS_FT_CLOSE]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "CLS ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_DRAW]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_DRAW], 20.0, 50.0), "DRW ", buf);
        snprintf(buf, sizeof(buf), "%4.1f", f.ft_ms[XS_FT_PRESENT]);
        hud_kv(&c, x, y, scale, col_k, col_v, "PRES ", buf);
        y += row_h;

        /* Row 2: SWAP, PUMP, FENCE, LOCK, TRANSIENT_WAIT */
        x = pad;
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_PRESENT_SWAP]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "SWAP ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_PRESENT_PUMP]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "PUMP ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_FENCE_WAIT]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_FENCE_WAIT], 5.0, 20.0), "FNC ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", lck_ms);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, lck_ms, 2.0, 10.0), "LCK ", buf);
        snprintf(buf, sizeof(buf), "%4.1f", f.ft_ms[XS_FT_TRANSIENT_WAIT]);
        hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_TRANSIENT_WAIT], 1.0, 5.0), "TRW ", buf);
        y += row_h;

        /* Row 3: PSO compile/host + sweep + GPU/sync */
        x = pad;
        snprintf(buf, sizeof(buf), "%5.1f(%ld) ", f.ft_ms[XS_FT_PSO_COMPILE], (long)f.ft_calls[XS_FT_PSO_COMPILE]);
        x = hud_kv(&c, x, y, scale, col_k, f.ft_calls[XS_FT_PSO_COMPILE] ? col_warn : col_v, "PCOMP ", buf);
        snprintf(buf, sizeof(buf), "%5.1f ", f.ft_ms[XS_FT_PSO_HOST]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "HOST ", buf);
        if (f.gpu_prof_active)
        {
            snprintf(buf, sizeof(buf), "%4.1f(%ld/%ld)", f.gpu_busy_ms, (long)f.gpu_subs, (long)f.gpu_pending);
            hud_kv(&c, x, y, scale, col_k, col_cyan, "GPU ", buf);
        }
        else
        {
            snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_SWEEP]);
            x = hud_kv(&c, x, y, scale, col_k, col_v, "SWP ", buf);
            snprintf(buf, sizeof(buf), "%4.1f", f.ft_ms[XS_FT_SYNC_WAIT]);
            hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_SYNC_WAIT], 1.0, 5.0), "SYN ", buf);
        }
        y += row_h + 3u * scale;
    }

    /* ---- SECTION 2: EXECUTION ---- */
    y = hud_draw_section(&c, pad, y, scale, col_sec, col_rule, "EXECUTION");
    {
        /* Row 1: Draws, Meshes, Dispatches, Indirects, Copies */
        x = pad;
        fmt_count(tmp, sizeof(tmp), f.draws);
        snprintf(buf, sizeof(buf), "%-5s ", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "DRW ", buf);
        fmt_count(tmp, sizeof(tmp), f.meshes);
        snprintf(buf, sizeof(buf), "%-5s ", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "MSH ", buf);
        fmt_count(tmp, sizeof(tmp), f.dispatches);
        snprintf(buf, sizeof(buf), "%-5s ", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "CMP ", buf);
        fmt_count(tmp, sizeof(tmp), f.indirects);
        snprintf(buf, sizeof(buf), "%-5s ", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "IND ", buf);
        fmt_count(tmp, sizeof(tmp), f.copies);
        hud_kv(&c, x, y, scale, col_k, col_v, "CPY ", tmp);
        y += row_h;

        /* Row 2: Indirect clamps + clamp windows + PSO binds */
        x = pad;
        snprintf(buf, sizeof(buf), "%ld/%ld/%ld/%ld ", (long)f.ei_clamped[0], (long)f.ei_clamped[1],
                (long)f.ei_clamped[2], (long)f.ei_clamped[3]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "CLMP ", buf);
        fmt_count(tmp, sizeof(tmp), f.ei_windowed);
        snprintf(buf, sizeof(buf), "%-5s ", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "WIN ", buf);
        fmt_count(tmp, sizeof(tmp), f.pso_binds);
        hud_kv(&c, x, y, scale, col_k, col_v, "PSO ", tmp);
        y += row_h;

        /* Row 3: Queue submits by type + CLs + Barriers + Root skips */
        x = pad;
        snprintf(buf, sizeof(buf), "D%ld/C%ld/X%ld(%ld) ", (long)f.q_submits[0], (long)f.q_submits[2],
                (long)f.q_submits[3], (long)f.q_cls);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "SUB ", buf);
        fmt_count(tmp, sizeof(tmp), f.barriers);
        snprintf(buf, sizeof(buf), "%-5s ", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "BAR ", buf);
        fmt_count(tmp, sizeof(tmp), f.ft_calls[XS_FT_GFX_ROOT_SKIP]);
        hud_kv(&c, x, y, scale, col_k, col_v, "RSK ", tmp);
        y += row_h;

        /* Row 4: Scheduler waits, cuts, held, still held, signals */
        x = pad;
        snprintf(buf, sizeof(buf), "%-4ld ", (long)f.ws_waits);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "WAIT ", buf);
        snprintf(buf, sizeof(buf), "%-4ld ", (long)f.ws_cuts);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "CUT ", buf);
        snprintf(buf, sizeof(buf), "%-4ld ", (long)f.ws_held);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "HLD ", buf);
        snprintf(buf, sizeof(buf), "%-3ld ", (long)still_held);
        x = hud_kv(&c, x, y, scale, col_k, still_held > 0 ? col_bad : col_good, "STILL ", buf);
        snprintf(buf, sizeof(buf), "%ld", (long)f.ws_signals_held);
        hud_kv(&c, x, y, scale, col_k, col_v, "SIG ", buf);
        y += row_h + 3u * scale;
    }

    /* ---- SECTION 3: SHADERS & PSO ---- */
    y = hud_draw_section(&c, pad, y, scale, col_sec, col_rule, "SHADERS & PSO");
    {
        /* Row 1: Shader cache hits (mem/disk), fresh translations (+delta), failures, opcode gaps, SPV MiB */
        x = pad;
        fmt_count(tmp, sizeof(tmp), sh_mem);
        snprintf(buf, sizeof(buf), "%s/", tmp);
        x = hud_kv(&c, x, y, scale, col_k, col_good, "HIT ", buf);
        fmt_count(tmp, sizeof(tmp), sh_dsk);
        snprintf(buf, sizeof(buf), "%s ", tmp);
        x = hud_draw_text(&c, x, y, scale, col_cyan, buf);
        fmt_count(tmp, sizeof(tmp), sh_xlat);
        snprintf(buf, sizeof(buf), "%s(+%ld) ", tmp, (long)sh_dxlat);
        x = hud_kv(&c, x, y, scale, col_k, sh_dxlat > 0 ? col_warn : col_v, "XL ", buf);
        snprintf(buf, sizeof(buf), "%ld ", (long)sh_fail);
        x = hud_kv(&c, x, y, scale, col_k, sh_fail > 0 ? col_bad : col_v, "FL ", buf);
        snprintf(buf, sizeof(buf), "%ld ", (long)sh_gap);
        x = hud_kv(&c, x, y, scale, col_k, sh_gap > 0 ? col_warn : col_v, "GP ", buf);
        snprintf(buf, sizeof(buf), "%I64uM", (unsigned long long)spv_mib);
        hud_kv(&c, x, y, scale, col_k, col_v, "SPV ", buf);
        y += row_h;

        /* Row 2: PSO ring readiness (Total, Screen, World, Heavy, Giant) */
        x = pad;
        snprintf(buf, sizeof(buf), "%ld/%ld ", (long)pso_done, (long)pso_enq);
        x = hud_kv(&c, x, y, scale, col_k, pso_enq > pso_done ? col_warn : col_good, "RDY ", buf);
        snprintf(buf, sizeof(buf), "S:%ld/%ld W:%ld/%ld H:%ld/%ld G:%ld/%ld",
                (long)done_a[0], (long)enq_a[0], (long)done_a[1], (long)enq_a[1],
                (long)done_a[4], (long)enq_a[4], (long)done_a[5], (long)enq_a[5]);
        hud_draw_text(&c, x, y, scale, col_v, buf);
        y += row_h;

        /* Row 3: Precompile ring, PSO wait ms, per-frame drops, left-out passes */
        x = pad;
        snprintf(buf, sizeof(buf), "%ld/%ld ", (long)(done_a[2] + done_a[3]), (long)(enq_a[2] + enq_a[3]));
        x = hud_kv(&c, x, y, scale, col_k, col_v, "PRE ", buf);
        snprintf(buf, sizeof(buf), "%5.1fms ", f.ft_ms[XS_FT_PSO_WAIT]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_PSO_WAIT], 1.0, 10.0), "WAIT ", buf);
        snprintf(buf, sizeof(buf), "%-4ld ", (long)pso_drops);
        x = hud_kv(&c, x, y, scale, col_k, pso_drops > 0 ? col_bad : col_good, "DROP ", buf);
        snprintf(buf, sizeof(buf), "%ld", (long)pso_lout);
        hud_kv(&c, x, y, scale, col_k, pso_lout > 0 ? col_warn : col_v, "LO ", buf);
        y += row_h + 3u * scale;
    }

    /* ---- SECTION 4: UPLOADS ---- */
    y = hud_draw_section(&c, pad, y, scale, col_sec, col_rule, "UPLOADS");
    {
        /* Row 1: Total, Write-Watch, Full-Scan, Textures, GPU Detile */
        x = pad;
        snprintf(buf, sizeof(buf), "%5.1f ", f.ft_ms[XS_FT_UPLOADS]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_UPLOADS], 15.0, 40.0), "TOT ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_UP_WW]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_UP_WW], 10.0, 25.0), "WW ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_UP_FULLSCAN]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_UP_FULLSCAN], 8.0, 20.0), "SCN ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_UP_TEX]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "TEX ", buf);
        snprintf(buf, sizeof(buf), "%4.1f", f.ft_ms[XS_FT_UP_TEX_GPU]);
        hud_kv(&c, x, y, scale, col_k, col_cyan, "DTL ", buf);
        y += row_h;

        /* Row 2: Collect, Heaps, UpLock, Raw textures & dirty count */
        x = pad;
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_UP_COLLECT]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "COL ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_UP_HEAPS]);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "HP ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_UP_LOCK]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_UP_LOCK], 1.0, 5.0), "ULK ", buf);
        fmt_count(tmp, sizeof(tmp), raw_cnt);
        snprintf(buf, sizeof(buf), "%s(D:%ld)", tmp, (long)raw_dirty);
        hud_kv(&c, x, y, scale, col_k, raw_dirty > 32 ? col_warn : col_v, "RAW ", buf);
        y += row_h;

        /* Row 3: Buffer MiB, Texture MiB, Upload Bandwidth, Sweep Scan */
        x = pad;
        snprintf(buf, sizeof(buf), "%5.1fM ", (double)f.upload_bytes / 1048576.0);
        x = hud_kv(&c, x, y, scale, col_k, col_cyan, "BUF ", buf);
        snprintf(buf, sizeof(buf), "%4.1fM ", (double)f.upload_tex_bytes / 1048576.0);
        x = hud_kv(&c, x, y, scale, col_k, col_cyan, "TEX ", buf);
        snprintf(buf, sizeof(buf), "%6.1fM/s ", bw_mibs);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "BW ", buf);
        snprintf(buf, sizeof(buf), "%4.1f", f.ft_ms[XS_FT_SWEEP_SCAN]);
        hud_kv(&c, x, y, scale, col_k, col_v, "SSC ", buf);
        y += row_h + 3u * scale;
    }

    /* ---- SECTION 5: STAGING & MEMORY ---- */
    y = hud_draw_section(&c, pad, y, scale, col_sec, col_rule, "STAGING & MEMORY");
    {
        /* Row 1: Stage time, Sync time, Mirror Memo/Shared/New */
        x = pad;
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_STAGE]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_STAGE], 5.0, 15.0), "STG ", buf);
        snprintf(buf, sizeof(buf), "%4.1f ", f.ft_ms[XS_FT_STAGE_SYNC]);
        x = hud_kv(&c, x, y, scale, col_k, hud_warn_color(sc_fmt, f.ft_ms[XS_FT_STAGE_SYNC], 5.0, 15.0), "SNC ", buf);
        fmt_count(tmp, sizeof(tmp), f.stage_n_memo);
        fmt_count(tmp2, sizeof(tmp2), f.stage_n_shared);
        snprintf(buf, sizeof(buf), "%s/%s/%ld", tmp, tmp2, (long)f.stage_n_new);
        hud_kv(&c, x, y, scale, col_k, col_v, "M/S/N ", buf);
        y += row_h;

        /* Row 2: Mirror Same/Copy (MiB), Snapshot Refresh, Pending GPU copies */
        x = pad;
        fmt_count(tmp, sizeof(tmp), f.stage_n_same);
        fmt_count(tmp2, sizeof(tmp2), f.stage_n_copy);
        snprintf(buf, sizeof(buf), "%s/%s(%.1fM) ", tmp, tmp2, (double)f.stage_copy_bytes / 1048576.0);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "SC ", buf);
        snprintf(buf, sizeof(buf), "%-4ld ", (long)f.stage_n_refresh);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "RFS ", buf);
        snprintf(buf, sizeof(buf), "%ld", (long)gpuc);
        hud_kv(&c, x, y, scale, col_k, gpuc > 0 ? col_warn : col_v, "GPUC ", buf);
        y += row_h;

        /* Row 3: Table resync/changed, Descriptor evictions, Stage faults/stale/recycle */
        x = pad;
        snprintf(buf, sizeof(buf), "%ld/%ld ", (long)f.tbl_n_resync, (long)f.tbl_n_changed);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "TBL ", buf);
        snprintf(buf, sizeof(buf), "%ld/%ld ", (long)f.desc_evictions, (long)f.desc_evictions_old);
        x = hud_kv(&c, x, y, scale, col_k, f.desc_evictions > 0 ? col_warn : col_v, "EV ", buf);
        snprintf(buf, sizeof(buf), "%ld ", (long)f.stage_n_stale);
        x = hud_kv(&c, x, y, scale, col_k, f.stage_n_stale > 0 ? col_bad : col_v, "ST ", buf);
        snprintf(buf, sizeof(buf), "%ld ", (long)f.stage_n_recycle);
        x = hud_kv(&c, x, y, scale, col_k, f.stage_n_recycle > 0 ? col_warn : col_v, "RC ", buf);
        snprintf(buf, sizeof(buf), "%ld ", (long)f.stage_n_pending);
        x = hud_kv(&c, x, y, scale, col_k, f.stage_n_pending > 0 ? col_warn : col_v, "PR ", buf);
        snprintf(buf, sizeof(buf), "%ld", (long)f.stage_n_fault);
        hud_kv(&c, x, y, scale, col_k, f.stage_n_fault > 0 ? col_bad : col_v, "FL ", buf);
        y += row_h;

        /* Row 4: VRAM placed, Raw pool VRAM, Raw host (VRAM/Sys), Transient ring, Retired */
        x = pad;
        snprintf(buf, sizeof(buf), "%I64uM ", (unsigned long long)vram_mib);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "V ", buf);
        snprintf(buf, sizeof(buf), "%I64uM ", (unsigned long long)rawp_mib);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "RP ", buf);
        snprintf(buf, sizeof(buf), "%I64u/%I64uM ", (unsigned long long)rawh_v_mib, (unsigned long long)rawh_s_mib);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "RH ", buf);
        snprintf(buf, sizeof(buf), "%I64u/%I64uM ", (unsigned long long)tr_head_mib, (unsigned long long)tr_sz_mib);
        x = hud_kv(&c, x, y, scale, col_k, col_v, "TR ", buf);
        snprintf(buf, sizeof(buf), "%ld", (long)ret_cnt);
        hud_kv(&c, x, y, scale, col_k, ret_cnt > 128 ? col_warn : col_v, "RT ", buf);
    }

    dst_x = q->sc_width - margin - w;
    dst_y = margin;
    box.left = 0;
    box.top = 0;
    box.front = 0;
    box.right = w;
    box.bottom = h_px;
    box.back = 1;

    dst.pResource = bb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = q->hud_buffers[bb_idx];
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = sc_fmt;
    src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h_px;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = w * 4u;
    ID3D12GraphicsCommandList_CopyTextureRegion(q->present_cl, &dst, dst_x, dst_y, 0, &src, &box);
}
