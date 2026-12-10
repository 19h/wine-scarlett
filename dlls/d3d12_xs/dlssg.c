/*
 * Opt-in NVIDIA Streamline 2.14.16 DLSS 4.5 Frame Generation (DLSS-G)
 * integration for Scarlett D3D12.X (XS_DLSSG=1).
 *
 * Strictly opt-in (default OFF): when XS_DLSSG is unset or "0", zero DLLs are
 * loaded, zero interfaces are upgraded, zero snapshot copies are recorded, and
 * zero extra VRAM is reserved. Proprietary Streamline / NGX / NVAPI binaries
 * stay external (loaded at runtime from XS_STREAMLINE_DIR).
 */

#include "d3d12_xs_private.h"
#include <math.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

/* ============================================================================
 * Streamline 2.14.16 C-ABI struct layouts (verified against SDK headers)
 * ============================================================================ */

#define SL_SDK_VERSION_2_14_16 ((UINT64)(2ull << 48) | (14ull << 32) | (16ull << 16) | 0xfedcull)

#define SL_FEATURE_REFLEX 3u
#define SL_FEATURE_PCL    4u
#define SL_FEATURE_DLSS_G 1000u

#define SL_BUF_DEPTH          0u
#define SL_BUF_MOTION_VECTORS 1u
#define SL_BUF_HUDLESS_COLOR  2u

#define SL_PREF_DISABLE_CL_STATE_TRACKING    (1ull << 0)
#define SL_PREF_USE_MANUAL_HOOKING           (1ull << 2)
#define SL_PREF_USE_DXGI_FACTORY_PROXY       (1ull << 5)
#define SL_PREF_USE_FRAME_BASED_TAGGING      (1ull << 7)

#define SL_BOOL_FALSE   0
#define SL_BOOL_TRUE    1
#define SL_BOOL_INVALID 2

#define SL_RES_TEX2D    0
#define SL_LIFE_VALID_UNTIL_PRESENT 1u

#define SL_DLSSG_MODE_OFF 0u
#define SL_DLSSG_MODE_ON  1u
#define SL_DLSSG_FLAG_RETAIN_RESOURCES_WHEN_OFF (1u << 3)

#define SL_REFLEX_MODE_OFF         0u
#define SL_REFLEX_MODE_LOW_LATENCY 1u

#define SL_PCL_SIMULATION_START    0u
#define SL_PCL_SIMULATION_END      1u
#define SL_PCL_RENDER_SUBMIT_START 2u
#define SL_PCL_RENDER_SUBMIT_END   3u
#define SL_PCL_PRESENT_START       4u
#define SL_PCL_PRESENT_END         5u

#define SL_INVALID_FLOAT 3.40282346638528859811704183484516925440e38f

struct sl_struct_type
{
    UINT32 data1;
    UINT16 data2;
    UINT16 data3;
    UINT8  data4[8];
};

struct sl_base_structure
{
    void                 *next;
    struct sl_struct_type structType;
    SIZE_T                structVersion;
};
C_ASSERT(sizeof(struct sl_base_structure) == 32);

struct sl_preferences
{
    struct sl_base_structure base;
    UINT8                    showConsole;
    UINT32                   logLevel;
    const WCHAR            **pathsToPlugins;
    UINT32                   numPathsToPlugins;
    const WCHAR             *pathToLogsAndData;
    void                    *allocateCallback;
    void                    *releaseCallback;
    void                    *logMessageCallback;
    UINT64                   flags;
    const UINT32            *featuresToLoad;
    UINT32                   numFeaturesToLoad;
    UINT32                   applicationId;
    UINT32                   engine;
    const char              *engineVersion;
    const char              *projectId;
    UINT32                   renderAPI;
};
C_ASSERT(sizeof(struct sl_preferences) == 144);

struct sl_adapter_info
{
    struct sl_base_structure base;
    UINT8                   *deviceLUID;
    UINT32                   deviceLUIDSizeInBytes;
    void                    *vkPhysicalDevice;
};
C_ASSERT(sizeof(struct sl_adapter_info) == 56);

struct sl_viewport_handle
{
    struct sl_base_structure base;
    UINT32                   value;
};
C_ASSERT(sizeof(struct sl_viewport_handle) == 40);

struct sl_extent
{
    UINT32 top;
    UINT32 left;
    UINT32 width;
    UINT32 height;
};

struct sl_resource
{
    struct sl_base_structure base;
    char                     type;
    void                    *native;
    void                    *memory;
    void                    *view;
    UINT32                   state;
    UINT32                   width;
    UINT32                   height;
    UINT32                   nativeFormat;
    UINT32                   mipLevels;
    UINT32                   arrayLayers;
    UINT64                   gpuVirtualAddress;
    UINT32                   flags;
    UINT32                   usage;
    UINT16                   internalFlags;
    UINT16                   reserved;
};
C_ASSERT(sizeof(struct sl_resource) == 112);

struct sl_resource_tag
{
    struct sl_base_structure base;
    struct sl_resource      *resource;
    UINT32                   type;
    UINT32                   lifecycle;
    struct sl_extent         extent;
};
C_ASSERT(sizeof(struct sl_resource_tag) == 64);

struct sl_constants
{
    struct sl_base_structure base;
    float                    cameraViewToClip[16];
    float                    clipToCameraView[16];
    float                    clipToLensClip[16];
    float                    clipToPrevClip[16];
    float                    prevClipToClip[16];
    float                    jitterOffset[2];
    float                    mvecScale[2];
    float                    cameraPinholeOffset[2];
    float                    cameraPos[3];
    float                    cameraUp[3];
    float                    cameraRight[3];
    float                    cameraFwd[3];
    float                    cameraNear;
    float                    cameraFar;
    float                    cameraFOV;
    float                    cameraAspectRatio;
    float                    motionVectorsInvalidValue;
    char                     depthInverted;
    char                     cameraMotionIncluded;
    char                     motionVectors3D;
    char                     reset;
    char                     orthographicProjection;
    char                     motionVectorsDilated;
    char                     motionVectorsJittered;
    float                    minRelativeLinearDepthObjectSeparation;
};
C_ASSERT(sizeof(struct sl_constants) == 456);

struct sl_dlssg_options
{
    struct sl_base_structure base;
    UINT32                   mode;
    UINT32                   numFramesToGenerate;
    UINT32                   flags;
    UINT32                   dynamicResWidth;
    UINT32                   dynamicResHeight;
    UINT32                   numBackBuffers;
    UINT32                   mvecDepthWidth;
    UINT32                   mvecDepthHeight;
    UINT32                   colorWidth;
    UINT32                   colorHeight;
    UINT32                   colorBufferFormat;
    UINT32                   mvecBufferFormat;
    UINT32                   depthBufferFormat;
    UINT32                   hudLessBufferFormat;
    UINT32                   uiBufferFormat;
    void                    *onErrorCallback;
    char                     bReserved15;
    UINT32                   queueParallelismMode;
    char                     enableUserInterfaceRecomposition;
    float                    dynamicTargetFrameRate;
};
C_ASSERT(sizeof(struct sl_dlssg_options) == 120);

struct sl_dlssg_state
{
    struct sl_base_structure base;
    UINT64                   estimatedVRAMUsageInBytes;
    UINT32                   status;
    UINT32                   minWidthOrHeight;
    UINT32                   numFramesActuallyPresented;
    UINT32                   numFramesToGenerateMax;
    char                     bReserved4;
    char                     bIsVsyncSupportAvailable;
    void                    *inputsProcessingCompletionFence;
    UINT64                   lastPresentInputsProcessingCompletionFenceValue;
    char                     bIsDynamicMFGSupported;
};
C_ASSERT(sizeof(struct sl_dlssg_state) == 88);

struct sl_reflex_options
{
    struct sl_base_structure base;
    UINT32                   mode;
    UINT32                   frameLimitUs;
    UINT8                    useMarkersToOptimize;
    UINT16                   virtualKey;
    UINT32                   idThread;
};
C_ASSERT(sizeof(struct sl_reflex_options) == 48);

typedef int (__cdecl *pfn_slInit)(const struct sl_preferences *pref, UINT64 sdkVersion);
typedef int (__cdecl *pfn_slShutdown)(void);
typedef int (__cdecl *pfn_slIsFeatureSupported)(UINT32 feature, const struct sl_adapter_info *adapterInfo);
typedef int (__cdecl *pfn_slSetD3DDevice)(void *d3dDevice);
typedef int (__cdecl *pfn_slUpgradeInterface)(void **baseInterface);
typedef int (__cdecl *pfn_slGetNativeInterface)(void *proxyInterface, void **baseInterface);
typedef int (__cdecl *pfn_slGetFeatureFunction)(UINT32 feature, const char *name, void **function);
typedef int (__cdecl *pfn_slGetNewFrameToken)(void **token, const UINT32 *frameIndex);
typedef int (__cdecl *pfn_slSetConstants)(const struct sl_constants *values, const void *frame,
        const struct sl_viewport_handle *viewport);
typedef int (__cdecl *pfn_slSetTagForFrame)(const void *frame, const struct sl_viewport_handle *viewport,
        const struct sl_resource_tag *tags, UINT32 numTags, void *cmdBuffer);
