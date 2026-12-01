/*
 * Xbox Series X|S Scarlett Shader Cache & Compilation Entrypoint
 * In-memory hash table + persistent %LOCALAPPDATA%\WineGameOS\ShaderCache\<hash>.spv disk cache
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

#include "shader_private.h"
#include <stdio.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

#define SHADER_CACHE_VERSION 0x5853430eu /* "XSC\x0e" */
#define MEM_CACHE_BUCKETS    1024u

struct mem_cache_entry
{
    UINT64                  h0;
    UINT64                  h1;
    void                   *spv;
    SIZE_T                  size;
    struct mem_cache_entry *next;
};

static CRITICAL_SECTION       g_cache_lock;
static LONG                   g_cache_init;
static struct mem_cache_entry *g_buckets[MEM_CACHE_BUCKETS];
static WCHAR                  g_cache_dir[MAX_PATH];
static bool                   g_cache_dir_ready;

static void ensure_cache_init(void)
{
    if (InterlockedCompareExchange(&g_cache_init, 1, 0) == 0)
    {
        WCHAR base[MAX_PATH];
        InitializeCriticalSection(&g_cache_lock);
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, ARRAY_SIZE(base) - 32))
        {
            WCHAR parent[MAX_PATH];
            swprintf(parent, ARRAY_SIZE(parent), L"%ls\\WineGameOS", base);
            CreateDirectoryW(parent, NULL);
            swprintf(g_cache_dir, ARRAY_SIZE(g_cache_dir), L"%ls\\ShaderCache", parent);
            if (CreateDirectoryW(g_cache_dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS)
                g_cache_dir_ready = true;
        }
        InterlockedExchange(&g_cache_init, 2);
    }
    else
    {
        while (InterlockedCompareExchange(&g_cache_init, 2, 2) != 2)
            SwitchToThread();
    }
}

/* Dual-seed 128-bit FNV-1a content hash */
static void compute_shader_key(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, UINT64 *h0_out, UINT64 *h1_out)
{
    const BYTE *b = (const BYTE *)bytecode;
    UINT64 h0 = 14695981039346656037ull ^ ((UINT64)SHADER_CACHE_VERSION << 32) ^ (UINT64)stage;
    UINT64 h1 = 0x9e3779b97f4a7c15ull ^ (rs ? rs->blob_hash : 0ull) ^ (UINT64)size;
    SIZE_T i;

    if (a8_rt_mask)
    {
        h0 ^= ((UINT64)a8_rt_mask << 48) ^ 0xa8a8a8a8ull;
        h1 ^= ((UINT64)a8_rt_mask * 0xbf58476d1ce4e5b9ull);
    }

    for (i = 0; i < size; ++i)
    {
        h0 ^= b[i];
        h0 *= 1099511628211ull;
        h1 ^= (UINT64)b[i] + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2);
    }
    *h0_out = h0;
    *h1_out = h1;
}

static bool cache_mem_lookup(UINT64 h0, UINT64 h1, void **out_buf, SIZE_T *out_size)
{
    struct mem_cache_entry *e;
    UINT32 bidx = (UINT32)(h0 & (MEM_CACHE_BUCKETS - 1u));
    EnterCriticalSection(&g_cache_lock);
    for (e = g_buckets[bidx]; e; e = e->next)
    {
        if (e->h0 == h0 && e->h1 == h1)
        {
            void *copy = HeapAlloc(GetProcessHeap(), 0, e->size);
            if (copy)
            {
                memcpy(copy, e->spv, e->size);
                *out_buf = copy;
                *out_size = e->size;
                LeaveCriticalSection(&g_cache_lock);
                return true;
            }
            break;
        }
    }
    LeaveCriticalSection(&g_cache_lock);
    return false;
}

static void cache_mem_store(UINT64 h0, UINT64 h1, const void *buf, SIZE_T size)
{
    struct mem_cache_entry *e;
    UINT32 bidx = (UINT32)(h0 & (MEM_CACHE_BUCKETS - 1u));
    if (!buf || !size) return;

    EnterCriticalSection(&g_cache_lock);
    for (e = g_buckets[bidx]; e; e = e->next)
    {
        if (e->h0 == h0 && e->h1 == h1)
        {
            LeaveCriticalSection(&g_cache_lock);
            return;
        }
    }
    e = HeapAlloc(GetProcessHeap(), 0, sizeof(*e));
    if (e)
    {
        e->spv = HeapAlloc(GetProcessHeap(), 0, size);
        if (e->spv)
        {
            e->h0 = h0;
            e->h1 = h1;
            e->size = size;
            memcpy(e->spv, buf, size);
            e->next = g_buckets[bidx];
            g_buckets[bidx] = e;
        }
        else
            HeapFree(GetProcessHeap(), 0, e);
    }
    LeaveCriticalSection(&g_cache_lock);
}

