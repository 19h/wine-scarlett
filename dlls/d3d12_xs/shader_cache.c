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
#include "sha256.h"
#include "spirv.h"
#include "wine/d3d12_private.h"
#include <stdio.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

#define SHADER_CACHE_VERSION 0x585343c5u /* Initialize allocated mesh clip and cull distances. */
/* Keep the query translator's revision separate from instrumentation and
 * the base compiler. The previous RT keys also named experimental optimized
 * queries without the finite-ray and forward-progress checks. */
#define RT_SHADER_CACHE_VERSION 0x5853525451470001ull
#define RT_SHADER_CACHE_STATS   0x0000000080000000ull
#define MEM_CACHE_BUCKETS    1024u
#define CACHE_DIR_CHARS (MAX_PATH - (ARRAY_SIZE(L"\\00000000000000000000000000000000.spv") - 1))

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

struct xs_u128_entry
{
    UINT64 h0;
    UINT64 h1;
};

struct xs_u128_set
{
    struct xs_u128_entry *slots;
    UINT32                cap;   /* power of 2 */
    UINT32                count;
};

static SRWLOCK            g_used_pso_lock = SRWLOCK_INIT;
static struct xs_u128_set g_used_pso_set;
static struct xs_u128_set g_disk_spv_set;
static bool               g_used_pso_loaded;
static HANDLE             g_used_pso_file = INVALID_HANDLE_VALUE;
static WCHAR              g_used_pso_path[MAX_PATH];
static bool               g_used_pso_path_ready;

static bool u128_set_grow(struct xs_u128_set *s, UINT32 new_cap)
{
    struct xs_u128_entry *ns;
    UINT32 i, mask;

    ns = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, new_cap * sizeof(*ns));
    if (!ns) return false;
    mask = new_cap - 1u;
    for (i = 0; i < s->cap; ++i)
    {
        if (!s->slots[i].h0 && !s->slots[i].h1) continue;
        {
            UINT32 pos = (UINT32)(s->slots[i].h0 ^ (s->slots[i].h1 >> 32)) & mask;
            while (ns[pos].h0 || ns[pos].h1)
                pos = (pos + 1u) & mask;
            ns[pos] = s->slots[i];
        }
    }
    HeapFree(GetProcessHeap(), 0, s->slots);
    s->slots = ns;
    s->cap = new_cap;
    return true;
}

static bool u128_set_contains(const struct xs_u128_set *s, UINT64 h0, UINT64 h1)
{
    UINT32 mask, pos;

    if (!s->slots || !s->cap) return false;
    if (!h0 && !h1) h0 = 1u;
    mask = s->cap - 1u;
    pos = (UINT32)(h0 ^ (h1 >> 32)) & mask;
    for (;;)
    {
        UINT64 e0 = s->slots[pos].h0, e1 = s->slots[pos].h1;
        if (!e0 && !e1) return false;
        if (e0 == h0 && e1 == h1) return true;
        pos = (pos + 1u) & mask;
    }
}

static bool u128_set_insert(struct xs_u128_set *s, UINT64 h0, UINT64 h1)
{
    UINT32 mask, pos;

    if (!h0 && !h1) h0 = 1u;
    if (!s->cap)
    {
        if (!u128_set_grow(s, 8192u)) return false;
    }
    else if ((s->count + 1u) * 10u >= s->cap * 7u)
    {
        if (!u128_set_grow(s, s->cap * 2u)) return false;
    }
    mask = s->cap - 1u;
    pos = (UINT32)(h0 ^ (h1 >> 32)) & mask;
    for (;;)
    {
        UINT64 e0 = s->slots[pos].h0, e1 = s->slots[pos].h1;
        if (!e0 && !e1)
        {
            s->slots[pos].h0 = h0;
            s->slots[pos].h1 = h1;
            s->count++;
            return true;
        }
        if (e0 == h0 && e1 == h1) return false;
        pos = (pos + 1u) & mask;
    }
}