typedef int (__cdecl *pfn_slFreeResources)(UINT32 feature, const struct sl_viewport_handle *viewport);

typedef int (__cdecl *pfn_slDLSSGSetOptions)(const struct sl_viewport_handle *viewport,
        const struct sl_dlssg_options *options);
typedef int (__cdecl *pfn_slDLSSGGetState)(const struct sl_viewport_handle *viewport,
        struct sl_dlssg_state *state, const struct sl_dlssg_options *options);
typedef int (__cdecl *pfn_slReflexSetOptions)(const struct sl_reflex_options *options);
typedef int (__cdecl *pfn_slReflexSleep)(const void *frame);
typedef int (__cdecl *pfn_slPCLSetMarker)(UINT32 marker, const void *frame);

static const struct sl_struct_type SL_GUID_PREFERENCES    = { 0x1ca10965, 0xbf8e, 0x432b, { 0x8d, 0xa1, 0x67, 0x16, 0xd8, 0x79, 0xfb, 0x14 } };
static const struct sl_struct_type SL_GUID_ADAPTER_INFO   = { 0x0677315f, 0xa746, 0x4492, { 0x9f, 0x42, 0xcb, 0x61, 0x42, 0xc9, 0xc3, 0xd4 } };
static const struct sl_struct_type SL_GUID_VIEWPORT       = { 0x171b6435, 0x9b3c, 0x4fc8, { 0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4 } };
static const struct sl_struct_type SL_GUID_RESOURCE       = { 0x3a9d70cf, 0x2418, 0x4b72, { 0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61 } };
static const struct sl_struct_type SL_GUID_RESOURCE_TAG   = { 0x4c6a5aad, 0xb445, 0x496c, { 0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53 } };
static const struct sl_struct_type SL_GUID_CONSTANTS      = { 0xdcd35ad7, 0x4e4a, 0x4bad, { 0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe } };
static const struct sl_struct_type SL_GUID_DLSSG_OPTIONS  = { 0xfac5f1cb, 0x2dfd, 0x4f36, { 0xa1, 0xe6, 0x3a, 0x9e, 0x86, 0x52, 0x56, 0xc5 } };
static const struct sl_struct_type SL_GUID_DLSSG_STATE    = { 0xcc8ac8e1, 0xa179, 0x44f5, { 0x97, 0xfa, 0xe7, 0x41, 0x12, 0xf9, 0xbc, 0x61 } };
static const struct sl_struct_type SL_GUID_REFLEX_OPTIONS = { 0xf03af81a, 0x6d0b, 0x4902, { 0xa6, 0x51, 0xc4, 0x96, 0x5e, 0x21, 0x54, 0x34 } };

#define XS_DLSSG_POOL_SLOTS 6u
#define XS_DLSSG_FIFO_CAP   8u
#define XS_DLSSG_READABLE_STATE (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)

enum xs_dlssg_slot_state
{
    XS_DLSSG_SLOT_FREE      = 0,
    XS_DLSSG_SLOT_RECORDED  = 1,
    XS_DLSSG_SLOT_SUBMITTED = 2,
    XS_DLSSG_SLOT_PRESENTED = 3,
};

struct xs_dlssg_snap_tex
{
    ID3D12Resource *sl_res;
    ID3D12Resource *native_res;
    UINT32          width;
    UINT32          height;
    DXGI_FORMAT     format;
    D3D12_RESOURCE_FLAGS flags;
};

struct xs_dlssg_mv_slot
{
    struct xs_dlssg_snap_tex depth;
    struct xs_dlssg_snap_tex mvec;
    UINT8  state;
    UINT32 present_frame;
    ID3D12Fence *sl_fence;
    UINT64 sl_fence_val;
    ID3D12Fence *pr_fence;
    UINT64 pr_fence_val;
};

struct xs_dlssg_hl_slot
{
    struct xs_dlssg_snap_tex hudless;
    UINT8  state;
    UINT32 present_frame;
    ID3D12Fence *sl_fence;
    UINT64 sl_fence_val;
    ID3D12Fence *pr_fence;
    UINT64 pr_fence_val;
};

struct xs_dlssg_state
{
    CRITICAL_SECTION lock;
    HMODULE          sl_mod;
    bool             sl_inited;
    bool             active;
    bool             debug;
    bool             depth_inverted;
    bool             prev_fg_on;
    UINT32           requested_gen;
    UINT32           max_gen;
    UINT32           mv_shader_tag;
    UINT32           hl_vs_tag;
    UINT32           hl_ps_tag;
    float            mv_scale_x;
    float            mv_scale_y;
    UINT32           frame_index;
    UINT32           mv_cursor;
    UINT32           hl_cursor;
    INT8             active_mv_slot;
    INT8             active_hl_slot;
    UINT32           missed_mv_frames;
    INT8             mv_fifo[XS_DLSSG_FIFO_CAP];
    UINT32           mv_fifo_head;
    UINT32           mv_fifo_count;
    INT8             hl_fifo[XS_DLSSG_FIFO_CAP];
    UINT32           hl_fifo_head;
    UINT32           hl_fifo_count;
    void            *cur_token;
    LONG64           last_present_qpc;
    LONG64           qpc_freq;
    UINT64           stat_presented_total;
    UINT64           stat_real_frames;
    UINT64           stat_mv_miss;
    UINT64           stat_hl_miss;
    UINT64           stat_pool_full;
    UINT64           stat_fifo_drop;
    UINT32           last_status;
    UINT32           last_presented;
    bool             reflex_configured;
    bool             fg_currently_on;

    ID3D12Device       *sl_device;
    ID3D12CommandQueue *sl_queue;
    HANDLE              fence_event;

    struct xs_dlssg_mv_slot mv_pool[XS_DLSSG_POOL_SLOTS];
    struct xs_dlssg_hl_slot hl_pool[XS_DLSSG_POOL_SLOTS];

    /* Resolved Streamline entry points */
    pfn_slInit               slInit;
    pfn_slShutdown           slShutdown;
    pfn_slIsFeatureSupported slIsFeatureSupported;
    pfn_slSetD3DDevice       slSetD3DDevice;
    pfn_slUpgradeInterface   slUpgradeInterface;
    pfn_slGetNativeInterface slGetNativeInterface;
    pfn_slGetFeatureFunction slGetFeatureFunction;
    pfn_slGetNewFrameToken   slGetNewFrameToken;
    pfn_slSetConstants       slSetConstants;
    pfn_slSetTagForFrame     slSetTagForFrame;
    pfn_slFreeResources      slFreeResources;
    pfn_slDLSSGSetOptions    slDLSSGSetOptions;
    pfn_slDLSSGGetState      slDLSSGGetState;
    pfn_slReflexSetOptions   slReflexSetOptions;
    pfn_slReflexSleep        slReflexSleep;
    pfn_slPCLSetMarker       slPCLSetMarker;
};

static UINT32 xs_dlssg_parse_requested_gen(void)
{
    static LONG cached = -1;
    LONG v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0)
    {
        const char *e = XS_GETENV("XS_DLSSG");
        if (!e || !e[0] || !strcmp(e, "0"))
            v = 0;
        else if (!strcmp(e, "1") || !strcmp(e, "2x") || !strcmp(e, "2X"))
            v = 1;
        else if (!strcmp(e, "3x") || !strcmp(e, "3X") || !strcmp(e, "2"))
            v = 2;
        else if (!strcmp(e, "4x") || !strcmp(e, "4X") || !strcmp(e, "3"))
            v = 3;
        else
            v = 1;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return (UINT32)v;
}

bool xs_dlssg_enabled(void)
{
    return xs_dlssg_parse_requested_gen() != 0;
}

static void __cdecl xs_dlssg_log_cb(UINT32 type, const char *msg)
{
    if (!msg) return;
    if (strstr(msg, "setDynamicMFGParams"))
    {
        TRACE("SL: %s", msg);
        return;
    }
    if (type >= 2)
        ERR("SL: %s", msg);
    else if (type == 1)
        WARN("SL: %s", msg);
    else
        TRACE("SL: %s", msg);
}

static bool xs_dlssg_resolve_sdk_dir(WCHAR *out_dir, DWORD cap)
{
    char env_buf[MAX_PATH];
    DWORD n;
    int len;

    n = GetEnvironmentVariableA("XS_STREAMLINE_DIR", env_buf, sizeof(env_buf));
    if (n > 0 && n < sizeof(env_buf))
    {
        /* Convert Unix path (/media/...) to Wine Z:\... path if needed */
        if (env_buf[0] == '/')
        {
            char win_buf[MAX_PATH];
            DWORD i, o = 0;
            win_buf[o++] = 'Z';
            win_buf[o++] = ':';
            for (i = 0; env_buf[i] && o + 1 < sizeof(win_buf); ++i)
                win_buf[o++] = (env_buf[i] == '/') ? '\\' : env_buf[i];
            win_buf[o] = 0;
            len = MultiByteToWideChar(CP_UTF8, 0, win_buf, -1, out_dir, (int)cap);
        }
        else
        {
            len = MultiByteToWideChar(CP_UTF8, 0, env_buf, -1, out_dir, (int)cap);
        }
        return len > 0;
    }
    return false;
}