static void format_cache_path(UINT64 h0, UINT64 h1, WCHAR path[MAX_PATH])
{
    swprintf(path, MAX_PATH, L"%ls\\%016I64x%016I64x.spv", g_cache_dir, h0, h1);
}

static bool cache_disk_lookup(UINT64 h0, UINT64 h1, void **out_buf, SIZE_T *out_size)
{
    WCHAR path[MAX_PATH];
    HANDLE fh;
    DWORD fsize, rd = 0;
    void *buf;

    if (!g_cache_dir_ready) return false;
    format_cache_path(h0, h1, path);
    fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return false;

    fsize = GetFileSize(fh, NULL);
    if (fsize < 20 || fsize > 16u * 1024u * 1024u || (fsize & 3u))
    {
        CloseHandle(fh);
        return false;
    }

    buf = HeapAlloc(GetProcessHeap(), 0, fsize);
    if (!buf) { CloseHandle(fh); return false; }

    if (!ReadFile(fh, buf, fsize, &rd, NULL) || rd != fsize || *(const UINT32 *)buf != 0x07230203u)
    {
        HeapFree(GetProcessHeap(), 0, buf);
        CloseHandle(fh);
        return false;
    }
    CloseHandle(fh);
    *out_buf = buf;
    *out_size = fsize;
    return true;
}

static void cache_disk_store(UINT64 h0, UINT64 h1, const void *buf, SIZE_T size)
{
    WCHAR path[MAX_PATH], tmp[MAX_PATH];
    HANDLE fh;
    DWORD wr = 0;

    if (!g_cache_dir_ready || !buf || size < 20) return;
    format_cache_path(h0, h1, path);
    swprintf(tmp, MAX_PATH, L"%ls.tmp.%lu", path, (unsigned long)GetCurrentThreadId());

    fh = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return;
    if (WriteFile(fh, buf, (DWORD)size, &wr, NULL) && wr == (DWORD)size)
    {
        CloseHandle(fh);
        MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
    }
    else
    {
        CloseHandle(fh);
        DeleteFileW(tmp);
    }
}