static bool parse_hex64(const WCHAR *s, UINT64 *out)
{
    UINT64 v = 0;
    UINT i;

    for (i = 0; i < 16; ++i)
    {
        WCHAR c = s[i];
        UINT d;
        if (c >= '0' && c <= '9') d = (UINT)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (UINT)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (UINT)(c - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

static void normalize_win_path(WCHAR *dst, size_t cap, const WCHAR *src)
{
    size_t di = 0, si = 0;

    if (!cap) return;
    if (!wcsncmp(src, L"\\??\\unix\\", 9) || !wcsncmp(src, L"\\\\?\\unix\\", 9))
    {
        if (cap > 3) { dst[di++] = L'Z'; dst[di++] = L':'; dst[di++] = L'\\'; }
        si = 9;
    }
    else if (src[0] == L'/')
    {
        if (cap > 2) { dst[di++] = L'Z'; dst[di++] = L':'; }
    }
    for (; src[si] && di + 1 < cap; ++si)
        dst[di++] = (src[si] == L'/') ? L'\\' : src[si];
    dst[di] = 0;
}

static void ensure_parent_dirs(const WCHAR *filepath)
{
    WCHAR tmp[MAX_PATH];
    size_t i, len = wcslen(filepath);

    if (len >= MAX_PATH) return;
    wcscpy(tmp, filepath);
    for (i = 0; i < len; ++i)
    {
        if (tmp[i] == L'\\' && i > 2)
        {
            tmp[i] = 0;
            CreateDirectoryW(tmp, NULL);
            tmp[i] = L'\\';
        }
    }
}

static void resolve_used_pso_path(void)
{
    WCHAR raw[MAX_PATH], base[MAX_PATH];
    DWORD len;

    len = GetEnvironmentVariableW(L"XS_USED_PSOS_PATH", raw, ARRAY_SIZE(raw));
    if (len && len < ARRAY_SIZE(raw))
    {
        normalize_win_path(g_used_pso_path, ARRAY_SIZE(g_used_pso_path), raw);
        ensure_parent_dirs(g_used_pso_path);
        g_used_pso_path_ready = true;
        return;
    }
    len = GetEnvironmentVariableW(L"XDG_CACHE_HOME", raw, ARRAY_SIZE(raw));
    if (len && len < ARRAY_SIZE(raw) - 32)
    {
        normalize_win_path(base, ARRAY_SIZE(base), raw);
        swprintf(g_used_pso_path, ARRAY_SIZE(g_used_pso_path), L"%ls\\d3d12_xs\\used_psos.idx", base);
        ensure_parent_dirs(g_used_pso_path);
        g_used_pso_path_ready = true;
        return;
    }
    len = GetEnvironmentVariableW(L"WINEHOMEDIR", raw, ARRAY_SIZE(raw));
    if (!len || len >= ARRAY_SIZE(raw) - 40)
        len = GetEnvironmentVariableW(L"HOME", raw, ARRAY_SIZE(raw));
    if (len && len < ARRAY_SIZE(raw) - 40)
    {
        normalize_win_path(base, ARRAY_SIZE(base), raw);
        swprintf(g_used_pso_path, ARRAY_SIZE(g_used_pso_path), L"%ls\\.cache\\d3d12_xs\\used_psos.idx", base);
        ensure_parent_dirs(g_used_pso_path);
        g_used_pso_path_ready = true;
        return;
    }
    if (g_cache_dir_ready)
    {
        swprintf(g_used_pso_path, ARRAY_SIZE(g_used_pso_path), L"%ls\\used_psos.idx", g_cache_dir);
        g_used_pso_path_ready = true;
    }
}

static UINT32 load_used_pso_file(const WCHAR *path, bool append_to_shared)
{
    HANDLE fh;
    UINT32 added = 0;

    fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return 0;
    {
        BYTE hdr[8];
        DWORD rd = 0;
        if (ReadFile(fh, hdr, 8, &rd, NULL) && rd == 8 && !memcmp(hdr, "XSPSO1\0\0", 8))
        {
            struct xs_u128_entry chunk[256];
            while (ReadFile(fh, chunk, sizeof(chunk), &rd, NULL) && rd >= sizeof(chunk[0]))
            {
                UINT32 n = rd / sizeof(chunk[0]), i;
                for (i = 0; i < n; ++i)
                {
                    if (u128_set_insert(&g_used_pso_set, chunk[i].h0, chunk[i].h1))
                    {
                        added++;
                        if (append_to_shared && g_used_pso_path_ready)
                        {
                            DWORD wr = 0;
                            if (g_used_pso_file == INVALID_HANDLE_VALUE)
                            {
                                LARGE_INTEGER fsz = {0};
                                g_used_pso_file = CreateFileW(g_used_pso_path, FILE_APPEND_DATA | GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                                if (g_used_pso_file != INVALID_HANDLE_VALUE
                                        && GetFileSizeEx(g_used_pso_file, &fsz) && fsz.QuadPart == 0)
                                {
                                    static const BYTE out_hdr[8] = "XSPSO1\0\0";
                                    WriteFile(g_used_pso_file, out_hdr, 8, &wr, NULL);
                                }
                            }
                            if (g_used_pso_file != INVALID_HANDLE_VALUE)
                                WriteFile(g_used_pso_file, &chunk[i], sizeof(chunk[i]), &wr, NULL);
                        }
                    }
                }
            }
        }
    }
    CloseHandle(fh);
    return added;
}

static void init_preload_indices(void)
{
    WCHAR path[MAX_PATH];

    resolve_used_pso_path();
    if (g_used_pso_path_ready)
        load_used_pso_file(g_used_pso_path, false);

    /* Seamlessly migrate any legacy per-cache-dir used_psos.idx into the shared index */
    if (g_cache_dir_ready)
    {
        swprintf(path, MAX_PATH, L"%ls\\used_psos.idx", g_cache_dir);
        if (!g_used_pso_path_ready || _wcsicmp(path, g_used_pso_path) != 0)
            load_used_pso_file(path, true);
    }

    if (g_used_pso_set.count > 0)
        g_used_pso_loaded = true;

    if (!g_used_pso_loaded && g_cache_dir_ready)
    {
        WIN32_FIND_DATAW fd;
        HANDLE sh;
        swprintf(path, MAX_PATH, L"%ls\\*.spv", g_cache_dir);
        sh = FindFirstFileW(path, &fd);
        if (sh != INVALID_HANDLE_VALUE)
        {
            do
            {
                UINT64 h0, h1;
                if (wcslen(fd.cFileName) == 36
                        && parse_hex64(fd.cFileName, &h0)
                        && parse_hex64(fd.cFileName + 16, &h1))
                    u128_set_insert(&g_disk_spv_set, h0, h1);
            } while (FindNextFileW(sh, &fd));
            FindClose(sh);
        }
    }
    WARN("PRELOAD_IDX used_psos=%u disk_spv=%u dir_ready=%u path=%ls\n",
            g_used_pso_set.count, g_disk_spv_set.count, g_cache_dir_ready ? 1u : 0u,
            g_used_pso_path_ready ? g_used_pso_path : L"<none>");
}

volatile LONG   xs_shader_stat_mem_hits;
volatile LONG   xs_shader_stat_disk_hits;
volatile LONG   xs_shader_stat_translated;
volatile LONG   xs_shader_stat_failed;
volatile LONG   xs_shader_stat_unhandled;
volatile LONG64 xs_shader_stat_spv_bytes;

/* Cache keys are canonical lowercase hex. A DOS miss or CREATE_NEW in a
 * large cache otherwise walks the directory looking for case variants and
 * short names. Use Wine's exact Unix namespace only for the same directory
 * and only if all existing entries can still be found that way. */
static void cache_exact_dir(void)
{
    static const WCHAR prefix[] = L"\\\\?\\unix";
    BY_HANDLE_FILE_INFORMATION original, exact;
    WCHAR path[MAX_PATH], candidate[CACHE_DIR_CHARS], *p;
    WIN32_FIND_DATAW data;
    HANDLE dir, search;
    char *name;
    int len;

    if (!(name = wine_get_unix_file_name(g_cache_dir))) return;
    wcscpy(candidate, prefix);
    len = MultiByteToWideChar(CP_UNIXCP, 0, name, -1, candidate + ARRAY_SIZE(prefix) - 1,
            ARRAY_SIZE(candidate) - ARRAY_SIZE(prefix) + 1);
    HeapFree(GetProcessHeap(), 0, name);
    p = candidate + ARRAY_SIZE(prefix) - 1;
    if (!len || *p != '/' || wcschr(p, '\\')) return;
    for (; *p; ++p) if (*p == '/') *p = '\\';
    if (p[-1] == '\\') *--p = 0;

    dir = CreateFileW(g_cache_dir, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (dir == INVALID_HANDLE_VALUE) return;
    if (!GetFileInformationByHandle(dir, &original))
    {
        CloseHandle(dir);
        return;
    }
    CloseHandle(dir);
    dir = CreateFileW(candidate, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (dir == INVALID_HANDLE_VALUE) return;
    if (!GetFileInformationByHandle(dir, &exact))
    {
        CloseHandle(dir);
        return;
    }
    CloseHandle(dir);
    if (original.dwVolumeSerialNumber != exact.dwVolumeSerialNumber
            || original.nFileIndexLow != exact.nFileIndexLow || original.nFileIndexHigh != exact.nFileIndexHigh)
        return;

    swprintf(path, ARRAY_SIZE(path), L"%ls\\*.spv", g_cache_dir);
    search = FindFirstFileW(path, &data);
    if (search == INVALID_HANDLE_VALUE)
    {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) return;
    }
    else
    {
        DWORD error;
        do
        {
            if (wcspbrk(data.cFileName, L"ABCDEFSPV"))
            {
                FindClose(search);
                return;
            }
        } while (FindNextFileW(search, &data));
        error = GetLastError();
        FindClose(search);
        if (error != ERROR_NO_MORE_FILES) return;
    }
    wcscpy(g_cache_dir, candidate);
}

static void ensure_cache_init(void)
{
    if (InterlockedCompareExchange(&g_cache_init, 1, 0) == 0)
    {
        DWORD length, attributes;

        InitializeCriticalSection(&g_cache_lock);
        length = GetEnvironmentVariableW(L"XS_SHADER_CACHE_DIR", g_cache_dir, CACHE_DIR_CHARS);
        if (!length)
        {
            WCHAR base[CACHE_DIR_CHARS - (ARRAY_SIZE(L"\\WineGameOS\\ShaderCache") - 1)], parent[MAX_PATH];

            length = GetEnvironmentVariableW(L"LOCALAPPDATA", base, ARRAY_SIZE(base));
            if (length && length < ARRAY_SIZE(base))
            {
                swprintf(parent, ARRAY_SIZE(parent), L"%ls\\WineGameOS", base);
                CreateDirectoryW(parent, NULL);
                length = swprintf(g_cache_dir, ARRAY_SIZE(g_cache_dir), L"%ls\\ShaderCache", parent);
            }
            else length = 0;
        }
        if (length && length < CACHE_DIR_CHARS)
        {
            if (CreateDirectoryW(g_cache_dir, NULL)) g_cache_dir_ready = true;
            else if ((attributes = GetFileAttributesW(g_cache_dir)) != INVALID_FILE_ATTRIBUTES)
                g_cache_dir_ready = !!(attributes & FILE_ATTRIBUTE_DIRECTORY);
        }
        if (!g_cache_dir_ready && getenv("XS_SHADER_CACHE_DIR"))
            WARN("Cannot use XS_SHADER_CACHE_DIR, caching shaders in memory only.\n");
        init_preload_indices();
        if (g_cache_dir_ready) cache_exact_dir();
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

    if (rs && rs->has_inline_sampler_slots) h1 ^= 0x3c2393aba97aa12bull;
    if (stage == XS_STAGE_CS && xs_hw_rt_requested())
        h1 ^= RT_SHADER_CACHE_VERSION ^ (xs_rt_stats() ? RT_SHADER_CACHE_STATS : 0);
    /* Older unoptimized modules could repeat NonUniform on a shared index. */
    if (!xs_spv_feature_on("XS_SPV_OPT")) h1 ^= 0x58534e554e490001ull;
    if ((a8_rt_mask & XS_SHADER_QUAD_MASK_FLAGS) == XS_SHADER_QUAD_MASK_FLAGS && rs)
        h1 ^= 0x5853515541440001ull ^ ((UINT64)xs_quad_mask_offset(rs, a8_rt_mask & XS_SHADER_SSBO_ROOT_FLAGS) << 32);
    if (a8_rt_mask & XS_SHADER_RAW_WINDOW) h1 ^= 0x5853524157520003ull;
    if (a8_rt_mask & XS_SHADER_SSBO_BUF_SRV) h1 ^= 0x58535353424f5352ull;
    if (a8_rt_mask & XS_SHADER_SSBO_ROOT_SRV) h1 ^= 0x5853524f4f545353ull;
    if (a8_rt_mask & XS_SHADER_WIDE_BUFFER_SRV) h1 ^= 0x5853524f57530003ull; /* Wide SRV row addressing. */
    if (a8_rt_mask & XS_SHADER_BUFFER_EXEC_GUARD) h1 ^= 0x5853424558454301ull; /* Guard fused load and arithmetic regions. */
    if (a8_rt_mask & XS_SHADER_MS_NO_PS) h1 ^= 0x58534d534e4f5053ull;
    if (a8_rt_mask)
    {
        h0 ^= ((UINT64)a8_rt_mask << 48) ^ 0xa8a8a8a8ull;
        h1 ^= ((UINT64)a8_rt_mask * 0xbf58476d1ce4e5b9ull);
    }
    /* Mix all compiler-affecting environment switches into the cache key so toggling
     * any optimization or debug switch never collides with a cached SPIR-V module. */
    {
        static const char * const opt_envs[] =
        {
            "XS_SPV_ANA", "XS_SPV_OPT", "XS_UAV_NONCOHERENT", "XS_CUT",
            "XS_LOOP_LIMIT", "XS_SDWA_GENERIC", "XS_MS_W64_VOTE", "XS_MS_SANITIZE_POS",
            "XS_SPV_LEGACY_EMIT", "XS_SPV_ALL_STAGE_FP16", "XS_SPV_ALL_STAGE_WIDE_SRV",
            "XS_SPV_CFG_FORWARD", "XS_SPV_DIRECT_LATCH", "XS_SPV_UNCAPPED_LOOPS",
            "XS_SPV_DL_W64", "XS_SPV_DL_NONCS", "XS_SPV_DL_STEP", "XS_SPV_DL_UNCAPPED",
            "XS_SPV_W64_SMART", "XS_SPV_HOIST_DESC", "XS_SPV_EMIT_SIMPLIFY",
            "XS_SPV_OPT_MEM2REG_MAX_BB", "XS_SPV_ANA_UNIFORM", "XS_SPV_NO_NOCONTRACT",
            "XS_SPV_INLINE_HELPERS", "XS_SPV_RDNA_FLOAT", "XS_SPV_FAST_MUL_LEGACY",
            "XS_MS_DYNAMIC_OUT", "XS_SPV_CS_TILE_OPT", "XS_SPV_RELAX_FP_MODE",
            "XS_SPV_OPT_BALLOT_SELF", "XS_SPV_FINITE_MUL_LEGACY", "XS_SPV_OPT_MUL_LEGACY",
            "XS_SPV_CS_FAST_MUL_LEGACY", "XS_SPV_MS_FAST_MUL_LEGACY",
            "XS_SPV_PS_FAST_MUL_LEGACY", "XS_SPV_FAST_FP", "XS_SPV_IF_CONVERT",
            "XS_SPV_IMG_LOAD_DIRECT", "XS_SPV_INLINE_WIDE_SRV", "XS_SPV_KHR_VOTE",
            "XS_SPV_LICM_AUTO", "XS_SPV_LICM_LOADS_HDR", "XS_SPV_LICM_NO_LOADS",
            "XS_SPV_MUL_LEGACY_KEEP_TEX", "XS_SPV_OPT_DOM_LOADS", "XS_SPV_OPT_LICM",
            "XS_SPV_OUTLINE_HEAP_IDX", "XS_SPV_SSBO_ALIGNED", "XS_SPV_TABLE_PAGE_LAZY",
            "XS_SPV_TABLE_PAGE_OPT", "XS_SPV_TABLE_PAGE_PT", "XS_SPV_TRUST_STRIDE",
            "XS_SPV_W64_UNFOLD", "XS_SPV_WIDE_BYTE_SRV", "XS_SPV_XLATE_BRANCHLESS",
            "XS_SPV_HELPER_OUTLINE", "XS_SPV_CFG_FORWARD_PS",
            "XS_SPV_SPECULATE_PURE_ARMS", "XS_SPV_UNCAPPED_ALL",
            "XS_MS_DIRECT_ALLOC", "XS_MS_WAVE_LOOP",
            "XS_SPV_STRUCTURED", "XS_SPV_DEMAND", "XS_SPV_OWN_BITS", "XS_SPV_SOFT_CAP",
            "XS_SPV_MEMORY_STATES", "XS_SPV_GUEST_ORDER",
            "XS_SPV_WATERFALLS", "XS_SPV_SHARED_READS", "XS_SPV_RAY_QUERY",
            "XS_SPV_FULL_MASKS", "XS_SPV_LATE_DEMAND", "XS_SPV_ONE_CLASS",
            "XS_SPV_GROUP_BRANCHES", "XS_SPV_STORE_RUNS", "XS_SPV_LOOP_LOADS",
            "XS_SPV_JOIN_BALLOTS", "XS_SPV_PASS_LOADS",
        };
        UINT32 ei;
        for (ei = 0; ei < ARRAY_SIZE(opt_envs); ++ei)
        {
            const char *ev = getenv(opt_envs[ei]);
            if (ev && ev[0])
            {
                const unsigned char *p = (const unsigned char *)ev;
                h0 ^= (UINT64)(ei + 1u) * 0x9e3779b97f4a7c15ull;
                while (*p)
                {
                    h0 = (h0 ^ *p) * 1099511628211ull;
                    h1 ^= ((UINT64)*p << ((ei & 7u) * 8u)) + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2);
                    p++;
                }
            }
        }
    }

    for (i = 0; i < size; ++i)
    {
        h0 ^= b[i];
        h0 *= 1099511628211ull;
        h1 ^= (UINT64)b[i] + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2);
    }
    if (stage == XS_STAGE_CS && xs_spv_feature_opt_in("XS_SPV_CS_NATURAL_LOOPS"))
        h1 ^= 0x585343534c4f4f01ull;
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
    bool written = false;

    if (!g_cache_dir_ready || !buf || size < 20 || size > 16u * 1024u * 1024u) return;
    format_cache_path(h0, h1, path);
    if (!GetTempFileNameW(g_cache_dir, L"xs", 0, tmp)) return;

    fh = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh != INVALID_HANDLE_VALUE)
    {
        written = WriteFile(fh, buf, (DWORD)size, &wr, NULL) && wr == (DWORD)size;
        CloseHandle(fh);
    }
    if (!written || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp);
}

bool xs_shader_report_mode(void)
{
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("XS_XLATE_REPORT"); mode = e && e[0]; }
    return mode;
}

int xs_shader_strict_mode(void)
{
    static int mode = -1;
    /* 1: skip shaders with UNHANDLED gaps; 2: also skip shaders with STUB gaps (e.g. s_setpc, BVH) */
    if (mode < 0) { const char *e = getenv("XS_STRICT"); mode = (e && e[0]) ? atoi(e) : 0; if (mode < 0) mode = 0; }
    return mode;
}

/* XS_XLATE_REPORT=<path>: append one JSON line per distinct translated shader, keyed by the
 * container SHA-256 so it can be joined against external shader inventories. */
static CRITICAL_SECTION report_cs;
static CRITICAL_SECTION_DEBUG report_cs_debug =
{
    0, 0, &report_cs,
    { &report_cs_debug.ProcessLocksList, &report_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": report_cs") }
};
static CRITICAL_SECTION report_cs = { &report_cs_debug, -1, 0, 0, 0, 0 };

static void xlate_report_write(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        UINT64 h0, UINT64 h1, const struct xs_spirv_result *res)
{
    static UINT64 *seen;
    static UINT32 seen_cap;
    static HANDLE file = INVALID_HANDLE_VALUE;
    const BYTE *bb = bytecode;
    char hex[65], line[4096];
    UINT32 i, slot, tag = 0;
    int len;
    DWORD written;

    EnterCriticalSection(&report_cs);
    if (!seen)
    {
        seen_cap = 1u << 16;
        seen = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, seen_cap * sizeof(*seen));
    }
    if (file == INVALID_HANDLE_VALUE)
        file = CreateFileA(getenv("XS_XLATE_REPORT"), FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (!seen || file == INVALID_HANDLE_VALUE) goto done;
    for (slot = (UINT32)(h0 ^ h1) & (seen_cap - 1); seen[slot]; slot = (slot + 1) & (seen_cap - 1))
        if (seen[slot] == (h0 ^ h1)) goto done;
    seen[slot] = h0 ^ h1;

    if (size >= 8) tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
    xs_sha256_hex(bytecode, size, hex);
    len = snprintf(line, sizeof(line),
            "{\"sha256\":\"%s\",\"key\":\"%016I64x%016I64x\",\"tag\":\"%08x\",\"stage\":%u,"
            "\"insts\":%u,\"loops\":%u,\"local_size\":%u,\"mesh_out_bytes\":%u,\"spirv_bytes\":%u,"
            "\"unhandled\":%u,\"gaps\":[",
            hex, h0, h1, tag, (UINT)stage, res->num_insts, res->num_loops, res->local_size,
            res->mesh_out_bytes, res->word_count * 4u, res->unhandled_total);
    for (i = 0; i < res->gap_count && len > 0 && len < (int)sizeof(line) - 64; ++i)
    {
        const struct xs_spirv_gap *g = &res->gaps[i];
        len += snprintf(line + len, sizeof(line) - len, "%s[%u,%u,%u,%u,%u]", i ? "," : "",
                g->kind, g->enc, g->op, g->first_pc, g->count);
    }
    if (len > 0 && len < (int)sizeof(line) - 4)
    {
        len += snprintf(line + len, sizeof(line) - len, "]}\n");
        WriteFile(file, line, len, &written, NULL);
    }
done:
    LeaveCriticalSection(&report_cs);
}

static bool write_file_once(const char *path, const void *data, SIZE_T size)
{
    HANDLE f;
    DWORD written;
    bool ok;

    if (size > MAXDWORD) return false;
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_EXISTS;
    ok = WriteFile(f, data, size, &written, NULL) && written == size;
    CloseHandle(f);
    if (!ok) DeleteFileA(path);
    return ok;
}

static bool capture_one_blob(const char *dir, const void *data, SIZE_T size, char hex[65])
{
    char path[MAX_PATH];

    hex[0] = 0;
    if (!data || !size) return true;
    xs_sha256_hex(data, size, hex);
    snprintf(path, sizeof(path), "%s\\blobs\\%s.bin", dir, hex);
    return write_file_once(path, data, size);
}

static bool capture_append_line(const char *path, const char *line, int len)
{
    HANDLE f;
    DWORD written;
    bool ok;

    f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
    {
        WARN("Could not open capture manifest %s.\n", debugstr_a(path));
        return false;
    }
    ok = WriteFile(f, line, len, &written, NULL) && written == (DWORD)len;
    if (!ok) WARN("Could not write capture record to %s.\n", debugstr_a(path));
    CloseHandle(f);
    return ok;
}

/* Called under report_cs. A session uses the same corpus for materialization
 * and every captured frame. Retry directory creation after a setup failure. */
static void capture_prepare_dirs(const char *dir)
{
    static const char *const names[] = {"blobs", "rs", "state"};
    static char prepared[MAX_PATH];
    char path[MAX_PATH];
    unsigned int i;

    if (!strcmp(prepared, dir)) return;
    if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return;
    for (i = 0; i < ARRAY_SIZE(names); ++i)
    {
        snprintf(path, sizeof(path), "%s\\%s", dir, names[i]);
        if (!CreateDirectoryA(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return;
    }
    strcpy(prepared, dir);
}

static bool capture_root(const char *dir, const struct xs_root_sig *rs)
{
    char path[MAX_PATH];

    if (!rs || !rs->orig_blob || !rs->orig_blob_size) return true;
    snprintf(path, sizeof(path), "%s\\rs\\%016I64x.bin", dir, rs->blob_hash);
    return write_file_once(path, rs->orig_blob, rs->orig_blob_size);
}

/* Caller holds report_cs and has captured the root. Reuse only digests
 * computed for these exact immutable stage blobs on this materialization.
 * Publish the session ID after the complete mapping is visible on disk. */
static LONG capture_binding_locked(const char *dir, struct xs_pso *p,
        const char *cs, const char *ms, const char *ps)
{
    static LONG next_id;
    const struct xs_shader_blob *stages[] = {&p->vs, &p->ps, &p->hs, &p->ds, &p->gs, &p->cs, &p->ms, &p->as};
    static const char *const names[] = {"vs", "ps", "hs", "ds", "gs", "cs", "ms", "as"};
    const char *known[] = {NULL, ps, NULL, NULL, NULL, cs, ms, NULL};
    char path[MAX_PATH], hex[65], line[768];
    LONG id;
    unsigned int i;
    int len;

    if (p->capture_id) return p->capture_id;
    id = ++next_id;
    len = snprintf(line, sizeof(line), "{\"id\":%ld,\"rs\":\"%016I64x\"", id, p->rs ? p->rs->blob_hash : 0ull);
    for (i = 0; i < ARRAY_SIZE(stages); ++i)
    {
        if (!stages[i]->size || !stages[i]->data) continue;
        if (!known[i] && !capture_one_blob(dir, stages[i]->data, stages[i]->size, hex)) return 0;
        len += snprintf(line + len, sizeof(line) - len, ",\"%s\":\"%s\"", names[i], known[i] ? known[i] : hex);
    }
    len += snprintf(line + len, sizeof(line) - len, "}\n");
    snprintf(path, sizeof(path), "%s\\bindings.jsonl", dir);
    if (!capture_append_line(path, line, len)) return 0;
    InterlockedExchange(&p->capture_id, id);
    return id;
}

/* A pipeline may be excluded from compilation, first used during play,
 * or bound before its compile worker runs. Preserve those inputs too. */
LONG xs_capture_guest_pso(struct xs_pso *p)
{
    const char *dir;
    LONG id;

    if ((id = InterlockedCompareExchange(&p->capture_id, 0, 0))) return id;
    dir = XS_GETENV("XS_CORPUS_DIR");
    if (!dir || !*dir || strlen(dir) + 80 >= MAX_PATH) return 0;
    EnterCriticalSection(&report_cs);
    if (!(id = p->capture_id))
    {
        capture_prepare_dirs(dir);
        if (capture_root(dir, p->rs)) id = capture_binding_locked(dir, p, NULL, NULL, NULL);
    }
    LeaveCriticalSection(&report_cs);
    return id;
}

void xs_observed_gfx_state_init(struct xs_observed_gfx_state *state, const struct xs_pso *p)
{
    memset(state, 0, sizeof(*state));
    state->version = XS_OBSERVED_GFX_VERSION;
    state->depth_bounds = p->depth_bounds_enable ? 1u : 0u;
    state->sample_mask = p->gfx_desc.SampleMask;
    state->num_render_targets = p->gfx_desc.NumRenderTargets;
    state->ib_strip_cut = (UINT32)p->gfx_desc.IBStripCutValue;
    state->topology = (UINT32)p->gfx_desc.PrimitiveTopologyType;
    state->dsv_format = (UINT32)p->gfx_desc.DSVFormat;
    state->sample_count = p->gfx_desc.SampleDesc.Count;
    state->sample_quality = p->gfx_desc.SampleDesc.Quality;
    state->node_mask = p->gfx_desc.NodeMask;
    state->flags = (UINT32)p->gfx_desc.Flags;
    memcpy(state->rtv_formats, p->gfx_desc.RTVFormats, sizeof(state->rtv_formats));
    state->blend = p->gfx_desc.BlendState;
    state->rasterizer = p->gfx_desc.RasterizerState;
    state->depth = p->gfx_desc.DepthStencilState;
}

/* XS_CORPUS_DIR: record a compute or mesh pipeline the worker actually builds.
 * used-pso.jsonl is the replay manifest. used-compute.jsonl stays the compute subset. */
void xs_capture_observed_pso(struct xs_pso *p)
{
    const struct xs_root_sig *rs;
    struct xs_observed_gfx_state state;
    char cs_hex[65], ms_hex[65], ps_hex[65], state_hex[65], path[MAX_PATH], line[640];
    const char *dir;
    UINT64 frame;
    LONG world;
    bool captured;
    int len;

    if (!p || !p->dev || !p->dev->capture_used_compute) return;
    if (!p->is_compute && !p->is_mesh)
    {
        if (ReadAcquire(&p->dev->in_3d_world) < 2 && XS_GETENV("XS_CAPTURE_PRESENT_ONLY"))
            xs_capture_guest_pso(p);
        return;
    }
    dir = XS_GETENV("XS_CORPUS_DIR");
    if (!dir || !*dir || strlen(dir) + 80 >= sizeof(path)) return;
    if (p->is_compute && (!p->cs.data || !p->cs.size)) return;
    if (p->is_mesh && (!p->ms.data || !p->ms.size)) return;
    if (InterlockedCompareExchange(&p->used_compute_captured, 1, 0)) return;

    /* Sample before waiting on report_cs. This marks the first materialization
     * request, which can run on a preload worker well before the first draw. */
    world = InterlockedCompareExchange(&p->dev->in_3d_world, 0, 0);
    frame = p->dev->dbg_present_count;
    rs = p->rs;
    EnterCriticalSection(&report_cs);
    capture_prepare_dirs(dir);
    captured = capture_root(dir, rs);
    if (p->is_compute)
    {
        captured &= capture_one_blob(dir, p->cs.data, p->cs.size, cs_hex);
        len = snprintf(line, sizeof(line),
                "{\"sha256\":\"%s\",\"rs\":\"%016I64x\",\"node_mask\":%u,\"flags\":%u,\"has_root\":%s}\n",
                cs_hex, rs ? rs->blob_hash : 0ull, p->cmp_desc.NodeMask, (UINT)p->cmp_desc.Flags,
                rs ? "true" : "false");
        if (len > 0 && len < (int)sizeof(line))
        {
            snprintf(path, sizeof(path), "%s\\used-compute.jsonl", dir);
            capture_append_line(path, line, len);
        }
        len = snprintf(line, sizeof(line),
                "{\"kind\":\"cs\",\"cs\":\"%s\",\"rs\":\"%016I64x\",\"node_mask\":%u,\"flags\":%u,"
                "\"has_root\":%s,\"replay\":true,\"world\":%ld,\"frame\":%I64u}\n",
                cs_hex, rs ? rs->blob_hash : 0ull, p->cmp_desc.NodeMask, (UINT)p->cmp_desc.Flags,
                rs ? "true" : "false", world, frame);
    }
    else
    {
        BOOL replay = p->num_input_elems == 0;
        captured &= capture_one_blob(dir, p->ms.data, p->ms.size, ms_hex);
        captured &= capture_one_blob(dir, p->ps.data, p->ps.size, ps_hex);
        xs_observed_gfx_state_init(&state, p);
        xs_sha256_hex(&state, sizeof(state), state_hex);
        snprintf(path, sizeof(path), "%s\\state\\%s.bin", dir, state_hex);
        write_file_once(path, &state, sizeof(state));
        len = snprintf(line, sizeof(line),
                "{\"kind\":\"mesh\",\"ms\":\"%s\",\"ps\":\"%s\",\"rs\":\"%016I64x\",\"state\":\"%s\","
                "\"has_root\":%s,\"input_elems\":%u,\"replay\":%s,\"world\":%ld,\"frame\":%I64u,\"preload\":%s}\n",
                ms_hex, ps_hex, rs ? rs->blob_hash : 0ull, state_hex,
                rs ? "true" : "false", p->num_input_elems, replay ? "true" : "false", world, frame,
                xs_mesh_preload_eligible(p) ? "true" : "false");
    }
    if (len > 0 && len < (int)sizeof(line))
    {
        snprintf(path, sizeof(path), "%s\\used-pso.jsonl", dir);
        capture_append_line(path, line, len);
    }
    /* Front-load the binding index only while loading. In the world, a
     * streamed PSO pays for its mapping only when a capture needs it. */
    if (captured && world < 2 && XS_GETENV("XS_CAPTURE_PRESENT_ONLY"))
        capture_binding_locked(dir, p, p->is_compute ? cs_hex : NULL,
                p->is_compute ? NULL : ms_hex, p->is_compute ? NULL : ps_hex);
    LeaveCriticalSection(&report_cs);
}

void xs_capture_used_compute(struct xs_pso *p)
{
    xs_capture_observed_pso(p);
}

/* Batched stages can share all guest inputs with an ordinary stage. Keep the
 * host record layout with the cache key, including on disk cache hits. */
static void corpus_capture(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, UINT64 h0, UINT64 h1,
        const bool *compute_batch_xyz, const struct xs_mesh_batch_shader *mesh_batch,
        const struct xs_spirv_result *uncached)
{
    struct entry { UINT64 h0, h1; struct entry *next; };
    static struct entry **seen;
    struct entry *item;
    const char *dir = XS_GETENV("XS_CORPUS_DIR");
    char hex[65], path[MAX_PATH + 96], line[512], variant[256];
    UINT32 slot;
    int len;

    if (!dir || !*dir || strlen(dir) + 80 >= MAX_PATH) return;
    /* A long interactive run can exceed the old fixed probing table.
     * Serialize first-use setup and compare both halves of each key. */
    EnterCriticalSection(&report_cs);
    if (!seen)
    {
        capture_prepare_dirs(dir);
        seen = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 65536 * sizeof(*seen));
    }
    if (!seen) goto done;
    slot = (h0 ^ h1) & 0xffff;
    for (item = seen[slot]; item; item = item->next)
        if (item->h0 == h0 && item->h1 == h1) goto done;
    /* A batch can bypass the disk cache. Publish its exact host module
     * before the manifest so a live capture can resolve this variant. */
    if (uncached)
    {
        snprintf(path, sizeof(path), "%s\\probe-%016I64x%016I64x.spv", dir, h0, h1);
        if (!write_file_once(path, uncached->words, (SIZE_T)uncached->word_count * sizeof(UINT32))) goto done;
    }
    if (!(item = HeapAlloc(GetProcessHeap(), 0, sizeof(*item)))) goto done;
    item->h0 = h0;
    item->h1 = h1;
    item->next = seen[slot];
    seen[slot] = item;

    xs_sha256_hex(bytecode, size, hex);
    snprintf(path, sizeof(path), "%s\\blobs\\%s.bin", dir, hex);
    write_file_once(path, bytecode, size);
    if (rs && rs->orig_blob && rs->orig_blob_size)
    {
        snprintf(path, sizeof(path), "%s\\rs\\%016I64x.bin", dir, rs->blob_hash);
        write_file_once(path, rs->orig_blob, rs->orig_blob_size);
    }
    if (compute_batch_xyz)
        snprintf(variant, sizeof(variant), "{\"kind\":\"compute_batch\",\"record_dwords\":%u,"
                "\"cbv\":%s,\"xyz\":%s}", rs->compute_batch_dwords, rs->compute_batch_cbv ? "true" : "false",
                *compute_batch_xyz ? "true" : "false");
    else if (mesh_batch)
        snprintf(variant, sizeof(variant), "{\"kind\":\"mesh_batch\",\"descriptor_set\":%u,"
                "\"index_location\":%u,\"record_dwords\":%u,\"shared_root_view\":%s,\"addresses\":%s,"
                "\"address_offset\":%u}", mesh_batch->descriptor_set, mesh_batch->index_location,
                mesh_batch->record_dwords, mesh_batch->shared_root_view ? "true" : "false",
                mesh_batch->addresses ? "true" : "false", mesh_batch->address_offset);
    else
        strcpy(variant, "{\"kind\":\"ordinary\"}");
    len = snprintf(line, sizeof(line),
            "{\"sha256\":\"%s\",\"key\":\"%016I64x%016I64x\",\"stage\":%u,\"a8\":%u,\"rs\":\"%016I64x\","
            "\"rs_bytes\":%Iu,\"variant\":%s}\n",
            hex, h0, h1, (UINT)stage, a8_rt_mask, rs ? rs->blob_hash : 0ull,
            rs ? rs->orig_blob_size : (SIZE_T)0, variant);
    if (len > 0 && len < (int)sizeof(line))
    {
        HANDLE f;
        DWORD written;
        snprintf(path, sizeof(path), "%s\\manifest.jsonl", dir);
        f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE)
        {
            WriteFile(f, line, len, &written, NULL);
            CloseHandle(f);
        }
    }
done:
    LeaveCriticalSection(&report_cs);
}

bool xs_shader_compile_stage_ex(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, void **spirv_out, SIZE_T *spirv_size_out)
{
    return xs_shader_compile_stage_info(bytecode, size, stage, rs, a8_rt_mask, NULL, spirv_out, spirv_size_out, NULL);
}

static UINT32 xs_compute_shader_flags(const void *bytecode, SIZE_T size, const struct xs_root_sig *rs)
{
    static const BYTE meter_digest[32] =
    {
        0xbc,0xb9,0xb3,0x0a,0x6f,0x74,0xd5,0xaf,0x48,0x04,0xf3,0x73,0x95,0xd1,0xf3,0x09,
        0x80,0xeb,0x95,0x97,0xe8,0x9e,0x9d,0x15,0x4a,0xcb,0x41,0x15,0x98,0x05,0x3c,0x5a,
    };
    const char *guard = getenv("XS_BUFFER_EXEC_GUARD");
    UINT32 flags = !guard || strcmp(guard, "0") ? XS_SHADER_BUFFER_EXEC_GUARD : 0;

    /* With DLSS-G active on the RTX 4090, the histogram reduction returns
     * zero in both its exposure image and readback buffer. Keeping Coherent
     * on its heap SSBO alone restores both outputs. Key this variant separately
     * so other shaders and the non-interpolated path can reuse their caches. */
    if (size == 3068 && rs && rs->blob_hash == UINT64_C(0x6ea7c688d1520842) && xs_dlssg_is_active(rs->dev))
    {
        BYTE digest[32];
        xs_sha256(bytecode, size, digest);
        if (!memcmp(digest, meter_digest, sizeof(digest))) flags |= XS_SHADER_COHERENT_HEAP_SSBO_UAV;
    }
    return flags;
}

bool xs_shader_compile_stage_info(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, const struct xs_primitive_probe *probe,
        void **spirv_out, SIZE_T *spirv_size_out,
        struct xs_shader_info *info)
{
    struct xs_fssm_program prog;
    struct xs_spirv_result res;
    UINT64 h0, h1;
    bool diagnostic, reuse;

    if (!bytecode || !size || !spirv_out || !spirv_size_out)
        return false;
    *spirv_out = NULL;
    *spirv_size_out = 0;
    if (info) memset(info, 0, sizeof(*info));

    /* Fast check: already raw SPIR-V -> pass straight through */
    if (size >= 20 && *(const UINT32 *)bytecode == 0x07230203u)
    {
        void *copy;
        if (probe || (a8_rt_mask & XS_SHADER_QUAD_MASK_FLAGS)) return false;
        copy = HeapAlloc(GetProcessHeap(), 0, size);
        if (!copy) return false;
        memcpy(copy, bytecode, size);
        *spirv_out = copy;
        *spirv_size_out = size;
        return true;
    }

    if (rs && rs->dev && xs_host_has_image_atomic64(rs->dev->host_dev))
        a8_rt_mask |= XS_SHADER_IMAGE_ATOMIC64;
    if (stage == XS_STAGE_CS)
        a8_rt_mask |= xs_compute_shader_flags(bytecode, size, rs);

    ensure_cache_init();
    compute_shader_key(bytecode, size, stage, rs, a8_rt_mask, &h0, &h1);
    corpus_capture(bytecode, size, stage, rs, a8_rt_mask, h0, h1, NULL, NULL, NULL);

    if (getenv("XS_DUMP_H0") && (stage == XS_STAGE_CS || stage == XS_STAGE_PS || stage == XS_STAGE_MS) && size >= 20)
    {
        const BYTE *bb = (const BYTE *)bytecode;
        UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
        const char *env = getenv("XS_DUMP_H0");
        bool match = (env[0] == 'R' && tag >= 0xf0000000u && tag <= 0xf7ffffffu);
        const char *e2 = env;
        while (!match && *e2)
        {
            char *end;
            UINT32 want = (UINT32)strtoul(e2, &end, 16);
            if (end == e2) break;
            if (want == tag) match = true;
            e2 = (*end == ',') ? end + 1 : end;
        }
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

    if (getenv("XS_SCAN_FLAT") && size >= 20) /* debug: list shaders using untranslated FLAT/GLOBAL/SCRATCH */
    {
        static UINT32 seen[8192];
        static LONG nseen;
        const BYTE *bb = (const BYTE *)bytecode;
        UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
        struct xs_fssm_program sp;
        LONG k, n = nseen;
        bool dup = false;
        for (k = 0; k < n && k < (LONG)ARRAY_SIZE(seen); ++k) if (seen[k] == tag) { dup = true; break; }
        if (!dup && n < (LONG)ARRAY_SIZE(seen) && xs_dxbc_parse_fssm(bytecode, size, stage, &sp))
        {
            UINT32 pc = 0, cnt[3][4] = {{0}}, total = 0;
            struct xs_gfx10_inst in;
            seen[InterlockedIncrement(&nseen) - 1] = tag;
            while (sp.code && pc < sp.code_dwords)
            {
                UINT32 sz = xs_gfx10_decode(sp.code, sp.code_dwords, pc, &in);
                if (in.enc == GFX10_ENC_FLAT && in.seg < 3)
                {
                    /* class: 0=load 1=store 2=atomic 3=other */
                    UINT32 cls = (in.op >= 8 && in.op <= 15) || (in.op >= 32 && in.op <= 35) ? 0
                            : (in.op >= 24 && in.op <= 31) ? 1 : (in.op >= 48) ? 2 : 3;
                    cnt[in.seg][cls]++; total++;
                }
                pc += sz ? sz : 1;
                if (in.enc == GFX10_ENC_SOPP && in.op == 1) break; /* s_endpgm */
            }
            if (total)
                WARN("FLAT_SCAN tag=%08x stage=%u flat(l%u s%u a%u o%u) scratch(l%u s%u a%u o%u) global(l%u s%u a%u o%u)\n",
                        tag, (UINT)stage, cnt[0][0], cnt[0][1], cnt[0][2], cnt[0][3], cnt[1][0], cnt[1][1], cnt[1][2],
                        cnt[1][3], cnt[2][0], cnt[2][1], cnt[2][2], cnt[2][3]);
            xs_fssm_free(&sp);
        }
    }

    xs_cur_shader_tag = (size >= 8) ? (((UINT32)((const BYTE *)bytecode)[4] << 24) | ((UINT32)((const BYTE *)bytecode)[5] << 16)
            | ((UINT32)((const BYTE *)bytecode)[6] << 8) | ((const BYTE *)bytecode)[7]) : 0;
    diagnostic = probe || xs_shader_diag_enabled(xs_cur_shader_tag)
            || ((stage == XS_STAGE_VS || stage == XS_STAGE_MS) && xs_shader_capture_vertices(xs_cur_shader_tag))
            || (stage == XS_STAGE_PS && xs_null_page_probe_enabled());
    reuse = !diagnostic && !xs_shader_report_mode() && !xs_shader_strict_mode();
    if (reuse && cache_mem_lookup(h0, h1, spirv_out, spirv_size_out))
    {
        __atomic_fetch_add(&xs_shader_stat_mem_hits, 1, __ATOMIC_RELAXED);
        TRACE("Shader mem-cache HIT %016I64x%016I64x (%Iu B)\n", h0, h1, *spirv_size_out);
        return true;
    }
    if (reuse && cache_disk_lookup(h0, h1, spirv_out, spirv_size_out))
    {
        __atomic_fetch_add(&xs_shader_stat_disk_hits, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&xs_shader_stat_spv_bytes, (LONG64)*spirv_size_out, __ATOMIC_RELAXED);
        TRACE("Shader disk-cache HIT %016I64x%016I64x (%Iu B)\n", h0, h1, *spirv_size_out);
        cache_mem_store(h0, h1, *spirv_out, *spirv_size_out);
        return true;
    }

    if (!xs_dxbc_parse_fssm(bytecode, size, stage, &prog))
    {
        __atomic_fetch_add(&xs_shader_stat_failed, 1, __ATOMIC_RELAXED);
        WARN("Failed to parse Scarlett shader container (stage=%u, size=%Iu)\n", stage, size);
        return false;
    }

    /* Standard PC DXBC/DXIL without XDAT -> return copy unchanged for vkd3d native compiler */
    if (prog.is_pc_dxbc)
    {
        void *copy = probe || (a8_rt_mask & XS_SHADER_QUAD_MASK_FLAGS) ? NULL : HeapAlloc(GetProcessHeap(), 0, size);
        xs_fssm_free(&prog);
        if (!copy) return false;
        memcpy(copy, bytecode, size);
        *spirv_out = copy;
        *spirv_size_out = size;
        return true;
    }

    if (!xs_spirv_compile_fssm_probe(&prog, rs, a8_rt_mask, probe, &res))
    {
        __atomic_fetch_add(&xs_shader_stat_failed, 1, __ATOMIC_RELAXED);
        WARN("FSSM -> SPIR-V compile failed (stage=%u)\n", prog.stage);
        xs_fssm_free(&prog);
        return false;
    }
    xs_fssm_free(&prog);
    __atomic_fetch_add(&xs_shader_stat_translated, 1, __ATOMIC_RELAXED);
    if (res.unhandled_total)
    {
        if (xs_rt_stats() && stage == XS_STAGE_CS)
        {
            UINT j;
            for (j = 0; j < res.gap_count; ++j)
            {
                const struct xs_spirv_gap *g = &res.gaps[j];
                if (g->kind == XS_GAP_UNHANDLED)
                    WARN("RT_UNHANDLED tag=%08x enc=%u opcode=%x pc=%x count=%u\n",
                            xs_cur_shader_tag, g->enc, g->op, g->first_pc, g->count);
            }
        }
        __atomic_fetch_add(&xs_shader_stat_unhandled, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&xs_shader_stat_spv_bytes, (LONG64)((SIZE_T)res.word_count * sizeof(UINT32)), __ATOMIC_RELAXED);

    if (info)
    {
        info->translated = true;
        info->unhandled_total = res.unhandled_total;
        info->gap_count = res.gap_count;
        memcpy(info->table_acc, res.table_acc, sizeof(info->table_acc));
        info->table_acc_count = res.table_acc_count;
        info->unsafe = res.unhandled_total != 0;
        if (xs_shader_strict_mode() >= 2)
        {
            UINT32 g;
            for (g = 0; g < res.gap_count; ++g)
                if (res.gaps[g].kind == XS_GAP_STUB) info->unsafe = true;
        }
    }
    if (xs_shader_report_mode())
        xlate_report_write(bytecode, size, stage, h0, h1, &res);

    *spirv_out = res.words;
    *spirv_size_out = (SIZE_T)res.word_count * sizeof(UINT32);
    if ((stage == XS_STAGE_VS || stage == XS_STAGE_MS) && xs_shader_capture_vertices(xs_cur_shader_tag))
    {
        const char *dir = XS_GETENV("XS_CORPUS_DIR");
        char path[MAX_PATH];

        /* This module deliberately bypasses the normal cache. Preserve
         * the exact instrumented variant in the session that used it. */
        if (dir && *dir && strlen(dir) + 52 < sizeof(path))
        {
            snprintf(path, sizeof(path), "%s\\probe-%016I64x%016I64x.spv", dir, h0, h1);
            write_file_once(path, *spirv_out, *spirv_size_out);
        }
    }
    if (!diagnostic)
    {
        cache_mem_store(h0, h1, *spirv_out, *spirv_size_out);
        cache_disk_store(h0, h1, *spirv_out, *spirv_size_out);
    }
    return true;
}

bool xs_shader_compile_stage(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, void **spirv_out, SIZE_T *spirv_size_out)
{
    return xs_shader_compile_stage_ex(bytecode, size, stage, rs, 0, spirv_out, spirv_size_out);
}

bool xs_shader_compile_compute_batch(const void *bytecode, SIZE_T size, const struct xs_root_sig *rs,
        UINT32 flags, void **spirv_out, SIZE_T *spirv_size_out, bool *xyz_out)
{
    const BYTE *bytes = bytecode;
    struct xs_spirv_result result = {0};
    struct xs_fssm_program program;
    UINT64 h0, h1;
    bool reuse, capture, ok, xyz;

    *spirv_out = NULL;
    *spirv_size_out = 0;
    if (!bytecode || size < 8 || !rs || !rs->compute_batch_dwords) return false;
    xs_cur_shader_tag = ((UINT32)bytes[4] << 24) | ((UINT32)bytes[5] << 16) | ((UINT32)bytes[6] << 8) | bytes[7];
    if (xs_shader_diag_enabled(xs_cur_shader_tag)) return false;
    if (!xs_dxbc_parse_fssm(bytecode, size, XS_STAGE_CS, &program)) return false;
    xyz = !!(program.cs_rsrc2 & XS_COMPUTE_GROUP_ID_YZ);
    if (xyz_out) *xyz_out = xyz;
    flags |= xs_compute_shader_flags(bytecode, size, rs);

    /* A file open can cost more than translating a small batch shader. */
    reuse = size >= 2048 && !xs_shader_report_mode() && !xs_shader_strict_mode()
            && !getenv("XS_CUT") && !getenv("XS_LOOP_LIMIT") && !getenv("XS_SDWA_GENERIC");
    capture = !reuse && XS_GETENV("XS_CORPUS_DIR");
    if (reuse || capture)
    {
        ensure_cache_init();
        compute_shader_key(bytecode, size, XS_STAGE_CS, rs, flags, &h0, &h1);
        /* Identify the root-record binding and the packed coordinate layout. */
        h1 ^= 0x5853434241544300ull | rs->compute_batch_dwords;
        if (rs->compute_batch_cbv) h1 ^= 0xad642ee886ae1a7bull;
        if (xyz) h1 ^= 0xb60c3392e17a453full;
        if (reuse) corpus_capture(bytecode, size, XS_STAGE_CS, rs, flags, h0, h1, &xyz, NULL, NULL);
        if (reuse && cache_disk_lookup(h0, h1, spirv_out, spirv_size_out))
        {
            __atomic_fetch_add(&xs_shader_stat_disk_hits, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&xs_shader_stat_spv_bytes, (LONG64)*spirv_size_out, __ATOMIC_RELAXED);
            xs_fssm_free(&program);
            TRACE("Compute batch shader disk-cache HIT %016I64x%016I64x (%Iu B)\n", h0, h1, *spirv_size_out);
            return true;
        }
    }

    ok = xs_spirv_compile_compute_batch(&program, rs, flags, &result) && !result.unhandled_total;
    xs_fssm_free(&program);
    if (!ok)
    {
        __atomic_fetch_add(&xs_shader_stat_failed, 1, __ATOMIC_RELAXED);
        HeapFree(GetProcessHeap(), 0, result.words);
        return false;
    }
    *spirv_out = result.words;
    *spirv_size_out = (SIZE_T)result.word_count * sizeof(UINT32);
    __atomic_fetch_add(&xs_shader_stat_translated, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&xs_shader_stat_spv_bytes, (LONG64)*spirv_size_out, __ATOMIC_RELAXED);
    if (reuse) cache_disk_store(h0, h1, *spirv_out, *spirv_size_out);
    if (capture) corpus_capture(bytecode, size, XS_STAGE_CS, rs, flags, h0, h1, &xyz, NULL, &result);
    return true;
}

bool xs_shader_compile_mesh_batch(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 flags, const struct xs_mesh_batch_shader *batch,
        void **spirv_out, SIZE_T *spirv_size_out)
{
    struct xs_spirv_result result = {0};
    struct xs_fssm_program program;
    UINT64 h0, h1;
    SIZE_T bytes;
    bool reuse, capture, ok;

    *spirv_out = NULL;
    *spirv_size_out = 0;
    if (!bytecode || !size || !rs || !batch) return false;

    /* Keep experimental and instrumented shader output out of the ordinary cache. */
    reuse = size >= 2048 && !xs_shader_report_mode() && !xs_shader_strict_mode()
            && !getenv("XS_DIAG_TAGS") && !getenv("XS_DUMP_BBS") && !getenv("XS_CUT")
            && !getenv("XS_LOOP_LIMIT") && !getenv("XS_PROBE") && !getenv("XS_SDWA_GENERIC")
            && !getenv("XS_MS_W64_VOTE") && !getenv("XS_MS_NOPRIM_TAGS") && !getenv("XS_MS_SANITIZE_POS")
            && !getenv("XS_MS_DENSE_LOC") && !getenv("XS_MS_EMPTY_TAGS")
            && !(stage == XS_STAGE_PS && xs_null_page_probe_enabled());
    capture = !reuse && XS_GETENV("XS_CORPUS_DIR");
    if (reuse || capture)
    {
        const UINT32 layout[] = {batch->descriptor_set, batch->index_location, batch->record_dwords,
            batch->shared_root_view, batch->addresses, batch->address_offset};
        UINT32 i;
        void *cached;

        ensure_cache_init();
        compute_shader_key(bytecode, size, stage, rs, flags, &h0, &h1);
        h1 ^= 0x4d45534842415401ull; /* Counted mesh shader layout. */
        for (i = 0; i < ARRAY_SIZE(layout); ++i)
        {
            h0 = (h0 ^ layout[i]) * 1099511628211ull;
            h1 ^= (UINT64)layout[i] + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2);
        }
        if (reuse) corpus_capture(bytecode, size, stage, rs, flags, h0, h1, NULL, batch, NULL);
        if (reuse && cache_disk_lookup(h0, h1, &cached, &bytes))
        {
            if (((const UINT32 *)cached)[2] == WINE_D3D12_SCARLETT_SPIRV_GENERATOR
                    && xs_indirect_stage_read_only(cached, bytes, batch->addresses ? XS_INDIRECT_ADDRESS : XS_INDIRECT_TEXEL))
            {
                __atomic_fetch_add(&xs_shader_stat_disk_hits, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&xs_shader_stat_spv_bytes, (LONG64)bytes, __ATOMIC_RELAXED);
                TRACE("Mesh batch shader disk-cache HIT %016I64x%016I64x (stage %u, addresses %u, %Iu B)\n",
                        h0, h1, stage, batch->addresses, bytes);
                *spirv_out = cached;
                *spirv_size_out = bytes;
                return true;
            }
            HeapFree(GetProcessHeap(), 0, cached);
        }
    }

    if (!xs_dxbc_parse_fssm(bytecode, size, stage, &program)) return false;
    ok = xs_spirv_compile_mesh_batch(&program, rs, flags, batch, &result);
    xs_fssm_free(&program);
    bytes = (SIZE_T)result.word_count * sizeof(UINT32);
    if (!ok || result.unhandled_total || result.word_count < 5
            || result.words[2] != WINE_D3D12_SCARLETT_SPIRV_GENERATOR
            || !xs_indirect_stage_read_only(result.words, bytes, batch->addresses ? XS_INDIRECT_ADDRESS : XS_INDIRECT_TEXEL))
    {
        HeapFree(GetProcessHeap(), 0, result.words);
        return false;
    }
    __atomic_fetch_add(&xs_shader_stat_translated, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&xs_shader_stat_spv_bytes, (LONG64)bytes, __ATOMIC_RELAXED);
    if (reuse)
    {
        cache_disk_store(h0, h1, result.words, bytes);
        TRACE("Compiled mesh batch shader %016I64x%016I64x (stage %u, addresses %u, %Iu B)\n",
                h0, h1, stage, batch->addresses, bytes);
    }
    if (capture) corpus_capture(bytecode, size, stage, rs, flags, h0, h1, NULL, batch, &result);
    *spirv_out = result.words;
    *spirv_size_out = bytes;
    return true;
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

bool xs_used_pso_has_index(void)
{
    ensure_cache_init();
    return g_used_pso_loaded;
}

bool xs_used_pso_lookup(UINT64 k0, UINT64 k1)
{
    bool found;

    ensure_cache_init();
    if (!g_used_pso_loaded) return false;
    AcquireSRWLockShared(&g_used_pso_lock);
    found = u128_set_contains(&g_used_pso_set, k0, k1);
    ReleaseSRWLockShared(&g_used_pso_lock);
    return found;
}

void xs_used_pso_record(UINT64 k0, UINT64 k1)
{
    struct xs_u128_entry rec;
    DWORD wr = 0;

    ensure_cache_init();
    if (!k0 && !k1) k0 = 1u;
    AcquireSRWLockShared(&g_used_pso_lock);
    if (u128_set_contains(&g_used_pso_set, k0, k1))
    {
        ReleaseSRWLockShared(&g_used_pso_lock);
        return;
    }
    ReleaseSRWLockShared(&g_used_pso_lock);

    AcquireSRWLockExclusive(&g_used_pso_lock);
    if (u128_set_insert(&g_used_pso_set, k0, k1) && g_used_pso_path_ready)
    {
        if (g_used_pso_file == INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER fsz = {0};
            g_used_pso_file = CreateFileW(g_used_pso_path, FILE_APPEND_DATA | GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (g_used_pso_file != INVALID_HANDLE_VALUE
                    && GetFileSizeEx(g_used_pso_file, &fsz) && fsz.QuadPart == 0)
            {
                static const BYTE hdr[8] = "XSPSO1\0\0";
                WriteFile(g_used_pso_file, hdr, 8, &wr, NULL);
            }
        }
        if (g_used_pso_file != INVALID_HANDLE_VALUE)
        {
            rec.h0 = k0;
            rec.h1 = k1;
            WriteFile(g_used_pso_file, &rec, sizeof(rec), &wr, NULL);
        }
    }
    ReleaseSRWLockExclusive(&g_used_pso_lock);
}

bool xs_shader_disk_cache_has(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask)
{
    UINT64 h0, h1;

    if (!bytecode || !size) return false;
    ensure_cache_init();
    if (!g_disk_spv_set.count) return false;
    compute_shader_key(bytecode, size, stage, rs, a8_rt_mask, &h0, &h1);
    return u128_set_contains(&g_disk_spv_set, h0, h1);
}