static void xs_dlssg_ensure_interop_env(void)
{
    char buf[16];
    if (!GetEnvironmentVariableA("WINE_DXGI_VULKAN_INTEROP", buf, sizeof(buf)))
        SetEnvironmentVariableA("WINE_DXGI_VULKAN_INTEROP", "1");
    if (!GetEnvironmentVariableA("WINE_D3D12_CUDA_INTEROP", buf, sizeof(buf)))
        SetEnvironmentVariableA("WINE_D3D12_CUDA_INTEROP", "1");
}

static void xs_dlssg_release_snap_tex(struct xs_dlssg_snap_tex *t)
{
    if (t->native_res && t->native_res != t->sl_res)
        ID3D12Resource_Release(t->native_res);
    if (t->sl_res)
        ID3D12Resource_Release(t->sl_res);
    memset(t, 0, sizeof(*t));
}

struct xs_dlssg_state *xs_dlssg_pre_device_init(void)
{
    struct xs_dlssg_state *s;
    WCHAR sdk_dir[MAX_PATH];
    WCHAR dll_path[MAX_PATH];
    const WCHAR *plugin_paths[1];
    UINT32 features[3] = { SL_FEATURE_DLSS_G, SL_FEATURE_REFLEX, SL_FEATURE_PCL };
    struct sl_preferences pref;
    const char *env;
    int res;
    LARGE_INTEGER freq;

    if (!xs_dlssg_enabled())
        return NULL;

    xs_dlssg_ensure_interop_env();

    if (!xs_dlssg_resolve_sdk_dir(sdk_dir, ARRAY_SIZE(sdk_dir)))
    {
        WARN("XS_DLSSG=1 requested but XS_STREAMLINE_DIR is not set; falling back to native present.\n");
        return NULL;
    }

    s = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s) return NULL;
    InitializeCriticalSection(&s->lock);
    s->active_mv_slot = -1;
    s->active_hl_slot = -1;
    s->requested_gen = xs_dlssg_parse_requested_gen();
    s->debug = (env = XS_GETENV("XS_DLSSG_DEBUG")) && strcmp(env, "0");
    s->depth_inverted = !((env = XS_GETENV("XS_DLSSG_DEPTH_INV")) && !strcmp(env, "0"));

    /* Default GTA VI Scarlett producer tags (overridable for other builds) */
    env = XS_GETENV("XS_DLSSG_MV_SHADER");
    s->mv_shader_tag = (env && env[0]) ? (UINT32)strtoul(env, NULL, 16) : 0x3c3bda65u;
    env = XS_GETENV("XS_DLSSG_HUDLESS_VS");
    s->hl_vs_tag = (env && env[0]) ? (UINT32)strtoul(env, NULL, 16) : 0x8f6d2091u;
    env = XS_GETENV("XS_DLSSG_HUDLESS_PS");
    s->hl_ps_tag = (env && env[0]) ? (UINT32)strtoul(env, NULL, 16) : 0xd5925b1au;

    s->mv_scale_x = 1.0f;
    s->mv_scale_y = 1.0f;
    env = XS_GETENV("XS_DLSSG_MV_SCALE_SIGN");
    if (env && env[0])
    {
        float sign = (float)atof(env);
        if (sign != 0.0f)
        {
            s->mv_scale_x = sign;
            s->mv_scale_y = sign;
        }
    }

    QueryPerformanceFrequency(&freq);
    s->qpc_freq = freq.QuadPart ? freq.QuadPart : 10000000ll;
    s->fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    _snwprintf(dll_path, ARRAY_SIZE(dll_path), L"%s\\sl.interposer.dll", sdk_dir);
    dll_path[ARRAY_SIZE(dll_path) - 1] = 0;

    s->sl_mod = LoadLibraryExW(dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!s->sl_mod)
    {
        WARN("XS_DLSSG: LoadLibraryExW(%s) failed err=%lu; falling back to native present.\n",
                wine_dbgstr_w(dll_path), GetLastError());
        goto fail;
    }

#define LOAD_SL_FN(fn) do { \
    s->fn = (pfn_##fn)GetProcAddress(s->sl_mod, #fn); \
    if (!s->fn) { WARN("XS_DLSSG: missing export %s\n", #fn); goto fail; } \
} while (0)
    LOAD_SL_FN(slInit);
    LOAD_SL_FN(slShutdown);
    LOAD_SL_FN(slIsFeatureSupported);
    LOAD_SL_FN(slSetD3DDevice);
    LOAD_SL_FN(slUpgradeInterface);
    LOAD_SL_FN(slGetNativeInterface);
    LOAD_SL_FN(slGetFeatureFunction);
    LOAD_SL_FN(slGetNewFrameToken);
    LOAD_SL_FN(slSetConstants);
    LOAD_SL_FN(slSetTagForFrame);
    LOAD_SL_FN(slFreeResources);
#undef LOAD_SL_FN

    memset(&pref, 0, sizeof(pref));
    pref.base.structType = SL_GUID_PREFERENCES;
    pref.base.structVersion = 1;
    pref.showConsole = 0;
    pref.logLevel = s->debug ? 2u : 1u;
    plugin_paths[0] = sdk_dir;
    pref.pathsToPlugins = plugin_paths;
    pref.numPathsToPlugins = 1;
    pref.logMessageCallback = (void *)xs_dlssg_log_cb;
    pref.flags = SL_PREF_DISABLE_CL_STATE_TRACKING
            | SL_PREF_USE_MANUAL_HOOKING
            | SL_PREF_USE_DXGI_FACTORY_PROXY
            | SL_PREF_USE_FRAME_BASED_TAGGING;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = ARRAY_SIZE(features);
    pref.applicationId = 231313132u;
    pref.engine = 0u; /* eCustom */
    pref.renderAPI = 1u; /* eD3D12 */

    res = s->slInit(&pref, SL_SDK_VERSION_2_14_16);
    if (res != 0)
    {
        WARN("XS_DLSSG: slInit returned %d; falling back to native present.\n", res);
        goto fail;
    }
    s->sl_inited = true;
    WARN("XS_DLSSG: Streamline 2.14.16 initialized (req_gen=%u mv=%08x hl=%08x/%08x depth_inv=%d mv_sign=%.2f)\n",
            s->requested_gen, s->mv_shader_tag, s->hl_vs_tag, s->hl_ps_tag,
            (int)s->depth_inverted, s->mv_scale_x);
    return s;

fail:
    if (s->sl_inited && s->slShutdown)
        s->slShutdown();
    if (s->sl_mod)
        FreeLibrary(s->sl_mod);
    if (s->fence_event)
        CloseHandle(s->fence_event);
    DeleteCriticalSection(&s->lock);
    HeapFree(GetProcessHeap(), 0, s);
    return NULL;
}

bool xs_dlssg_post_device_init(struct xs_device *dev)
{
    struct xs_dlssg_state *s;
    IDXGIFactory4 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    DXGI_ADAPTER_DESC1 desc;
    struct sl_adapter_info adapter_info;
    struct sl_viewport_handle vp;
    struct sl_dlssg_state fg_state;
    ID3D12Device *sl_dev = NULL;
    void *fn = NULL;
    int res;
    HRESULT hr;

    if (!dev || !dev->dlssg || !dev->host_dev)
        return false;
    s = dev->dlssg;

    memset(&desc, 0, sizeof(desc));
    if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory)) && factory)
    {
        if (SUCCEEDED(IDXGIFactory4_EnumAdapters1(factory, 0, &adapter)) && adapter)
        {
            IDXGIAdapter1_GetDesc1(adapter, &desc);
            IDXGIAdapter1_Release(adapter);
        }
        IDXGIFactory4_Release(factory);
    }

    memset(&adapter_info, 0, sizeof(adapter_info));
    adapter_info.base.structType = SL_GUID_ADAPTER_INFO;
    adapter_info.base.structVersion = 1;
    adapter_info.deviceLUID = (UINT8 *)&desc.AdapterLuid;
    adapter_info.deviceLUIDSizeInBytes = sizeof(desc.AdapterLuid);

    res = s->slIsFeatureSupported(SL_FEATURE_DLSS_G, &adapter_info);
    if (res != 0)
    {
        WARN("XS_DLSSG: slIsFeatureSupported(DLSS_G) returned %d on adapter %04x:%04x; disabling DLSS-G.\n",
                res, desc.VendorId, desc.DeviceId);
        goto disable;
    }

    hr = ID3D12Device2_QueryInterface(dev->host_dev, &IID_ID3D12Device, (void **)&sl_dev);
    if (FAILED(hr) || !sl_dev)
    {
        WARN("XS_DLSSG: QI ID3D12Device failed hr=%#x\n", (unsigned)hr);
        goto disable;
    }

    res = s->slSetD3DDevice(sl_dev);
    if (res != 0)
    {
        WARN("XS_DLSSG: slSetD3DDevice returned %d; disabling DLSS-G.\n", res);
        ID3D12Device_Release(sl_dev);
        goto disable;
    }

    res = s->slUpgradeInterface((void **)&sl_dev);
    if (res != 0 || !sl_dev)
    {
        WARN("XS_DLSSG: slUpgradeInterface(ID3D12Device) returned %d; disabling DLSS-G.\n", res);
        if (sl_dev) ID3D12Device_Release(sl_dev);
        goto disable;
    }
    s->sl_device = sl_dev;

    if (s->slGetFeatureFunction(SL_FEATURE_DLSS_G, "slDLSSGSetOptions", &fn) == 0)
        s->slDLSSGSetOptions = (pfn_slDLSSGSetOptions)fn;
    fn = NULL;
    if (s->slGetFeatureFunction(SL_FEATURE_DLSS_G, "slDLSSGGetState", &fn) == 0)
        s->slDLSSGGetState = (pfn_slDLSSGGetState)fn;
    fn = NULL;
    if (s->slGetFeatureFunction(SL_FEATURE_REFLEX, "slReflexSetOptions", &fn) == 0)
        s->slReflexSetOptions = (pfn_slReflexSetOptions)fn;
    fn = NULL;
    if (s->slGetFeatureFunction(SL_FEATURE_REFLEX, "slReflexSleep", &fn) == 0)
        s->slReflexSleep = (pfn_slReflexSleep)fn;
    fn = NULL;
    if (s->slGetFeatureFunction(SL_FEATURE_PCL, "slPCLSetMarker", &fn) == 0)
        s->slPCLSetMarker = (pfn_slPCLSetMarker)fn;

    if (!s->slDLSSGSetOptions || !s->slDLSSGGetState || !s->slReflexSetOptions
            || !s->slReflexSleep || !s->slPCLSetMarker)
    {
        WARN("XS_DLSSG: failed to resolve required DLSS-G/Reflex/PCL feature functions; disabling DLSS-G.\n");
        goto disable;
    }

    memset(&vp, 0, sizeof(vp));
    vp.base.structType = SL_GUID_VIEWPORT;
    vp.base.structVersion = 1;
    vp.value = 0;

    memset(&fg_state, 0, sizeof(fg_state));
    fg_state.base.structType = SL_GUID_DLSSG_STATE;
    fg_state.base.structVersion = 4;

    res = s->slDLSSGGetState(&vp, &fg_state, NULL);
    if (res != 0 || fg_state.numFramesToGenerateMax == 0)
    {
        WARN("XS_DLSSG: slDLSSGGetState returned %d status=%#x max_gen=%u; disabling DLSS-G.\n",
                res, fg_state.status, fg_state.numFramesToGenerateMax);
        goto disable;
    }

    s->max_gen = fg_state.numFramesToGenerateMax;
    if (s->requested_gen > s->max_gen)
        s->requested_gen = s->max_gen;
    s->active = true;
    WARN("XS_DLSSG: ACTIVE on %04x:%04x (gen=%u/%u, min_dim=%u, dyn_mfg=%d)\n",
            desc.VendorId, desc.DeviceId, s->requested_gen, s->max_gen,
            fg_state.minWidthOrHeight, (int)fg_state.bIsDynamicMFGSupported);
    return true;