bool xs_shader_compile_stage_ex(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, void **spirv_out, SIZE_T *spirv_size_out)
{
    struct xs_fssm_program prog;
    struct xs_spirv_result res;
    UINT64 h0, h1;

    if (!bytecode || !size || !spirv_out || !spirv_size_out)
        return false;
    *spirv_out = NULL;
    *spirv_size_out = 0;

    /* Fast check: already raw SPIR-V -> pass straight through */
    if (size >= 20 && *(const UINT32 *)bytecode == 0x07230203u)
    {
        void *copy = HeapAlloc(GetProcessHeap(), 0, size);
        if (!copy) return false;
        memcpy(copy, bytecode, size);
        *spirv_out = copy;
        *spirv_size_out = size;
        return true;
    }

    ensure_cache_init();
    compute_shader_key(bytecode, size, stage, rs, a8_rt_mask, &h0, &h1);

    if (getenv("XS_DUMP_H0") && (stage == XS_STAGE_CS || stage == XS_STAGE_PS) && size >= 20)
    {
        const BYTE *bb = (const BYTE *)bytecode;
        UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
        const char *env = getenv("XS_DUMP_H0");
        UINT32 want = (UINT32)strtoul(env, NULL, 16);
        bool match = (tag == want) || (env[0] == 'R' && tag >= 0xf0000000u && tag <= 0xf7ffffffu);
        if (match)
        {
            WCHAR bp[MAX_PATH];
            HANDLE fh;
            DWORD wr = 0;
            WARN("HANG_MAP tag=%08x sz=%Iu spv=%016I64x%016I64x.spv\n", tag, size, h0, h1);
            swprintf(bp, MAX_PATH, L"%ls\\hang_%08x.bin", g_cache_dir, tag);
            fh = CreateFileW(bp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (fh != INVALID_HANDLE_VALUE) { WriteFile(fh, bytecode, (DWORD)size, &wr, NULL); CloseHandle(fh); }
        }
    }

    if (cache_mem_lookup(h0, h1, spirv_out, spirv_size_out))
    {
        TRACE("Shader mem-cache HIT %016I64x%016I64x (%Iu B)\n", h0, h1, *spirv_size_out);
        return true;
    }
    if (cache_disk_lookup(h0, h1, spirv_out, spirv_size_out))
    {
        TRACE("Shader disk-cache HIT %016I64x%016I64x (%Iu B)\n", h0, h1, *spirv_size_out);
        cache_mem_store(h0, h1, *spirv_out, *spirv_size_out);
        return true;
    }

    if (!xs_dxbc_parse_fssm(bytecode, size, stage, &prog))
    {
        WARN("Failed to parse Scarlett shader container (stage=%u, size=%Iu)\n", stage, size);
        return false;
    }

    /* Standard PC DXBC/DXIL without XDAT -> return copy unchanged for vkd3d native compiler */
    if (prog.is_pc_dxbc)
    {
        void *copy = HeapAlloc(GetProcessHeap(), 0, size);
        xs_fssm_free(&prog);
        if (!copy) return false;
        memcpy(copy, bytecode, size);
        *spirv_out = copy;
        *spirv_size_out = size;
        return true;
    }

    if (!xs_spirv_compile_fssm(&prog, rs, a8_rt_mask, &res))
    {
        WARN("FSSM -> SPIR-V compile failed (stage=%u)\n", prog.stage);
        xs_fssm_free(&prog);
        return false;
    }
    xs_fssm_free(&prog);

    *spirv_out = res.words;
    *spirv_size_out = (SIZE_T)res.word_count * sizeof(UINT32);
    cache_mem_store(h0, h1, *spirv_out, *spirv_size_out);
    cache_disk_store(h0, h1, *spirv_out, *spirv_size_out);
    return true;
}

bool xs_shader_compile_stage(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, void **spirv_out, SIZE_T *spirv_size_out)
{
    return xs_shader_compile_stage_ex(bytecode, size, stage, rs, 0, spirv_out, spirv_size_out);
}

bool xs_shader_build_rectlist_gs(const void *vs_bytecode, SIZE_T vs_size,
        const void *ps_bytecode, SIZE_T ps_size, void **gs_spirv_out, SIZE_T *gs_spirv_size_out)
{
    struct xs_fssm_program vs_prog, ps_prog;
    struct xs_spirv_result res;
    bool has_ps = false;
    UINT64 h0, h1, ph0 = 0, ph1 = 0;

    if (!vs_bytecode || !vs_size || !gs_spirv_out || !gs_spirv_size_out)
        return false;
    *gs_spirv_out = NULL;
    *gs_spirv_size_out = 0;

    ensure_cache_init();
    compute_shader_key(vs_bytecode, vs_size, XS_STAGE_GS, NULL, 0, &h0, &h1);
    if (ps_bytecode && ps_size)
    {
        compute_shader_key(ps_bytecode, ps_size, XS_STAGE_PS, NULL, 0, &ph0, &ph1);
        h0 ^= ph0 * 0x517cc1b727220a95ull;
        h1 ^= ph1 * 0x9e3779b97f4a7c15ull;
    }

    if (cache_mem_lookup(h0, h1, gs_spirv_out, gs_spirv_size_out))
        return true;
    if (cache_disk_lookup(h0, h1, gs_spirv_out, gs_spirv_size_out))
    {
        cache_mem_store(h0, h1, *gs_spirv_out, *gs_spirv_size_out);
        return true;
    }

    if (!xs_dxbc_parse_fssm(vs_bytecode, vs_size, XS_STAGE_VS, &vs_prog) || vs_prog.is_pc_dxbc)
    {
        xs_fssm_free(&vs_prog);
        return false;
    }
    if (ps_bytecode && ps_size && xs_dxbc_parse_fssm(ps_bytecode, ps_size, XS_STAGE_PS, &ps_prog))
        has_ps = !ps_prog.is_pc_dxbc;

    if (!xs_spirv_build_rectlist_gs(&vs_prog, has_ps ? &ps_prog : NULL, &res))
    {
        xs_fssm_free(&vs_prog);
        if (has_ps) xs_fssm_free(&ps_prog);
        return false;
    }

    xs_fssm_free(&vs_prog);
    if (has_ps) xs_fssm_free(&ps_prog);

    *gs_spirv_out = res.words;
    *gs_spirv_size_out = (SIZE_T)res.word_count * sizeof(UINT32);
    cache_mem_store(h0, h1, *gs_spirv_out, *gs_spirv_size_out);
    cache_disk_store(h0, h1, *gs_spirv_out, *gs_spirv_size_out);
    return true;
}