disable:
    xs_dlssg_shutdown(dev);
    return false;
}

void xs_dlssg_shutdown(struct xs_device *dev)
{
    struct xs_dlssg_state *s;
    UINT i;

    if (!dev || !dev->dlssg)
        return;
    s = dev->dlssg;
    dev->dlssg = NULL;

    EnterCriticalSection(&s->lock);
    s->active = false;
    if (s->sl_inited && s->slFreeResources)
    {
        struct sl_viewport_handle vp = { { NULL, SL_GUID_VIEWPORT, 1 }, 0 };
        s->slFreeResources(SL_FEATURE_DLSS_G, &vp);
    }
    for (i = 0; i < XS_DLSSG_POOL_SLOTS; ++i)
    {
        xs_dlssg_release_snap_tex(&s->mv_pool[i].depth);
        xs_dlssg_release_snap_tex(&s->mv_pool[i].mvec);
        xs_dlssg_release_snap_tex(&s->hl_pool[i].hudless);
    }
    if (s->sl_queue)
    {
        ID3D12CommandQueue_Release(s->sl_queue);
        s->sl_queue = NULL;
    }
    if (s->sl_device)
    {
        ID3D12Device_Release(s->sl_device);
        s->sl_device = NULL;
    }
    LeaveCriticalSection(&s->lock);

    if (s->sl_inited && s->slShutdown)
        s->slShutdown();
    if (s->sl_mod)
        FreeLibrary(s->sl_mod);
    if (s->fence_event)
        CloseHandle(s->fence_event);
    DeleteCriticalSection(&s->lock);
    HeapFree(GetProcessHeap(), 0, s);
}

bool xs_dlssg_is_active(const struct xs_device *dev)
{
    return dev && dev->dlssg && dev->dlssg->active;
}

HRESULT xs_dlssg_create_shared_queue(struct xs_device *dev, const D3D12_COMMAND_QUEUE_DESC *desc,
        ID3D12CommandQueue **out_native_queue)
{
    struct xs_dlssg_state *s = dev ? dev->dlssg : NULL;
    ID3D12CommandQueue *sl_q = NULL;
    void *native_q = NULL;
    HRESULT hr;
    int res;

    if (!s || !s->active || !s->sl_device)
        return E_FAIL;

    hr = ID3D12Device_CreateCommandQueue(s->sl_device, desc, &IID_ID3D12CommandQueue, (void **)&sl_q);
    if (FAILED(hr) || !sl_q)
        return FAILED(hr) ? hr : E_FAIL;

    res = s->slGetNativeInterface(sl_q, &native_q);
    if (res != 0 || !native_q)
    {
        WARN("XS_DLSSG: slGetNativeInterface(ID3D12CommandQueue) returned %d; using proxy directly.\n", res);
        ID3D12CommandQueue_AddRef(sl_q);
        native_q = sl_q;
    }
    else
    {
        /* slGetNativeInterface does not always AddRef; retain an explicit ref for dev->shared_host_queue */
        ID3D12CommandQueue_AddRef((ID3D12CommandQueue *)native_q);
    }

    s->sl_queue = sl_q;
    *out_native_queue = (ID3D12CommandQueue *)native_q;
    WARN("XS_DLSSG: created Streamline shared queue proxy=%p native=%p\n", sl_q, native_q);
    return S_OK;
}

ID3D12Device *xs_dlssg_device_for_present(struct xs_device *dev)
{
    if (dev && dev->dlssg && dev->dlssg->active && dev->dlssg->sl_device)
        return dev->dlssg->sl_device;
    return (ID3D12Device *)dev->host_dev;
}

ID3D12CommandQueue *xs_dlssg_queue_for_present(struct xs_cmd_queue *q)
{
    if (q && q->dev && q->dev->dlssg && q->dev->dlssg->active && q->dev->dlssg->sl_queue
            && q->shares_host_queue)
        return q->dev->dlssg->sl_queue;
    return q->host_queue;
}

bool xs_dlssg_upgrade_factory(struct xs_device *dev, IDXGIFactory4 **factory)
{
    struct xs_dlssg_state *s = dev ? dev->dlssg : NULL;
    IDXGIFactory1 *f1 = NULL;
    IDXGIFactory4 *f4 = NULL;
    int res;
    HRESULT hr;

    if (!s || !s->active || !factory || !*factory)
        return false;

    hr = IDXGIFactory4_QueryInterface(*factory, &IID_IDXGIFactory1, (void **)&f1);
    if (FAILED(hr) || !f1)
        return false;

    res = s->slUpgradeInterface((void **)&f1);
    if (res != 0 || !f1)
    {
        WARN("XS_DLSSG: slUpgradeInterface(IDXGIFactory1) returned %d\n", res);
        if (f1) IDXGIFactory1_Release(f1);
        return false;
    }

    hr = IDXGIFactory1_QueryInterface(f1, &IID_IDXGIFactory4, (void **)&f4);
    IDXGIFactory1_Release(f1);
    if (FAILED(hr) || !f4)
        return false;

    IDXGIFactory4_Release(*factory);
    *factory = f4;
    return true;
}

void xs_dlssg_classify_pso(struct xs_pso *p)
{
    struct xs_dlssg_state *s;
    if (!p || !p->dev || !p->dev->dlssg)
        return;
    s = p->dev->dlssg;
    if (p->is_compute)
    {
        if (xs_blob_tag(&p->cs) == s->mv_shader_tag)
        {
            p->is_dlssg_mv_pso = true;
            if (s->debug) WARN("XS_DLSSG: tagged MV/Depth compute PSO %p (%08x)\n", p, s->mv_shader_tag);
        }
    }
    else
    {
        UINT32 vs_tag = xs_blob_tag(&p->vs);
        UINT32 ps_tag = xs_blob_tag(&p->ps);
        if ((s->hl_ps_tag && ps_tag == s->hl_ps_tag)
                && (!s->hl_vs_tag || vs_tag == s->hl_vs_tag))
        {
            p->is_dlssg_hudless_pso = true;
            if (s->debug) WARN("XS_DLSSG: tagged HUDLess graphics PSO %p (%08x/%08x)\n", p, vs_tag, ps_tag);
        }
    }
}

static bool xs_dlssg_is_depth_format(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return true;
        default:
            return false;
    }
}

static bool xs_dlssg_ensure_snap_tex_locked(struct xs_dlssg_state *s, struct xs_dlssg_snap_tex *t,
        ID3D12Resource *src_host)
{
    D3D12_RESOURCE_DESC src_desc, dst_desc;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource *res = NULL;
    void *native = NULL;
    HRESULT hr;

    if (!src_host || !s->sl_device)
        return false;

    src_desc = ID3D12Resource_GetDesc(src_host);
    if (src_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src_desc.Width == 0 || src_desc.Height == 0)
        return false;

    if ((src_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || xs_dlssg_is_depth_format(src_desc.Format))
        flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    if (t->sl_res && t->width == (UINT32)src_desc.Width && t->height == src_desc.Height
            && t->format == src_desc.Format && t->flags == flags)
        return true;

    xs_dlssg_release_snap_tex(t);

    memset(&hp, 0, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    memset(&dst_desc, 0, sizeof(dst_desc));
    dst_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dst_desc.Width = src_desc.Width;
    dst_desc.Height = src_desc.Height;
    dst_desc.DepthOrArraySize = 1;
    dst_desc.MipLevels = 1;
    dst_desc.Format = src_desc.Format;
    dst_desc.SampleDesc.Count = 1;
    dst_desc.SampleDesc.Quality = 0;
    dst_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    dst_desc.Flags = flags;

    hr = ID3D12Device_CreateCommittedResource(s->sl_device, &hp, D3D12_HEAP_FLAG_NONE, &dst_desc,
            XS_DLSSG_READABLE_STATE, NULL, &IID_ID3D12Resource, (void **)&res);
    if (FAILED(hr) || !res)
    {
        WARN("XS_DLSSG: CreateCommittedResource(%I64ux%u fmt=%u flags=%#x) failed hr=%#x\n",
                dst_desc.Width, dst_desc.Height, (UINT)dst_desc.Format, (UINT)dst_desc.Flags, (unsigned)hr);
        return false;
    }

    if (s->slGetNativeInterface(res, &native) == 0 && native && native != res)
    {
        ID3D12Resource_AddRef((ID3D12Resource *)native);
        t->native_res = (ID3D12Resource *)native;
    }
    else
    {
        t->native_res = res;
    }

    t->sl_res = res;
    t->width = (UINT32)src_desc.Width;
    t->height = src_desc.Height;
    t->format = src_desc.Format;
    t->flags = flags;
    return true;
}

static void xs_dlssg_copy_subresource0(ID3D12GraphicsCommandList6 *cl,
        ID3D12Resource *dst, ID3D12Resource *src, D3D12_RESOURCE_STATES src_state)
{
    D3D12_RESOURCE_BARRIER b[2];
    D3D12_TEXTURE_COPY_LOCATION dloc, sloc;
    UINT nb = 0;

    memset(b, 0, sizeof(b));
    b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[nb].Transition.pResource = dst;
    b[nb].Transition.Subresource = 0;
    b[nb].Transition.StateBefore = XS_DLSSG_READABLE_STATE;
    b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    nb++;

    if (src_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
    {
        b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[nb].Transition.pResource = src;
        b[nb].Transition.Subresource = 0;
        b[nb].Transition.StateBefore = src_state;
        b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        nb++;
    }
    ID3D12GraphicsCommandList6_ResourceBarrier(cl, nb, b);

    memset(&dloc, 0, sizeof(dloc));
    memset(&sloc, 0, sizeof(sloc));
    dloc.pResource = dst;
    dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dloc.SubresourceIndex = 0;
    sloc.pResource = src;
    sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sloc.SubresourceIndex = 0;
    ID3D12GraphicsCommandList6_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);

    nb = 0;
    b[nb].Transition.pResource = dst;
    b[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[nb].Transition.StateAfter = XS_DLSSG_READABLE_STATE;
    nb++;
    if (src_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
    {
        b[nb].Transition.pResource = src;
        b[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b[nb].Transition.StateAfter = src_state;
        nb++;
    }
    ID3D12GraphicsCommandList6_ResourceBarrier(cl, nb, b);
}

static bool xs_dlssg_fences_done(ID3D12Fence *sl_fence, UINT64 sl_val,
        ID3D12Fence *pr_fence, UINT64 pr_val, UINT32 cur_frame, UINT32 present_frame)
{
    if (sl_fence && sl_val)
    {
        if (ID3D12Fence_GetCompletedValue(sl_fence) < sl_val)
            return false;
    }
    if (pr_fence && pr_val)
    {
        if (ID3D12Fence_GetCompletedValue(pr_fence) < pr_val)
            return false;
    }
    /* Keep at least 2 presented frames of separation when fences are absent/already signaled */
    if (!sl_fence && !pr_fence && (cur_frame - present_frame) < 3u)
        return false;
    return true;
}

static void xs_dlssg_reclaim_locked(struct xs_dlssg_state *s)
{
    UINT i;
    for (i = 0; i < XS_DLSSG_POOL_SLOTS; ++i)
    {
        struct xs_dlssg_mv_slot *m = &s->mv_pool[i];
        if (m->state == XS_DLSSG_SLOT_PRESENTED
                && xs_dlssg_fences_done(m->sl_fence, m->sl_fence_val, m->pr_fence, m->pr_fence_val,
                        s->frame_index, m->present_frame))
        {
            m->sl_fence = NULL;
            m->sl_fence_val = 0;
            m->pr_fence = NULL;
            m->pr_fence_val = 0;
            m->state = XS_DLSSG_SLOT_FREE;
        }
        if (s->hl_pool[i].state == XS_DLSSG_SLOT_PRESENTED
                && xs_dlssg_fences_done(s->hl_pool[i].sl_fence, s->hl_pool[i].sl_fence_val,
                        s->hl_pool[i].pr_fence, s->hl_pool[i].pr_fence_val,
                        s->frame_index, s->hl_pool[i].present_frame))
        {
            s->hl_pool[i].sl_fence = NULL;
            s->hl_pool[i].sl_fence_val = 0;
            s->hl_pool[i].pr_fence = NULL;
            s->hl_pool[i].pr_fence_val = 0;
            s->hl_pool[i].state = XS_DLSSG_SLOT_FREE;
        }
    }
}

static INT8 xs_dlssg_alloc_mv_slot_locked(struct xs_dlssg_state *s)
{
    UINT i;
    xs_dlssg_reclaim_locked(s);
    for (i = 0; i < XS_DLSSG_POOL_SLOTS; ++i)
    {
        UINT idx = (s->mv_cursor + i) % XS_DLSSG_POOL_SLOTS;
        if (s->mv_pool[idx].state == XS_DLSSG_SLOT_FREE)
        {
            s->mv_cursor = (idx + 1u) % XS_DLSSG_POOL_SLOTS;
            s->mv_pool[idx].state = XS_DLSSG_SLOT_RECORDED;
            return (INT8)idx;
        }
    }
    s->stat_pool_full++;
    return -1;
}

static INT8 xs_dlssg_alloc_hl_slot_locked(struct xs_dlssg_state *s)
{
    UINT i;
    xs_dlssg_reclaim_locked(s);
    for (i = 0; i < XS_DLSSG_POOL_SLOTS; ++i)
    {
        UINT idx = (s->hl_cursor + i) % XS_DLSSG_POOL_SLOTS;
        if (s->hl_pool[idx].state == XS_DLSSG_SLOT_FREE)
        {
            s->hl_cursor = (idx + 1u) % XS_DLSSG_POOL_SLOTS;
            s->hl_pool[idx].state = XS_DLSSG_SLOT_RECORDED;
            return (INT8)idx;
        }
    }
    s->stat_pool_full++;
    return -1;
}

static void xs_dlssg_fifo_push(INT8 *fifo, UINT32 *head, UINT32 *count, INT8 idx,
        struct xs_dlssg_state *s, bool is_mv)
{
    /* Bound queued captures to 3 frames so loading/unpresented frames cannot build stale lag */
    while (*count >= 3u)
    {
        INT8 old = fifo[*head];
        *head = (*head + 1u) % XS_DLSSG_FIFO_CAP;
        (*count)--;
        if (old >= 0 && (UINT)old < XS_DLSSG_POOL_SLOTS)
        {
            if (is_mv) s->mv_pool[old].state = XS_DLSSG_SLOT_FREE;
            else       s->hl_pool[old].state = XS_DLSSG_SLOT_FREE;
        }
        s->stat_fifo_drop++;
    }
    fifo[(*head + *count) % XS_DLSSG_FIFO_CAP] = idx;
    (*count)++;
}

static INT8 xs_dlssg_fifo_pop(INT8 *fifo, UINT32 *head, UINT32 *count)
{
    INT8 idx;
    if (!*count) return -1;
    idx = fifo[*head];
    *head = (*head + 1u) % XS_DLSSG_FIFO_CAP;
    (*count)--;
    return idx;
}

void xs_dlssg_on_mv_dispatch(struct xs_cmd_list *cl)
{
    struct xs_dlssg_state *s;
    struct xs_desc_heap *h;
    struct xs_resource *depth_res = NULL, *mvec_res = NULL;
    UINT32 base;
    INT8 idx;
    struct xs_dlssg_mv_slot *slot;
    static LONG dbg_logged;

    if (!cl || !cl->dev || !cl->dev->dlssg || !cl->host_cl || !cl->host_recording)
        return;
    s = cl->dev->dlssg;
    if (!s->active)
        return;

    /* 3c3bda65 binds t1+0 (depth) and t1+1 (RG16F motion vectors) in compute root table 1 */
    h = cl->cmp_tbl_heap[1] ? cl->cmp_tbl_heap[1] : cl->bound_srv_heap;
    base = cl->cmp_tbl_heap[1] ? cl->cmp_tbl_idx[1] : cl->dbg_cmp_tbl_idx[1];
    if (!h || !h->entries || base + 2 > h->desc.NumDescriptors)
        return;

    depth_res = h->entries[base + 0].res;
    mvec_res  = h->entries[base + 1].res;
    if (!depth_res || !depth_res->host_res || !mvec_res || !mvec_res->host_res)
        return;
    if (depth_res->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || mvec_res->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return;

    EnterCriticalSection(&s->lock);
    idx = cl->host_recording->dlssg_mv_slot;
    if (idx < 0 || (UINT)idx >= XS_DLSSG_POOL_SLOTS || s->mv_pool[idx].state != XS_DLSSG_SLOT_RECORDED)
    {
        idx = xs_dlssg_alloc_mv_slot_locked(s);
        if (idx < 0)
        {
            LeaveCriticalSection(&s->lock);
            return;
        }
        cl->host_recording->dlssg_mv_slot = idx;
    }
    slot = &s->mv_pool[idx];
    if (xs_dlssg_ensure_snap_tex_locked(s, &slot->depth, depth_res->host_res)
            && xs_dlssg_ensure_snap_tex_locked(s, &slot->mvec, mvec_res->host_res))
    {
        xs_dlssg_copy_subresource0(cl->host_cl, slot->depth.native_res, depth_res->host_res,
                depth_res->current_state);
        xs_dlssg_copy_subresource0(cl->host_cl, slot->mvec.native_res, mvec_res->host_res,
                mvec_res->current_state);

        if (s->debug && InterlockedIncrement(&dbg_logged) <= 5)
            WARN("XS_DLSSG: captured MV/Depth slot=%d depth=%ux%u(fmt=%u st=%#x) mv=%ux%u(fmt=%u st=%#x)\n",
                    (int)idx, slot->depth.width, slot->depth.height, (UINT)slot->depth.format,
                    (UINT)depth_res->current_state, slot->mvec.width, slot->mvec.height,
                    (UINT)slot->mvec.format, (UINT)mvec_res->current_state);
    }
    else
    {
        slot->state = XS_DLSSG_SLOT_FREE;
        cl->host_recording->dlssg_mv_slot = -1;
    }
    LeaveCriticalSection(&s->lock);
}

void xs_dlssg_on_hudless_draw(struct xs_cmd_list *cl)
{
    struct xs_dlssg_state *s;
    struct xs_resource *rt0;
    INT8 idx;
    struct xs_dlssg_hl_slot *slot;
    static LONG dbg_logged;

    if (!cl || !cl->dev || !cl->dev->dlssg || !cl->host_cl || !cl->host_recording)
        return;
    s = cl->dev->dlssg;
    if (!s->active)
        return;

    rt0 = cl->dlssg_rt0;
    if (!rt0 || !rt0->host_res || rt0->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || rt0->desc.Width < 1280 || rt0->desc.Height < 720)
        return;

    EnterCriticalSection(&s->lock);
    idx = cl->host_recording->dlssg_hl_slot;
    if (idx < 0 || (UINT)idx >= XS_DLSSG_POOL_SLOTS || s->hl_pool[idx].state != XS_DLSSG_SLOT_RECORDED)
    {
        idx = xs_dlssg_alloc_hl_slot_locked(s);
        if (idx < 0)
        {
            LeaveCriticalSection(&s->lock);
            return;
        }
        cl->host_recording->dlssg_hl_slot = idx;
    }
    slot = &s->hl_pool[idx];
    if (xs_dlssg_ensure_snap_tex_locked(s, &slot->hudless, rt0->host_res))
    {
        /* rt0 is currently bound as RTV on cl->host_cl -> state is RENDER_TARGET */
        xs_dlssg_copy_subresource0(cl->host_cl, slot->hudless.native_res, rt0->host_res,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (s->debug && InterlockedIncrement(&dbg_logged) <= 5)
            WARN("XS_DLSSG: captured HUDLess slot=%d %ux%u(fmt=%u)\n",
                    (int)idx, slot->hudless.width, slot->hudless.height, (UINT)slot->hudless.format);
    }
    else
    {
        slot->state = XS_DLSSG_SLOT_FREE;
        cl->host_recording->dlssg_hl_slot = -1;
    }
    LeaveCriticalSection(&s->lock);
}

void xs_dlssg_on_recording_submitted(struct xs_device *dev, struct xs_host_list *rec)
{
    struct xs_dlssg_state *s;
    INT8 mv_idx, hl_idx;

    if (!dev || !dev->dlssg || !rec)
        return;
    if (rec->dlssg_mv_slot < 0 && rec->dlssg_hl_slot < 0)
        return;
    s = dev->dlssg;
    if (!s->active)
        return;

    EnterCriticalSection(&s->lock);
    mv_idx = rec->dlssg_mv_slot;
    hl_idx = rec->dlssg_hl_slot;
    rec->dlssg_mv_slot = -1;
    rec->dlssg_hl_slot = -1;

    if (mv_idx >= 0 && (UINT)mv_idx < XS_DLSSG_POOL_SLOTS && s->mv_pool[mv_idx].state == XS_DLSSG_SLOT_RECORDED)
    {
        s->mv_pool[mv_idx].state = XS_DLSSG_SLOT_SUBMITTED;
        xs_dlssg_fifo_push(s->mv_fifo, &s->mv_fifo_head, &s->mv_fifo_count, mv_idx, s, true);
    }
    if (hl_idx >= 0 && (UINT)hl_idx < XS_DLSSG_POOL_SLOTS && s->hl_pool[hl_idx].state == XS_DLSSG_SLOT_RECORDED)
    {
        s->hl_pool[hl_idx].state = XS_DLSSG_SLOT_SUBMITTED;
        xs_dlssg_fifo_push(s->hl_fifo, &s->hl_fifo_head, &s->hl_fifo_count, hl_idx, s, false);
    }
    LeaveCriticalSection(&s->lock);
}

void xs_dlssg_on_recording_reset(struct xs_device *dev, struct xs_host_list *rec)
{
    struct xs_dlssg_state *s;
    INT8 mv_idx, hl_idx;

    if (!dev || !dev->dlssg || !rec)
        return;
    if (rec->dlssg_mv_slot < 0 && rec->dlssg_hl_slot < 0)
        return;
    s = dev->dlssg;

    EnterCriticalSection(&s->lock);
    mv_idx = rec->dlssg_mv_slot;
    hl_idx = rec->dlssg_hl_slot;
    rec->dlssg_mv_slot = -1;
    rec->dlssg_hl_slot = -1;

    if (mv_idx >= 0 && (UINT)mv_idx < XS_DLSSG_POOL_SLOTS && s->mv_pool[mv_idx].state == XS_DLSSG_SLOT_RECORDED)
        s->mv_pool[mv_idx].state = XS_DLSSG_SLOT_FREE;
    if (hl_idx >= 0 && (UINT)hl_idx < XS_DLSSG_POOL_SLOTS && s->hl_pool[hl_idx].state == XS_DLSSG_SLOT_RECORDED)
        s->hl_pool[hl_idx].state = XS_DLSSG_SLOT_FREE;
    LeaveCriticalSection(&s->lock);
}

static void xs_dlssg_fill_sl_resource(struct sl_resource *r, const struct xs_dlssg_snap_tex *t)
{
    r->base.structType = SL_GUID_RESOURCE;
    r->base.structVersion = 1;
    r->type = SL_RES_TEX2D;
    r->native = t->sl_res;
    r->state = XS_DLSSG_READABLE_STATE;
    r->width = t->width;
    r->height = t->height;
    r->nativeFormat = (UINT32)t->format;
    r->mipLevels = 1;
    r->arrayLayers = 1;
    r->flags = (UINT32)t->flags;
}

static void xs_dlssg_build_projection(float view_to_clip[16], float clip_to_view[16],
        float near_z, float far_z, float fov_y, float aspect, bool depth_inverted)
{
    float sy = 1.0f / tanf(fov_y * 0.5f);
    float sx = sy / (aspect > 0.01f ? aspect : (16.0f / 9.0f));
    float a, b;

    memset(view_to_clip, 0, 16 * sizeof(float));
    memset(clip_to_view, 0, 16 * sizeof(float));
    if (depth_inverted)
    {
        a = near_z / (far_z - near_z);
        b = (near_z * far_z) / (far_z - near_z);
    }
    else
    {
        a = far_z / (near_z - far_z);
        b = (near_z * far_z) / (near_z - far_z);
    }
    /* Row-major RH perspective matching Darner/OceanDrive convention */
    view_to_clip[0]  = sx;
    view_to_clip[5]  = sy;
    view_to_clip[10] = a;
    view_to_clip[11] = -1.0f;
    view_to_clip[14] = b;

    clip_to_view[0]  = 1.0f / sx;
    clip_to_view[5]  = 1.0f / sy;
    clip_to_view[11] = 1.0f / b;
    clip_to_view[14] = -1.0f;
    clip_to_view[15] = a / b;
}

void xs_dlssg_pre_present(struct xs_cmd_queue *q, ID3D12GraphicsCommandList *present_cl,
        UINT32 color_w, UINT32 color_h, DXGI_FORMAT color_fmt)
{
    struct xs_dlssg_state *s;
    struct xs_dlssg_mv_slot *mv_slot = NULL;
    struct xs_dlssg_hl_slot *hl_slot = NULL;
    INT8 mv_idx = -1, hl_idx = -1;
    struct sl_viewport_handle vp;
    struct sl_constants consts;
    struct sl_dlssg_options fg_opts;
    struct sl_resource sl_res[3];
    struct sl_resource_tag tags[3];
    UINT32 ntags = 0;
    UINT32 frame_id;
    void *token = NULL;
    bool want_fg, need_reset, in_3d;
    LARGE_INTEGER now;
    double gap_ms = 0.0;
    float aspect;
    int r;

    if (!q || !q->dev || !q->dev->dlssg || !q->dev->dlssg->active)
        return;
    s = q->dev->dlssg;

    EnterCriticalSection(&s->lock);
    xs_dlssg_reclaim_locked(s);

    in_3d = (q->dev->in_3d_world != 0) && color_w >= 640 && color_h >= 360;
    if (in_3d)
    {
        mv_idx = xs_dlssg_fifo_pop(s->mv_fifo, &s->mv_fifo_head, &s->mv_fifo_count);
        hl_idx = xs_dlssg_fifo_pop(s->hl_fifo, &s->hl_fifo_head, &s->hl_fifo_count);
        if (mv_idx >= 0 && (UINT)mv_idx < XS_DLSSG_POOL_SLOTS && s->mv_pool[mv_idx].depth.sl_res
                && s->mv_pool[mv_idx].mvec.sl_res)
        {
            mv_slot = &s->mv_pool[mv_idx];
            s->missed_mv_frames = 0;
        }
        else
        {
            if (mv_idx >= 0 && (UINT)mv_idx < XS_DLSSG_POOL_SLOTS)
                s->mv_pool[mv_idx].state = XS_DLSSG_SLOT_FREE;
            mv_idx = -1;
            if (s->fg_currently_on) s->stat_mv_miss++;
        }
        if (hl_idx >= 0 && (UINT)hl_idx < XS_DLSSG_POOL_SLOTS && s->hl_pool[hl_idx].hudless.sl_res)
        {
            hl_slot = &s->hl_pool[hl_idx];
        }
        else
        {
            if (hl_idx >= 0 && (UINT)hl_idx < XS_DLSSG_POOL_SLOTS)
                s->hl_pool[hl_idx].state = XS_DLSSG_SLOT_FREE;
            hl_idx = -1;
            if (s->fg_currently_on) s->stat_hl_miss++;
        }
    }
    else
    {
        /* Outside 3D (menus/loading): drain any leftover captures cleanly */
        while (s->mv_fifo_count)
        {
            INT8 drop = xs_dlssg_fifo_pop(s->mv_fifo, &s->mv_fifo_head, &s->mv_fifo_count);
            if (drop >= 0 && (UINT)drop < XS_DLSSG_POOL_SLOTS)
                s->mv_pool[drop].state = XS_DLSSG_SLOT_FREE;
        }
        while (s->hl_fifo_count)
        {
            INT8 drop = xs_dlssg_fifo_pop(s->hl_fifo, &s->hl_fifo_head, &s->hl_fifo_count);
            if (drop >= 0 && (UINT)drop < XS_DLSSG_POOL_SLOTS)
                s->hl_pool[drop].state = XS_DLSSG_SLOT_FREE;
        }
        s->missed_mv_frames = 0;
    }

    s->active_mv_slot = mv_idx;
    s->active_hl_slot = hl_idx;

    if (!s->reflex_configured)
    {
        struct sl_reflex_options ro;
        memset(&ro, 0, sizeof(ro));
        ro.base.structType = SL_GUID_REFLEX_OPTIONS;
        ro.base.structVersion = 1;
        ro.mode = SL_REFLEX_MODE_LOW_LATENCY;
        r = s->slReflexSetOptions(&ro);
        s->reflex_configured = true;
        WARN("XS_DLSSG: slReflexSetOptions(eLowLatency) returned %d\n", r);
    }

    frame_id = s->frame_index++;
    if (s->slGetNewFrameToken(&token, &frame_id) != 0 || !token)
    {
        s->cur_token = NULL;
        LeaveCriticalSection(&s->lock);
        return;
    }
    s->cur_token = token;

    s->slReflexSleep(token);
    s->slPCLSetMarker(SL_PCL_SIMULATION_START, token);

    QueryPerformanceCounter(&now);
    if (s->last_present_qpc)
        gap_ms = (double)(now.QuadPart - s->last_present_qpc) * 1000.0 / (double)s->qpc_freq;
    s->last_present_qpc = now.QuadPart;

    /* Hold DLSS-G stably ON across a transient 1-2 frame MV gap inside 3D to avoid
     * mode=OFF/ON thrashing and Streamline sync/async present mutex skips. */
    if (in_3d && mv_slot)
    {
        want_fg = true;
    }
    else if (in_3d && s->fg_currently_on && s->missed_mv_frames < 3u)
    {
        s->missed_mv_frames++;
        want_fg = true;
    }
    else
    {
        want_fg = false;
    }
    need_reset = (!s->prev_fg_on && want_fg) || (gap_ms > 500.0) || (want_fg && !mv_slot);

    memset(&vp, 0, sizeof(vp));
    vp.base.structType = SL_GUID_VIEWPORT;
    vp.base.structVersion = 1;
    vp.value = 0;

    aspect = color_h ? ((float)color_w / (float)color_h) : (16.0f / 9.0f);

    /* Populate sl::Constants */
    memset(&consts, 0, sizeof(consts));
    consts.base.structType = SL_GUID_CONSTANTS;
    consts.base.structVersion = 2;
    xs_dlssg_build_projection(consts.cameraViewToClip, consts.clipToCameraView,
            0.1f, 10000.0f, 1.04719755f, aspect, s->depth_inverted);
    consts.clipToLensClip[0] = consts.clipToLensClip[5] = consts.clipToLensClip[10] = consts.clipToLensClip[15] = 1.0f;
    consts.clipToPrevClip[0] = consts.clipToPrevClip[5] = consts.clipToPrevClip[10] = consts.clipToPrevClip[15] = 1.0f;
    consts.prevClipToClip[0] = consts.prevClipToClip[5] = consts.prevClipToClip[10] = consts.prevClipToClip[15] = 1.0f;
    consts.jitterOffset[0] = 0.0f;
    consts.jitterOffset[1] = 0.0f;
    if (mv_slot && mv_slot->mvec.width && mv_slot->mvec.height)
    {
        consts.mvecScale[0] = s->mv_scale_x / (float)mv_slot->mvec.width;
        consts.mvecScale[1] = s->mv_scale_y / (float)mv_slot->mvec.height;
    }
    else
    {
        consts.mvecScale[0] = 1.0f;
        consts.mvecScale[1] = 1.0f;
    }
    consts.cameraPinholeOffset[0] = 0.0f;
    consts.cameraPinholeOffset[1] = 0.0f;
    consts.cameraPos[0] = consts.cameraPos[1] = consts.cameraPos[2] = 0.0f;
    consts.cameraUp[0] = 0.0f;    consts.cameraUp[1] = 1.0f;    consts.cameraUp[2] = 0.0f;
    consts.cameraRight[0] = 1.0f; consts.cameraRight[1] = 0.0f; consts.cameraRight[2] = 0.0f;
    consts.cameraFwd[0] = 0.0f;   consts.cameraFwd[1] = 0.0f;   consts.cameraFwd[2] = 1.0f;
    consts.cameraNear = 0.1f;
    consts.cameraFar = 10000.0f;
    consts.cameraFOV = 1.04719755f;
    consts.cameraAspectRatio = aspect;
    consts.motionVectorsInvalidValue = SL_INVALID_FLOAT;
    consts.depthInverted = s->depth_inverted ? SL_BOOL_TRUE : SL_BOOL_FALSE;
    consts.cameraMotionIncluded = SL_BOOL_TRUE;
    consts.motionVectors3D = SL_BOOL_FALSE;
    consts.reset = need_reset ? SL_BOOL_TRUE : SL_BOOL_FALSE;
    consts.orthographicProjection = SL_BOOL_FALSE;
    consts.motionVectorsDilated = SL_BOOL_FALSE;
    consts.motionVectorsJittered = SL_BOOL_FALSE;
    consts.minRelativeLinearDepthObjectSeparation = 40.0f;

    s->slSetConstants(&consts, token, &vp);
    s->slPCLSetMarker(SL_PCL_SIMULATION_END, token);
    s->slPCLSetMarker(SL_PCL_RENDER_SUBMIT_START, token);

    if (want_fg != s->fg_currently_on || frame_id == 0)
    {
        memset(&fg_opts, 0, sizeof(fg_opts));
        fg_opts.base.structType = SL_GUID_DLSSG_OPTIONS;
        fg_opts.base.structVersion = 5;
        fg_opts.mode = want_fg ? SL_DLSSG_MODE_ON : SL_DLSSG_MODE_OFF;
        fg_opts.numFramesToGenerate = s->requested_gen;
        fg_opts.flags = SL_DLSSG_FLAG_RETAIN_RESOURCES_WHEN_OFF;
        fg_opts.numBackBuffers = ARRAY_SIZE(q->present_slots);
        fg_opts.colorWidth = color_w;
        fg_opts.colorHeight = color_h;
        fg_opts.colorBufferFormat = (UINT32)color_fmt;
        if (mv_slot)
        {
            fg_opts.mvecDepthWidth = mv_slot->depth.width;
            fg_opts.mvecDepthHeight = mv_slot->depth.height;
            fg_opts.depthBufferFormat = (UINT32)mv_slot->depth.format;
            fg_opts.mvecBufferFormat = (UINT32)mv_slot->mvec.format;
        }
        if (hl_slot)
            fg_opts.hudLessBufferFormat = (UINT32)hl_slot->hudless.format;
        fg_opts.bReserved15 = SL_BOOL_INVALID;
        fg_opts.enableUserInterfaceRecomposition = SL_BOOL_FALSE;

        r = s->slDLSSGSetOptions(&vp, &fg_opts);
        WARN("XS_DLSSG: slDLSSGSetOptions(mode=%s gen=%u color=%ux%u mv=%ux%u hl=%d) -> %d\n",
                want_fg ? "ON" : "OFF", s->requested_gen, color_w, color_h,
                mv_slot ? mv_slot->mvec.width : 0u, mv_slot ? mv_slot->mvec.height : 0u,
                hl_slot ? 1 : 0, r);
        s->fg_currently_on = want_fg;
    }

    if (want_fg)
    {
        memset(sl_res, 0, sizeof(sl_res));
        memset(tags, 0, sizeof(tags));

        if (mv_slot)
        {
            xs_dlssg_fill_sl_resource(&sl_res[ntags], &mv_slot->depth);
            tags[ntags].base.structType = SL_GUID_RESOURCE_TAG;
            tags[ntags].base.structVersion = 1;
            tags[ntags].resource = &sl_res[ntags];
            tags[ntags].type = SL_BUF_DEPTH;
            tags[ntags].lifecycle = SL_LIFE_VALID_UNTIL_PRESENT;
            tags[ntags].extent.width = mv_slot->depth.width;
            tags[ntags].extent.height = mv_slot->depth.height;
            ntags++;

            xs_dlssg_fill_sl_resource(&sl_res[ntags], &mv_slot->mvec);
            tags[ntags].base.structType = SL_GUID_RESOURCE_TAG;
            tags[ntags].base.structVersion = 1;
            tags[ntags].resource = &sl_res[ntags];
            tags[ntags].type = SL_BUF_MOTION_VECTORS;
            tags[ntags].lifecycle = SL_LIFE_VALID_UNTIL_PRESENT;
            tags[ntags].extent.width = mv_slot->mvec.width;
            tags[ntags].extent.height = mv_slot->mvec.height;
            ntags++;
        }
        if (hl_slot)
        {
            xs_dlssg_fill_sl_resource(&sl_res[ntags], &hl_slot->hudless);
            tags[ntags].base.structType = SL_GUID_RESOURCE_TAG;
            tags[ntags].base.structVersion = 1;
            tags[ntags].resource = &sl_res[ntags];
            tags[ntags].type = SL_BUF_HUDLESS_COLOR;
            tags[ntags].lifecycle = SL_LIFE_VALID_UNTIL_PRESENT;
            tags[ntags].extent.width = hl_slot->hudless.width;
            tags[ntags].extent.height = hl_slot->hudless.height;
            ntags++;
        }

        if (ntags)
        {
            r = s->slSetTagForFrame(token, &vp, tags, ntags, present_cl);
            if (r != 0)
                WARN("XS_DLSSG: slSetTagForFrame(ntags=%u) returned %d\n", ntags, r);
        }
    }

    s->prev_fg_on = want_fg;
    LeaveCriticalSection(&s->lock);
}

void xs_dlssg_before_swapchain_present(struct xs_cmd_queue *q)
{
    struct xs_dlssg_state *s;
    if (!q || !q->dev || !q->dev->dlssg || !q->dev->dlssg->active)
        return;
    s = q->dev->dlssg;
    if (s->cur_token)
    {
        s->slPCLSetMarker(SL_PCL_RENDER_SUBMIT_END, s->cur_token);
        s->slPCLSetMarker(SL_PCL_PRESENT_START, s->cur_token);
    }
}

void xs_dlssg_post_present(struct xs_cmd_queue *q)
{
    struct xs_dlssg_state *s;
    struct sl_viewport_handle vp;
    struct sl_dlssg_state fg_state;
    ID3D12Fence *sl_fence = NULL;
    UINT64 sl_fence_val = 0;
    int r;

    if (!q || !q->dev || !q->dev->dlssg || !q->dev->dlssg->active)
        return;
    s = q->dev->dlssg;

    EnterCriticalSection(&s->lock);
    if (s->cur_token)
    {
        s->slPCLSetMarker(SL_PCL_PRESENT_END, s->cur_token);
        s->cur_token = NULL;
    }

    memset(&vp, 0, sizeof(vp));
    vp.base.structType = SL_GUID_VIEWPORT;
    vp.base.structVersion = 1;
    vp.value = 0;

    memset(&fg_state, 0, sizeof(fg_state));
    fg_state.base.structType = SL_GUID_DLSSG_STATE;
    fg_state.base.structVersion = 4;

    r = s->slDLSSGGetState(&vp, &fg_state, NULL);
    if (r == 0)
    {
        sl_fence = (ID3D12Fence *)fg_state.inputsProcessingCompletionFence;
        sl_fence_val = fg_state.lastPresentInputsProcessingCompletionFenceValue;
        s->stat_real_frames++;
        s->stat_presented_total += fg_state.numFramesActuallyPresented;
        __atomic_store_n(&s->last_presented,
                (s->fg_currently_on && fg_state.status == 0 && fg_state.numFramesActuallyPresented > 1u)
                        ? fg_state.numFramesActuallyPresented : 1u,
                __ATOMIC_RELAXED);

        if (fg_state.status != s->last_status || (s->stat_real_frames % 60ull) == 0ull
                || (s->fg_currently_on && (s->debug ? (s->stat_real_frames % 5ull) == 0ull : s->stat_real_frames <= 10)))
        {
            WARN("DLSSG_STAT f=%I64u fg=%d status=%#x presented=%u total_pres=%I64u/%I64u mv_q=%u hl_q=%u miss=%I64u/%I64u full=%I64u drop=%I64u max_gen=%u\n",
                    q->present_count, (int)s->fg_currently_on, fg_state.status,
                    fg_state.numFramesActuallyPresented, s->stat_presented_total, s->stat_real_frames,
                    s->mv_fifo_count, s->hl_fifo_count, s->stat_mv_miss, s->stat_hl_miss,
                    s->stat_pool_full, s->stat_fifo_drop, fg_state.numFramesToGenerateMax);
            s->last_status = fg_state.status;
        }
    }

    if (s->active_mv_slot >= 0 && (UINT)s->active_mv_slot < XS_DLSSG_POOL_SLOTS)
    {
        struct xs_dlssg_mv_slot *m = &s->mv_pool[s->active_mv_slot];
        m->sl_fence = sl_fence;
        m->sl_fence_val = sl_fence_val;
        m->pr_fence = q->present_fence;
        m->pr_fence_val = q->present_fence_val;
        m->present_frame = s->frame_index;
        m->state = XS_DLSSG_SLOT_PRESENTED;
        s->active_mv_slot = -1;
    }
    if (s->active_hl_slot >= 0 && (UINT)s->active_hl_slot < XS_DLSSG_POOL_SLOTS)
    {
        struct xs_dlssg_hl_slot *h = &s->hl_pool[s->active_hl_slot];
        h->sl_fence = sl_fence;
        h->sl_fence_val = sl_fence_val;
        h->pr_fence = q->present_fence;
        h->pr_fence_val = q->present_fence_val;
        h->present_frame = s->frame_index;
        h->state = XS_DLSSG_SLOT_PRESENTED;
        s->active_hl_slot = -1;
    }
    LeaveCriticalSection(&s->lock);
}

UINT32 xs_dlssg_get_hud_mult(const struct xs_device *dev)
{
    if (!dev || !dev->dlssg || !dev->dlssg->active)
        return 1u;
    return __atomic_load_n(&dev->dlssg->last_presented, __ATOMIC_RELAXED) > 1u
            ? __atomic_load_n(&dev->dlssg->last_presented, __ATOMIC_RELAXED) : 1u;
}
