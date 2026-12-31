/*
 * Xbox Series X|S Direct3D 12 Monolithic 2.4 Runtime (d3d12_xs.dll) - Internal Header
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

#ifndef __WINE_D3D12_XS_PRIVATE_H
#define __WINE_D3D12_XS_PRIVATE_H

#define COBJMACROS
#define CINTERFACE
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wingdi.h"
#include "winuser.h"
#include "objbase.h"
#include "d3d12.h"
#include "dxgi1_4.h"
#include "wine/d3d12_private.h"
#include "wine/debug.h"
#include "wine/gameos_memory.h"
#include "screen_light.h"
#include "pso_queue.h"

/* The environment does not change while the title runs, and getenv() compares every variable of the block on
 * each call, which draws, binds and submissions paid for every debug switch they test. Each call site reads it
 * once. */
#define XS_GETENV(name) __extension__ ({ \
        static const char *xs_env_value_; \
        static LONG xs_env_read_; \
        if (!__atomic_load_n(&xs_env_read_, __ATOMIC_ACQUIRE)) \
        { \
            xs_env_value_ = getenv(name); \
            __atomic_store_n(&xs_env_read_, 1, __ATOMIC_RELEASE); \
        } \
        xs_env_value_; })

/* Scarlett Monolithic 2.4 Descriptor Increments */
#define XS_DESC_INC_CBV_SRV_UAV 32u
#define XS_DESC_INC_SAMPLER     16u
#define XS_DESC_INC_RTV         112u
#define XS_DESC_INC_DSV         128u

void xs_rt_init_builder(void);

static inline bool xs_hw_rt_requested(void)
{
    const char *option = XS_GETENV("XS_HW_RT");
    return option && !strcmp(option, "1");
}

static inline bool xs_rt_stats(void)
{
    return xs_hw_rt_requested() && XS_GETENV("XS_RT_STATS")
            && !XS_GETENV("XS_DIAG_TAGS") && !XS_GETENV("XS_NULL_PAGE_PROBE");
}

static inline bool xs_host_has_inline_sampler_slots(ID3D12Device2 *device)
{
    BOOL supported = FALSE;
    return SUCCEEDED(ID3D12Device2_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SCARLETT_INLINE_SAMPLERS,
            &supported, sizeof(supported))) && supported;
}

static inline bool xs_host_has_image_atomic64(ID3D12Device2 *device)
{
    BOOL supported = FALSE;
    return device && SUCCEEDED(ID3D12Device2_CheckFeatureSupport(device, WINE_D3D12_FEATURE_IMAGE_ATOMIC_INT64,
            &supported, sizeof(supported))) && supported;
}

struct xs_inline_sampler
{
    UINT32 word0, word2, word3;
};

extern const struct xs_inline_sampler xs_inline_samplers[];
D3D12_TEXTURE_ADDRESS_MODE xs_gfx10_sampler_address_mode(UINT32 clamp_bits);

/* Scarlett Root Signature Xbox-only high flag bits (must be stripped for PC host) */
#define XS_ROOT_SIG_XBOX_FLAG_MASK 0xff000000u

/* Scarlett Resource Xbox-only flag bits (must be stripped for PC host) */
#define XS_RESOURCE_XBOX_FLAG_MASK 0xfff00000u

/* Scarlett Virtual Memory Range */
#define XS_GPU_VA_MIN 0x0000000080000000ull
#define XS_GPU_VA_MAX 0x0000010000000000ull

/* Scarlett hardware configurations */
#define XS_HW_VERSION_LOCKHART 4u
#define XS_HW_VERSION_ANACONDA 5u
#define XS_GPU_FREQ_LOCKHART_HZ 1565000000ull
#define XS_GPU_FREQ_HZ         1825000000ull

/* Common Scarlett Monolithic IGraphicsUnknown prefix (0x10 bytes) */
struct xs_unknown_hdr
{
    const void *m_pFunction;
    UINT32      m_Flags;
    LONG        m_RefCount;
};
C_ASSERT(sizeof(struct xs_unknown_hdr) == 0x10);

/* Private data entry */
struct xs_priv_entry
{
    GUID                  guid;
    UINT                  size;
    void                 *data;
    bool                  is_iface;
    struct xs_priv_entry *next;
};

struct xs_priv_store
{
    CRITICAL_SECTION      lock;
    struct xs_priv_entry *head;
};

void    xs_priv_init(struct xs_priv_store *s);
void    xs_priv_destroy(struct xs_priv_store *s);
HRESULT xs_priv_get(struct xs_priv_store *s, REFGUID guid, UINT *size, void *data);
HRESULT xs_priv_set(struct xs_priv_store *s, REFGUID guid, UINT size, const void *data);
HRESULT xs_priv_set_iface(struct xs_priv_store *s, REFGUID guid, const IUnknown *iface);

/* Forward declarations */
struct xs_device;
struct xs_rt_state;
struct xs_rt_work;
struct xs_retire_window
{
    UINT64 serial, handed_off, submitted, completed;
    UINT32 delayed_cpu, delayed_gpu;
};
void xs_rt_submit(struct xs_rt_work *work, UINT64 epoch);
void xs_rt_discard(struct xs_rt_work *work);
void xs_rt_retire(struct xs_device *dev, const struct xs_retire_window *window);
void xs_rt_destroy(struct xs_device *dev);
UINT64 xs_rt_borrow_scratch(struct xs_device *dev, UINT64 *lease);
void xs_rt_return_scratch(struct xs_device *dev, UINT64 *lease);
UINT xs_rt_view_id(struct xs_device *dev, UINT64 guest);
UINT xs_rt_refresh_views(struct xs_device *dev, UINT32 *values, UINT64 *generation);
struct xs_resource;
struct xs_heap;
struct xs_desc_heap;
struct xs_root_sig;
struct xs_pso;
struct xs_fence;
struct xs_cmd_alloc;
struct xs_cmd_list;
void xs_cl_record_va_u64(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 value);
void xs_cl_prepare_as(struct xs_cmd_list *cl);
struct xs_cmd_queue;
struct xs_query_heap;
struct xs_cmd_sig;
struct xs_state_obj;

/* Xbox-specific ABI structs */
typedef struct D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION
{
    UINT32 Flags;
    UINT32 PageTableMemory4MBPageCount;
    UINT32 FrameBufferPreserveMemorySizeBytes;
    UINT32 Reserved;
    UINT64 MinimumValidGraphicsAddress;
    UINT64 MaximumValidGraphicsAddress;
} D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION;
C_ASSERT(sizeof(D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION) == 0x20);

typedef struct D3D12XBOX_CREATE_DEVICE_PARAMETERS
{
    UINT32 Version;
    UINT32 ProcessDebugFlags;
    UINT32 GraphicsCommandQueueRingSizeBytes;
    UINT32 Pad0;
    UINT64 pOffchipTessellationBuffer;
    UINT32 GraphicsScratchMemorySizeBytes;
    UINT32 ComputeScratchMemorySizeBytes;
    BOOL   DisableGeometryShaderAllocations;
    BOOL   DisableTessellationShaderAllocations;
    BOOL   DisableDXR;
    BOOL   DisableAutomaticDPBBBreakBatchEvents;
    UINT64 pDXRStackBuffer;
    UINT32 DXRStackBufferOverrideSizeBytes;
    UINT32 CreateDeviceFlags;
    UINT32 AutoHDRPaperWhiteLevelNits;
    BOOL   DisableAutomaticCommandSegmentChaining;
    UINT32 AmplificationShaderIndirectArgsBufferSize;
    UINT32 AmplificationShaderPayloadBufferSize;
} D3D12XBOX_CREATE_DEVICE_PARAMETERS;

typedef struct D3D12XBOX_ZERO_MEMORY_RANGE
{
    void  *pBaseAddress;
    SIZE_T SizeBytes;
} D3D12XBOX_ZERO_MEMORY_RANGE;

typedef struct D3D12XBOX_COMMAND_QUEUE_DESC
{
    D3D12_COMMAND_LIST_TYPE   Type;
    D3D12_COMMAND_QUEUE_FLAGS Flags;
    UINT                      EngineOrPipeIndex;
    UINT                      QueueIndex;
} D3D12XBOX_COMMAND_QUEUE_DESC;

typedef struct D3D12XBOX_COMMAND_LIST_DESC
{
    D3D12_COMMAND_LIST_TYPE Type;
    UINT                    Flags;
    UINT                    NodeMask;
    UINT                    ResourceBarrierBatchSize;
} D3D12XBOX_COMMAND_LIST_DESC;

typedef struct D3D12XBOX_GPU_HARDWARE_CONFIGURATION
{
    UINT64 GpuFrequency;
    UINT32 HardwareVersion;
    UINT32 Pad;
} D3D12XBOX_GPU_HARDWARE_CONFIGURATION;

typedef struct D3D12XBOX_PRESENT_PLANE_PARAMETERS
{
    UINT64               Token;
    UINT                 ResourceCount;
    UINT                 Pad0;
    struct xs_resource **ppResources;
    D3D12_RECT          *pSrcViewRects;
    void                *pDestPlacementBase;
    DXGI_COLOR_SPACE_TYPE ColorSpace;
    UINT                 ScaleFilter;
    UINT                 ExtendedDescCount;
    UINT                 Pad1;
    void                *pExtendedDescs;
    UINT                 Flags;
    UINT                 Pad2;
} D3D12XBOX_PRESENT_PLANE_PARAMETERS;

typedef struct D3D12XBOX_PRESENT_PARAMETERS
{
    FLOAT ImmediateThresholdPercent;
    UINT  ViewCount;
    UINT  ExtendedDescCount;
    UINT  Pad0;
    void *pExtendedDescs;
    UINT  Flags;
    UINT  Pad1;
} D3D12XBOX_PRESENT_PARAMETERS;

typedef struct D3D12XBOX_SAMPLER_DESC
{
    UINT                       Flags;
    UINT                       FilterMag;
    UINT                       FilterMin;
    UINT                       FilterMip;
    UINT                       FilterZ;
    UINT                       FilterMode;
    D3D12_TEXTURE_ADDRESS_MODE AddressU;
    D3D12_TEXTURE_ADDRESS_MODE AddressV;
    D3D12_TEXTURE_ADDRESS_MODE AddressW;
    FLOAT                      MinLOD;
    FLOAT                      MaxLOD;
    FLOAT                      MipLODBias;
    FLOAT                      MipLODBiasSecondary;
    UINT                       MaxAnisotropy;
    FLOAT                      AnisotropyBias;
    FLOAT                      AnisotropyThreshold;
    D3D12_COMPARISON_FUNC      ComparisonFunc;
    FLOAT                      BorderColor[4];
    UINT                       PerformanceMip;
    UINT                       PerformanceZ;
} D3D12XBOX_SAMPLER_DESC;

typedef struct D3D12XBOX_SHADER_RESOURCE_VIEW_DESC
{
    DXGI_FORMAT         Format;
    D3D12_SRV_DIMENSION ViewDimension;
    UINT                Shader4ComponentMapping;
    union
    {
        D3D12_BUFFER_SRV         Buffer;
        D3D12_TEX1D_SRV          Texture1D;
        D3D12_TEX1D_ARRAY_SRV    Texture1DArray;
        D3D12_TEX2D_SRV          Texture2D;
        D3D12_TEX2D_ARRAY_SRV    Texture2DArray;
        D3D12_TEX2DMS_SRV        Texture2DMS;
        D3D12_TEX2DMS_ARRAY_SRV  Texture2DMSArray;
        D3D12_TEX3D_SRV          Texture3D;
        D3D12_TEXCUBE_SRV        TextureCube;
        D3D12_TEXCUBE_ARRAY_SRV  TextureCubeArray;
    };
    D3D12_GPU_VIRTUAL_ADDRESS ResourceLocation;
    UINT                      ImageFormat;
    UINT                      MemoryType;
    FLOAT                     TextureWarnLevelOfDetail;
    INT                       TexturePerfModulation;
} D3D12XBOX_SHADER_RESOURCE_VIEW_DESC;
C_ASSERT(offsetof(D3D12XBOX_SHADER_RESOURCE_VIEW_DESC, ResourceLocation) == 0x28);

typedef struct D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC
{
    DXGI_FORMAT         Format;
    D3D12_UAV_DIMENSION ViewDimension;
    union
    {
        D3D12_BUFFER_UAV         Buffer;
        D3D12_TEX1D_UAV          Texture1D;
        D3D12_TEX1D_ARRAY_UAV    Texture1DArray;
        D3D12_TEX2D_UAV          Texture2D;
        D3D12_TEX2D_ARRAY_UAV    Texture2DArray;
        D3D12_TEX3D_UAV          Texture3D;
    };
    D3D12_GPU_VIRTUAL_ADDRESS ResourceLocation;
    D3D12_GPU_VIRTUAL_ADDRESS CounterResourceLocation;
    UINT                      MemoryType;
} D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC;
C_ASSERT(offsetof(D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC, ResourceLocation) == 0x28);

/* [rawsweep-shared-begin] What the sweep of host copies of raw title textures reads of a descriptor heap (resource.c,
 * xs_device_sweep_host_copies). The marked parts are also compiled by the native test of that code
 * (runtime/harvest/proto/rawtex/build.sh cuts them out by these marks). */
/* Descriptor slot shadow metadata */
enum xs_desc_kind
{
    XS_DESC_EMPTY = 0,
    XS_DESC_CBV,
    XS_DESC_SRV,
    XS_DESC_UAV,
    XS_DESC_RTV,
    XS_DESC_DSV,
    XS_DESC_SAMPLER,
};

struct xs_typed_view
{
    ID3D12Resource *resource;
    UINT64 first_element; /* mip index for an R64_UINT image alias */
    UINT32 count;
    DXGI_FORMAT format;
    UINT32 component_mapping; /* UINT_MAX for a UAV */
};

struct xs_desc_entry
{
    enum xs_desc_kind   kind;
    struct xs_resource *res;
    UINT64              gpu_va;
    UINT32              size_bytes;
    DXGI_FORMAT         format;
    UINT32              gen;
    UINT32              mirrored_src_heap_id;
    UINT32              mirrored_src_idx;
    UINT32              mirrored_src_gen;
    bool                is_buf_srv;
    bool                persistent_raw_srv;
    bool                raw_copy; /* res names a copy from the raw resource cache */
    bool                needs_population; /* unreadable when its paged host slot was assigned */
    UINT32              native_buffer_va_generation; /* zero unless the full inline view uses a registered host buffer */
    UINT64              srv_first_elem;
    UINT32              srv_num_elems;
    UINT32              srv_stride;
    UINT32              elem_stride;
    UINT32              slot_meta; /* packed XS_SLOT_META_RAW / XS_SLOT_META_TYPED */
    UINT32              buffer_records; /* Scarlett V# NUM_RECORDS, in bytes for raw views */
    struct xs_typed_view typed_view;    /* copied with the primary descriptor */
    UINT8               typed_tclass;   /* XS_TCLASS_* */
    UINT32              srv_buf_flags;
    UINT32              srv_comp_map;
    UINT8               uav_twin_kind; /* 0=none, 1=depth twin, 2=stencil twin */
    struct xs_resource *explicit_owner; /* non-raw guest resource backing this host slot, for revocation */
    UINT64              staged_host_va;  /* transient_buf VA currently installed in host descriptor */
    UINT32              staged_host_sz;  /* byte size currently installed in host descriptor */
    UINT32              staged_host_idx; /* host_idx where staged_host_va was written */
    UINT32              staged_pool_gen; /* pool_gen (or 1 for static slots) when written */
    UINT32              staged_q_gen;    /* dev->transient_q_gen[q] when staged_host_va is in transient_buf */
};

struct xs_desc_texture_pending
{
    struct xs_desc_texture_pending *next;
    struct xs_resource *old_res, *new_res;
    UINT32 index, src_heap, src_idx, src_gen;
    UINT64 epoch;
};

/* Per-slot metadata word stored in XS_DESC_STRIDE_SLOT[host_idx]:
 *   bits  0..13 : elem_stride (1..16383; 0 -> fallback 4). Typed views use
 *                 bits 0..10 for stride and bits 11..13 for twin_off[14..16].
 *   bits 14..15 : sub_off     (byte_off & 3 for unaligned raw/MTBUF FirstElement)
 *   bits 16..29 : twin_off    (when tclass != 0: 1..XS_DESC_TYPED_SLOTS -> host slot XS_DESC_TYPED_BASE + twin_off - 1;
 *                              zero uses the primary typed view; when tclass == 0: bit 16 = is_cbv,
 *                              bit 17 = packed B5 and bits 18..29 = wide raw SRV alias)
 *   bits 30..31 : tclass      (0=raw/structured, 1=FLOAT/UNORM/SNORM/SRGB, 2=UINT, 3=SINT) */
#define XS_TCLASS_RAW         0u
#define XS_TCLASS_FLOAT       1u
#define XS_TCLASS_UINT        2u
#define XS_TCLASS_SINT        3u
#define XS_TCLASS_PACKED_B5   4u
#define XS_TCLASS_WIDE_RAW    5u /* CPU-only type tag. Its shader metadata keeps class zero. */
#define XS_TCLASS_RAW_WINDOW  6u /* CPU-only tag for a record with its own immutable bounds. */

/* Raw slot metadata reserves bit 17. Use it to identify packed B5 image UAVs. */
#define XS_SLOT_META_PACKED_B5 ((1u << 17) | 4u)

/* SSBO buffer SRV 16-byte alignment sub-dword offset (0..3 dwords) in bits 18..19
 * when tclass == 0, is_cbv == 0, packed_b5 == 0.
 * Bit 21 (XS_SLOT_META_SSBO_V4_SAFE) is set when VkDescriptorBufferInfo.range is
 * a non-zero multiple of 16 bytes, so aligned v4u32/v2u32 loads are 100% OOB-safe. */
#define XS_SUB_OFF_V4_SAFE        16u
#define XS_SLOT_META_SSBO_V4_SAFE (1u << 21)
#define XS_SLOT_META_RAW_SSBO_EX(stride, sub_off, sub_dw, v4_safe) \
    (XS_SLOT_META_RAW((stride), (sub_off), false) | (((UINT32)(sub_dw) & 3u) << 18) \
     | ((v4_safe) ? XS_SLOT_META_SSBO_V4_SAFE : 0u))
#define XS_SLOT_META_RAW_SSBO(stride, sub_off, sub_dw) \
    XS_SLOT_META_RAW_SSBO_EX((stride), (sub_off), (sub_dw), false)

/* A raw range record fixes the stride at four bytes and the sub-offset at
 * zero. The selector uses the stride field and bits 18..20. */
#define XS_SLOT_META_RAW_WINDOW_TAG ((1u << 29) | (1u << 17))
#define XS_SLOT_META_RAW_WINDOW_MASK (~(0x3fffu | (7u << 18)))
#define XS_SLOT_META_RAW_WINDOW(record) \
    (XS_SLOT_META_RAW_WINDOW_TAG | (((record) & 0x1c000u) << 4) | ((record) & 0x3fffu))

#define XS_SLOT_META_RAW(stride, sub_off, is_cbv) \
    (((UINT32)((stride) ? (stride) : 4u) & 0x3fffu) \
     | (((UINT32)(sub_off) & 3u) << 14) \
     | ((is_cbv) ? (1u << 16) : 0u))

#define XS_SLOT_META_TYPED(stride, sub_off, twin_off, tclass) \
    (((UINT32)((stride) ? (stride) : 4u) & 0x3fffu) \
     | (((UINT32)(sub_off) & 3u) << 14) \
     | (((UINT32)(twin_off) & 0x1c000u) >> 3) \
     | (((UINT32)(twin_off) & 0x3fffu) << 16) \
     | (((UINT32)(tclass) & 3u) << 30))

#define XS_DESC_HEAP_HOST_MAX 1048320u /* 4095 * 256 (fits 1,048,544 Vulkan update-after-bind limit) */
#define XS_DESC_STRIDE_SLOT   1048319u
#define XS_DESC_RAW_METADATA_SLOT (XS_DESC_STRIDE_SLOT - 2u)
/* One R32_UINT UAV of a device buffer that is zeroed before use. 64-bit buffer
 * atomics lock this dword. It is a slot of the mutable heap the pipeline layout
 * already binds, not a private descriptor set. */
#define XS_DESC_PAIR_LOCK_SLOT (XS_DESC_STRIDE_SLOT - 4u)
/* Alternate hardware views in large shader-visible heaps. This pool holds typed VkBufferViews
 * for raw buffer slots and R64_UINT storage views for paired-word image atomics. */
#define XS_DESC_TYPED_BASE       1041920u /* (4095 - 1 - 24) * 256 */
#define XS_DESC_TYPED_SLOTS      6144u    /* 24 pages: 5121 twins + 1023 wide */
#define XS_DESC_WIDE_SHIFT       18u
#define XS_DESC_WIDE_SLOTS       1023u
#define XS_DESC_WIDE_MASK        (XS_DESC_WIDE_SLOTS << XS_DESC_WIDE_SHIFT)
#define XS_DESC_WIDE_BASE        (XS_DESC_TYPED_SLOTS - XS_DESC_WIDE_SLOTS)
#define XS_DESC_RAW_WINDOW_SIZE  (256u * 1024u)
#define XS_DESC_RAW_WINDOW_SLOT_BITS 20u /* remaining 12 bits name an optional wide row view */

struct xs_typed_twin
{
    struct xs_typed_view view;
    UINT32 references;
    UINT32 next; /* hash chain or retired list */
    UINT32 raw_window; /* A raw range record owns a reference to its backing window. */
    UINT32 raw_row_window;
    UINT64 retire_epoch;
};

struct xs_twin_range
{
    UINT32 allocated, retired_head, retired_tail;
};

struct xs_retired_wide_twin
{
    UINT32 prev, next;
};

/* Scarlett heaps can be larger than the host Vulkan limit (NVIDIA: 2^20 per descriptor type). Slots below
 * XS_DESC_RING_BASE are identity-mapped; above it, 256-slot pages are mapped on demand into the host pool
 * [XS_DESC_RING_BASE, XS_DESC_NULL_PAGE * 256) through a page table stored in the stride buffer at element
 * XS_DESC_STRIDE_SLOT + xbox_page. Unmapped pages resolve to XS_DESC_NULL_PAGE (null descriptors). */
#define XS_DESC_PAGE_SHIFT    8u
#define XS_DESC_MAX_SYNC_SLOTS 512u
#define XS_DESC_RING_BASE     131072u
#define XS_DESC_RING_PAGE0    (XS_DESC_RING_BASE >> XS_DESC_PAGE_SHIFT)            /* 512 */
#define XS_DESC_STATIC_END    393216u /* bindless static region: paged on demand above RING_BASE, never evicted */
#define XS_DESC_STATIC_PAGES  (XS_DESC_STATIC_END >> XS_DESC_PAGE_SHIFT)           /* 1536 */
#define XS_DESC_NULL_PAGE     ((XS_DESC_TYPED_BASE >> XS_DESC_PAGE_SHIFT) - 1u)    /* 4069 */
#define XS_DESC_POOL_PAGES    (XS_DESC_NULL_PAGE - XS_DESC_RING_PAGE0)             /* 3557 */
#define XS_DESC_MAX_XBOX_PAGES 8192u /* covers Xbox heaps up to 2M descriptors */
/* Slot metadata, forward and reverse page tables, then NUM_RECORDS for the primary slots. */
#define XS_DESC_REV_BASE      (XS_DESC_STRIDE_SLOT + XS_DESC_MAX_XBOX_PAGES)
#define XS_DESC_RECORDS_BASE  (XS_DESC_REV_BASE + XS_DESC_POOL_PAGES + 1u)
#define XS_DESC_STRIDE_ELEMS  (XS_DESC_RECORDS_BASE + XS_DESC_TYPED_BASE)
#define XS_DESC_RAW_RANGE_BASE ((XS_DESC_STRIDE_ELEMS + 3u) & ~3u)
#define XS_DESC_RAW_RANGE_ELEMS (XS_DESC_RAW_RANGE_BASE + 2u * XS_DESC_WIDE_BASE)
#define XS_RT_VIEW_COUNT 4096u
#define XS_RT_VIEW_TAG 0x52540000u
#define XS_RT_VIEW_BASE XS_DESC_RAW_RANGE_ELEMS
#define XS_RT_VIEW_END (XS_RT_VIEW_BASE + 2u * XS_RT_VIEW_COUNT)

/* Where a descriptor entry that names a host copy of a raw title texture lives: a slot the title addresses directly
 * (below the ring base of a paged heap, or any slot of another heap of the title), a slot of the paged ring whose
 * page is mapped, or a slot of the device's own heap behind descriptors the title keeps in its memory. */
enum xs_raw_at { XS_RAW_AT_STATIC, XS_RAW_AT_RING, XS_RAW_AT_DETACHED, XS_RAW_AT_COUNT };
enum xs_raw_idle_state { XS_RAW_ACTIVE, XS_RAW_DETACHED_ONLY, XS_RAW_UNNAMED };
/* [rawsweep-shared-end] */

/* Frame budget accounting: wall-clock time spent inside d3d12_xs entry points, reported at PresentX as a
 * FRAME_T line together with the GPU busy time per queue (see xs_frame_stat in queue.c). */
enum xs_ft_kind
{
    XS_FT_EXEC,           /* ExecuteCommandLists, total */
    XS_FT_UPLOADS,        /* record_pre_submit_uploads (dirty placed resources, watched GPU memory) */
    XS_FT_FENCE_WAIT,     /* wait_queue_fence (present / upload slot reuse) */
    XS_FT_TRANSIENT_WAIT, /* transient ring wrap wait */
    XS_FT_PRESENT,        /* PresentX, total */
    XS_FT_CLOSE,          /* command list Close */
    XS_FT_DRAW,           /* draw / dispatch / indirect entry points */
    XS_FT_SYNC_WAIT,      /* XS_SYNC_CL waits (debug) */
    XS_FT_PSO_WAIT,       /* draws waiting for an asynchronously compiled pipeline (xs_pso_materialize*) */
    XS_FT_PSO_COMPILE,    /* pipeline materialization on worker threads: translation + host create (summed over threads) */
    XS_FT_PSO_HOST,       /* ... of which host (vkd3d + driver) pipeline creation */
    XS_FT_UP_COLLECT,     /* uploads: xs_device_collect_dirty_placed_resources (checksum scan of placed resources) */
    XS_FT_UP_LOCK,        /* uploads: waiting for the device upload lock */
    XS_FT_UP_HEAPS,       /* uploads: descriptor heap shadow sync (non write-watch part) */
    XS_FT_UP_FULLSCAN,    /* uploads: full diff of placed UAV buffers without write watch */
    XS_FT_UP_WW,          /* uploads: GetWriteWatch + per-page diff/upload */
    XS_FT_UP_TEX,         /* uploads: xs_device_upload_placed_textures */
    XS_FT_DEVLOCK_WAIT,   /* contended waits for the device lock (all threads) */
    XS_FT_STAGE,          /* staging raw title memory at a bind: snapshots (hash + copy per call) and the calls of
                           * xs_stage_mirror that could not be answered from the list's own notes */
    XS_FT_STAGE_SYNC,     /* xs_stage_sync_lists: mirror slots brought up to date when lists are given to a queue */
    XS_FT_SWEEP,          /* xs_device_sweep_host_copies: host copies of raw title textures that no descriptor names */
    XS_FT_SWEEP_SCAN,     /* raw texture descriptor scan on the worker */
    XS_FT_SWEEP_DESC_WAIT, /* descriptor lock acquisition during raw texture sweep */
    XS_FT_GFX_ROOT_SKIP,  /* redundant graphics root writes skipped */
    XS_FT_UP_TEX_GPU,     /* GPU detile dispatch recording */
    XS_FT_PRESENT_PUMP,   /* PresentX: scheduler flush and pump of held work */
    XS_FT_PRESENT_SWAP,   /* PresentX: host swapchain present (blocks for a free image) */
    XS_FT_WW_QUERY,       /* write-watch collection, including parallel dispatch and join */
    XS_FT_WW_BUFFER,      /* precollected buffer diff, snapshot and upload */
    XS_FT_WW_DESC,        /* watched descriptor page synchronization */
    XS_FT_COUNT
};
extern LONG64 xs_ft_ticks[XS_FT_COUNT];
extern LONG   xs_ft_calls[XS_FT_COUNT];
extern bool   xs_draw_prof_enabled(void);

/* XS_DRAW_SIG=1 (debug): the title's own draw list per frame. Every draw, dispatch and indirect execution is counted
 * by shader pair and kind of call in its list, the lists given to a queue between two presents make up a frame, and
 * each present logs what changed against the previous frame (DRAWSIG lines). A frame that looks different while its
 * draw list is the same was drawn from different memory; one whose list differs was drawn differently by the title. */
struct xs_drawsig_ent
{
    UINT64 key;     /* primary shader tag << 32 | pixel shader tag */
    UINT64 units;   /* vertices x instances, thread groups, or the indirect maximum */
    UINT32 calls;
    UINT32 kind;    /* 'D' draw, 'C' dispatch, 'E' indirect, 'M' mesh dispatch */
};
extern bool   xs_drawsig_enabled(void);
extern void   xs_drawsig_note(struct xs_cmd_list *cl, char kind, UINT64 units);
extern void   xs_drawsig_submit(struct xs_cmd_list *const *lists, UINT count);
extern void   xs_drawsig_present(struct xs_device *dev, UINT64 frame);

/* XS_EI_PROBE=1 (debug): what the single-record indirect executions of a frame read. Each one is noted with its
 * argument buffer, record offset and shader pair; at the present the records' range of every argument buffer is
 * read back from the GPU next to the title's memory and the upload shadow, and when the readback has landed the
 * records are compared with the frame before (EI_FLIP: a record whose first count went to or from zero, with the
 * title's bytes and whether its 64-byte line was uploaded in that frame; EI_PROBE: the frame's totals). */
struct xs_eiprobe_ent
{
    UINT64 va;      /* title address of the argument buffer: the probe keeps no reference to it */
    UINT64 aoff;
    UINT64 key;     /* primary shader tag << 32 | pixel shader tag */
    UINT32 kind;    /* argument type of the command signature */
    UINT32 buf;     /* index of the buffer in the frame's capture */
    /* The record as the execution read it: the list copies it into the probe's readback ring where it stops
     * recording (slot and generation of the ring buffer, offset in it; ~0: not taken). */
    UINT32 slot, gen, at;
    ID3D12Resource *host;   /* while recording: the host buffer the execution names, and the record's offset in it */
    UINT64 host_off;
};
struct xs_cmd_queue;
/* A writable buffer view as the card holds it in front of a dispatch, next to the title's own bytes. */
struct xs_eiprobe_pre
{
    UINT64 va;              /* title address of the view */
    UINT32 tag;             /* compute shader of the dispatch */
    UINT32 table, entry;    /* where the view is bound */
    UINT32 first;           /* first dispatch of its list that binds the address */
    UINT32 slot, gen, at;   /* readback ring buffer, its generation, offset */
    UINT32 cpu[8];          /* title memory when the dispatch was recorded */
    UINT32 span_size, sample_id;
};
extern void xs_eiprobe_span(struct xs_cmd_list *cl, struct xs_resource *res, UINT64 va,
        UINT32 size, UINT32 id, UINT32 entry);
extern bool   xs_eiprobe_pre_tag(UINT32 tag);
extern void   xs_eiprobe_pre(struct xs_cmd_list *cl, UINT32 tag, UINT32 table, UINT32 entry, UINT64 va);
extern void   xs_eiprobe_capture(struct xs_cmd_list *cl);
extern bool   xs_eiprobe_enabled(void);
extern void   xs_eiprobe_note(struct xs_cmd_list *cl, struct xs_resource *arg, UINT64 aoff, UINT32 kind);
extern void   xs_eiprobe_submit(struct xs_cmd_list *const *lists, UINT count);
extern void   xs_eiprobe_present(struct xs_cmd_queue *q);
extern LONG64 xs_dp_ticks[16];
extern LONG   xs_dp_calls[16];
/* 0=sync_tables 1=desc_lock_wait 2=desc_lock_hold 3=pend_flush 4=note_pages
 * 5=mask_reuse 6=range_reuse 7=cl_memo_skip 8=sync_mask_miss 9=sync_range_miss
 * 10=global_lock 11=create_srv 12=create_uav 13=copy_desc 14=pages_global 15=no_tcache */
static inline LONG64 xs_ft_now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static inline void xs_ft_add_ticks(enum xs_ft_kind k, LONG64 ticks)
{
    __atomic_fetch_add(&xs_ft_ticks[k], ticks, __ATOMIC_SEQ_CST);
    InterlockedIncrement(&xs_ft_calls[k]);
}
static inline void xs_ft_add(enum xs_ft_kind k, LONG64 t0)
{
    xs_ft_add_ticks(k, xs_ft_now() - t0);
}

static inline bool xs_upload_intervals_enabled(void)
{
    const char *opt = XS_GETENV("VKD3D_QUEUE_INTERVALS");
    return opt && opt[0] == '1' && !opt[1];
}

void xs_log_upload_interval(const char *name, LONG64 start, LONG64 end);

static inline LONG64 xs_upload_ticks(const char *name, LONG64 start)
{
    LONG64 end = xs_ft_now();

    if (xs_upload_intervals_enabled()) xs_log_upload_interval(name, start, end);
    return end - start;
}

#define xs_ft_add_upload(kind, start) xs_ft_add_ticks(kind, xs_upload_ticks(#kind, start))

#define XS_FT_SAMPLE_BITS 5u
#define XS_FT_RECORDING_SHARDS 32u

/* Recording threads share a frame report, but need not update a single
 * cache line on every draw or staged view. Collisions still count exactly. */
struct DECLSPEC_ALIGN(64) xs_ft_recording_shard
{
    LONG64 ticks[2];
    LONG calls[2];
};
extern struct xs_ft_recording_shard xs_ft_recording[XS_FT_RECORDING_SHARDS];

struct xs_ft_sampler
{
    UINT32 ordinal, seed, sample;
};

static inline UINT32 xs_ft_sample_period(enum xs_ft_kind kind)
{
    const char *exact = kind == XS_FT_DRAW ? XS_GETENV("XS_DRAW_TIMING") : XS_GETENV("XS_STAGE_TIMING");

    return exact ? 1u : 1u << XS_FT_SAMPLE_BITS;
}

/* A precise clock read crosses into Unix NTDLL. Sample one operation per
 * block on each thread, with a different position in successive blocks
 * so a repeating mix of cheap and expensive calls can both contribute. */
static inline LONG64 xs_ft_sample_begin(enum xs_ft_kind kind, struct xs_ft_sampler *timing)
{
    UINT32 period = xs_ft_sample_period(kind), slot;

    if (period == 1) return xs_ft_now();
    slot = timing->ordinal++ & (period - 1);
    if (!slot)
    {
        timing->seed = timing->seed * 1664525u + 1013904223u;
        timing->sample = timing->seed >> (32 - XS_FT_SAMPLE_BITS);
    }
    return slot == timing->sample ? xs_ft_now() : 0;
}

static inline void xs_ft_sample_end(enum xs_ft_kind kind, LONG64 start)
{
    UINT32 tid = GetCurrentThreadId(), slot = kind == XS_FT_DRAW ? 0 : 1;
    struct xs_ft_recording_shard *shard = &xs_ft_recording[((tid >> 2) ^ (tid >> 7)) & (XS_FT_RECORDING_SHARDS - 1)];

    if (start)
        __atomic_fetch_add(&shard->ticks[slot], (xs_ft_now() - start) * xs_ft_sample_period(kind), __ATOMIC_RELAXED);
    __atomic_fetch_add(&shard->calls[slot], 1, __ATOMIC_RELAXED);
}

struct xs_gp_rec { UINT64 epoch; LONG64 t_submit; };
static inline void xs_dev_lock_enter(CRITICAL_SECTION *cs)
{
    if (!TryEnterCriticalSection(cs))
    {
        LONG64 t0 = xs_ft_now();
        EnterCriticalSection(cs);
        xs_ft_add(XS_FT_DEVLOCK_WAIT, t0);
    }
}
#define XS_DESC_DIAG_SLOT     (XS_DESC_STRIDE_SLOT - 1u) /* debug: R32_UINT UAV diagnostic ring (XS_DIAG_TAGS) */
#define XS_DIAG_WORDS         (1u << 20)
/* Optional VS export stream following the regular diagnostics, in uints.
 * Enable, attempted records, then (vertex, instance, clip x/y/z/w). */
#define XS_VERTEX_RECORDS    (1u << 20)
#define XS_VERTEX_WORDS      (2u + XS_VERTEX_RECORDS * 6u)
/* Mesh exports share the same gated storage. Keep each copy small enough
 * for multiple dispatches. Each record holds the local invocation (bit 31
 * for a primitive), group xyz and either clip xyzw or three indices + raw EXP. */
#define XS_MESH_RECORDS      (1u << 16)
#define XS_MESH_WORDS        (2u + XS_MESH_RECORDS * 8u)
#define XS_NULL_PAGE_MARKER   0x4e554c4cu /* "NULL": diagnostic ring record of XS_NULL_PAGE_PROBE */

/* [stage-shared-begin] Types of the staging code in resource.c. The marked parts are also compiled by the native
 * test of that code (runtime/harvest/proto/stage/build.sh cuts them out by these marks). */
#define XS_STAGE_CACHE_SIZE 16384u
struct xs_stage_cache_entry
{
    UINT64                    xbox_va;
    UINT64                    byte_size;
    UINT64                    hash_lo;
    UINT64                    hash_hi;
    D3D12_GPU_VIRTUAL_ADDRESS host_va;
    UINT32                    wrap_gen;
    UINT32                    quarter;
    LONG                      epoch;      /* dev->stage_epoch when the bytes were last hashed (see xs_stage_va_to_transient_ring) */
};

/* Mirror slots of title memory in the transient ring: one slot per (address, size) that every binder shares. A slot
 * keeps its address while pinned by any allocator and is brought up to date in place when the lists that
 * bound it are given to a queue: the console GPU reads bound memory when a list runs, not when it is bound.
 * Used for the buffers behind descriptor heap slots (xs_stage_mirror in resource.c); addresses that are baked into
 * a host list (root descriptors, vertex and index buffers) still get a snapshot per bind. */
#define XS_STAGE_MIN_BITS 20u
#define XS_STAGE_ALIGNMENT 256ull
struct xs_stage_ent
{
    UINT64      key_va;      /* Xbox VA of the mirrored range (0 = free entry) */
    const BYTE *src;         /* CPU address the bytes are read from */
    UINT64      ring_off;    /* slot offset in the transient ring */
    UINT64      h_lo, h_hi;  /* xs_hash128 of the first avail bytes of the slot, while hashed is set */
    UINT64      sync_epoch;  /* lowest submit epoch the lists it was last brought up to date for can get (0 = none) */
    UINT32      size;        /* slot bytes (<= 8 MiB) */
    UINT32      avail;       /* bytes that were readable at the last copy; the rest of the slot is zero */
    UINT32      quarter;     /* ring quarter of the slot */
    UINT32      q_gen;       /* dev->transient_q_gen[quarter] when allocated (0 = free entry) */
    UINT32      hash_next;   /* bucket chain / free list (0 = end) */
    UINT32      q_next;      /* entries of the same quarter (0 = end) */
    LONG        sync_serial; /* last xs_stage_sync_lists pass that looked at it */
    UINT32      hashed;      /* h_lo/h_hi describe the slot */
    struct gameos_read_epoch read_epoch;
    UINT32      readable;   /* readable extent certified by read_epoch, at most size */
    UINT32      content_generation; /* advances whenever CPU staging changes the slot */
    UINT32      gpu_copy_batch; /* non-zero when an unflushed GPU CopyBufferRegion targets this slot */
    bool        copy_deferred; /* temporary mark while partitioning pending copies under stage_lock */
    bool        copy_selected; /* last complete update selected for this flush */
    struct xs_mirror_spill *spill;
};

struct xs_stage_gpu_copy
{
    UINT64      dst_off;
    UINT64      seq;
    UINT32      size;
    UINT32      avail;
    BYTE       *data;
    UINT32      quarter;
    UINT32      q_gen;
    UINT32      ent;
    struct xs_mirror_spill *spill;
};
/* A command list's note of a pinned mirror. q_gen identifies the slot's original generation. */
struct xs_stage_ref { UINT64 key_va; const BYTE *src; UINT64 ring_off; UINT32 size, ent, q_gen, quarter; };
/* [stage-shared-end] */

#define XS_DESC_TOKEN_MAGIC 0x58534443u /* "XSDC" */
#define XS_DESC_CBV_MAGIC   0x58534342u /* "XSCB" - 16-byte self-contained CBV token */
struct xs_desc_token
{
    UINT32 magic;
    UINT32 heap_id;
    UINT32 index;
    UINT32 gen;
};

/* Deferred host Vulkan resource release entry */
/* One CPU handoff can split into several independently held queue pieces. */
struct xs_submission_ticket
{
    struct xs_submission_ticket *next, **prev;
    UINT64 serial;
};

struct xs_retired_host_res
{
    ID3D12Resource *res;
    IUnknown       *obj;    /* another host object (a pipeline) released after the same GPU-safe point */
    struct xs_sparse_view *sparse;
    bool            unmap;
    bool            is_pooled;
    bool            swept_raw;
    bool            armed;
    UINT8           pool_idx;
    UINT32          pool_block;
    UINT64          pool_off;
    UINT64          pool_size;
    ULONGLONG       retire_ms;
    UINT64          retire_frame, retire_epoch, retire_serial;
};

/* 0 = DEFAULT non-RT/DS textures, 1 = DEFAULT buffers, 2 = UPLOAD buffers (one host mapping per block) */
#define XS_MEM_POOL_COUNT 4u
#define XS_MEM_POOL_UPLOAD 2u
#define XS_MEM_POOL_RAW_SRV 3u
struct xs_pool_range
{
    UINT64 off;
    UINT64 size;
};

struct xs_pool_block
{
    ID3D12Heap           *heap;
    ID3D12Resource       *srv_buffer;
    UINT64                size;
    UINT64                used;
    bool                  sysmem;
    bool                  default_heap; /* compact bindings require the requested heap type */
    struct xs_pool_range *free_ranges;
    UINT32                free_count;
    UINT32                free_cap;
};

struct xs_mem_pool
{
    D3D12_HEAP_FLAGS      heap_flags;
    struct xs_pool_block *blocks;
    UINT32                block_count;
    UINT32                block_cap;
    UINT64                total_allocs;
    UINT64                live_bytes;
};

struct xs_spill_reserve
{
    ID3D12Heap **heaps;
    UINT count;
};

/* VA Registry node for unified Scarlett CPU/GPU memory */
struct xs_va_node
{
    UINT64              base;
    UINT64              size;
    struct xs_resource *res;
    UINT64              seq;     /* registration order (newest wins on aliasing) */
};

/* Page-bucketed index over the VA registry: stabbing queries in O(1) instead of a scan of every node.
 * A range is entered into every bucket it overlaps: 64 KiB buckets up to 8 MiB, 16 MiB buckets up to 1 GiB,
 * a plain list beyond. Readers take only the SRW lock (shared); writers hold dev->lock and the SRW lock. */
struct xs_va_index_ent
{
    UINT64              base;
    UINT64              size;
    struct xs_resource *res;
    union
    {
        UINT64 seq; /* Registration order for the lockless VA registry. */
        struct
        {
            UINT32 prev;      /* Previous entry in this raw bucket, or 0 at the head. */
            UINT32 next_page; /* Next bucket entry owned by this raw copy. */
        } raw;
    };
    UINT32              next;    /* 1-based entry index, 0 = end of chain */
};
#define XS_VAI_SMALL_BITS 20u
#define XS_VAI_LARGE_BITS 16u
#define XS_VA_HISTORY_SIZE 64u
#define XS_VA_REGION_SHIFT 21u
#define XS_VA_REGION_COUNT 1024u
#define XS_VA_REGION_LIMIT 64u
struct xs_va_range
{
    UINT64 first, last;
};

struct xs_va_history
{
    struct xs_va_range recent[XS_VA_HISTORY_SIZE];
    UINT64 regions[XS_VA_REGION_COUNT];
    UINT64 wide_change;
};

struct xs_va_index
{
    SRWLOCK                 lock;
    UINT32                 *small_heads;   /* key va >> 16 */
    UINT32                 *large_heads;   /* key va >> 24 */
    UINT32                  huge_head;
    struct xs_va_index_ent *ents;          /* ents[0] unused; a grown array keeps the old one (lockless readers) */
    UINT32                  ent_count, ent_cap, free_head;
    UINT64                  seq;
    volatile LONG64         change;        /* odd while a writer changes the chains (seqlock for xs_vai_find) */
};

/* ============================================================================
 * Monolithic 2.4 Core Object Structs (Exact ABI Header Offsets)
 * ============================================================================ */

#define XS_TEXTURE_PACK_WORKERS 12u

struct xs_texture_snapshot
{
    BYTE *data;
    SIZE_T capacity;
};

struct xs_dw_queue
{
    struct xs_device        *dev;
    ID3D12CommandQueue      *host_queue;
    ID3D12Fence             *fence;
    UINT64                   val;
    CRITICAL_SECTION         lock;
    struct xs_dwrite_batch  *head, *tail;
    HANDLE                   thread, work_event;
    bool                     stopping;
};

struct xs_precompile_worker
{
    struct xs_device *dev;
    UINT32 role; /* 0=fast-urgent, 1=fast+precompile, 3=heavy(1..4M), 4=giant(>=4M) */
    UINT64 mesh_pair; /* protected by precompile_lock */
};

struct xs_device
{
    struct xs_unknown_hdr hdr;                        /* +0x00 */
    UINT64                m_NullConstantBufferAddress;/* +0x10 */
    UINT8                 m_OutOfLineFlags;           /* +0x18 (MUST BE 1!) */
    UINT8                 m_PadHeader[0x3f];          /* +0x19..+0x57 */

    struct xs_priv_store  priv;
    ID3D12Device2        *host_dev;
    ID3D12Device         *host_dev0;
    struct xs_rt_state   *rt;
    BOOL                  fragment_shader_barycentric;
    BOOL                  packed_b5_uav;
    bool                  shader_subgroup_32;
    bool                  shader_float64;
    bool                  capture_used_compute;
    bool                  shader_subgroup_vote : 1;
    bool                  shader_subgroup_ballot : 1;
    D3D12XBOX_GPU_HARDWARE_CONFIGURATION hardware_config;
    CRITICAL_SECTION      lock;

    /* Placed / committed resource VA registry */
    struct xs_va_node    *va_nodes;
    UINT32                va_count;
    UINT32                va_cap;
    struct xs_va_index    va_index;
    struct xs_va_index    raw_range_index; /* protected by dev->lock */
    bool                  raw_range_incomplete, va_range_incomplete;

    /* Active descriptor heaps registry (for handle -> heap/index lookup) */
    struct xs_desc_heap **desc_heaps;
    struct xs_desc_heap_snap *desc_heap_snap; /* the same set, immutable, for lookups without dev->lock */
    /* the transient ring and the mirror slots in it (resource.c, staging): taken after dev->lock, never before */
    SRWLOCK                   stage_lock;
    struct xs_cmd_queue  *epoch_queues[16];
    LONG                  epoch_queue_count;
    LONG64                submit_epoch;
    SRWLOCK               ticket_lock;
    UINT64                ticket_serial;
    struct xs_submission_ticket *tickets;
    LONG64                vram_placed_bytes; /* device-local bytes backing title resources (budgeted) */
    UINT64                local_raw_pool_bytes; /* CPU-mapped VRAM reserved by the raw SRV pool, under pool_lock */
    ID3D12Resource       *diag_buf;          /* XS_DIAG_TAGS: CPU-readable R32_UINT ring */
    UINT32               *diag_ptr;
    ID3D12Resource       *capture_switch;
    UINT32                diag_read;
    UINT64                diag_world_frame;
    UINT32                desc_heap_count;
    UINT32                desc_heap_cap;

    /* Internal non-shader-visible backing heaps for freestanding off-heap Scarlett CPU descriptors */
    struct xs_desc_heap  *detached_heaps[4];
    struct xs_texture_view_page *texture_view_pages;
    struct xs_texture_view *free_texture_views;
    struct xs_texture_view *null_texture_views;

    /* Null CBV buffer for m_NullConstantBufferAddress */
    ID3D12Resource       *null_cbv_res;

    /* Frame pacing state (SetFrameIntervalX / WaitFrameEventX) */
    SRWLOCK               frame_lock;
    UINT32                frame_interval_us;
    UINT64                frame_token_counter;
    LARGE_INTEGER         qpc_freq;
    LONGLONG              frame_event_qpc[3];
    UINT32                debug_flags;

    /* Default synthesized direct-indexed root signature (for shaders compiled with direct heaps) */
    ID3D12RootSignature       *direct_heap_rs;

    /* Dynamic UMA raw-VA staging ring buffer (for Scarlett raw XMem VB/IB/CBV/SRV/UAV bindings) */
    ID3D12Resource            *transient_buf;
    BYTE                      *transient_ptr;
    D3D12_GPU_VIRTUAL_ADDRESS  transient_gpu_va;
    UINT64                     transient_size;
    UINT64                     transient_head;
    UINT32                     transient_wrap_gen;
    ID3D12Fence               *transient_fence;
    HANDLE                     transient_event;
    UINT64                     transient_fence_seq;
    UINT64                     transient_q_fence[4];
    UINT32                     transient_q_gen[4];
    UINT32                     transient_q_dirty;
    struct xs_stage_cache_entry stage_cache[XS_STAGE_CACHE_SIZE];
    /* XS_DUMP_TARGETS (debug): textures used as targets during the frame being collected (queue.c xs_dump_targets) */
    volatile LONG              dump_collect;
    volatile LONG              capture_present;
    volatile LONG              capture_bytes;
    volatile LONG              capture_copies;
    SRWLOCK                    dump_present_lock, dump_set_lock;
    struct xs_cmd_queue       *dump_owner;
    struct xs_resource        *dump_set[768];
    char                       dump_kind[768];
    UINT32                     dump_seq[768];
    LONG                       dump_count, dump_seq_next;
    /* Queue order (queue.c): one lock orders every submission, hold and release of all title queues */
    CRITICAL_SECTION           sched_lock;
    ID3D12CommandQueue        *shared_host_queue;    /* direct title queue host queue */
    ID3D12CommandQueue        *async_compute_host_queue; /* 2nd Direct-family host queue for q1..q4 async compute */
    ID3D12Fence               *gfx_sync_fence;       /* signalled after every shared_host_queue submission */
    ID3D12Fence               *cmp_sync_fence;       /* signalled after every async_compute_host_queue submission */
    UINT64                     gfx_sync_val;
    UINT64                     cmp_sync_val;
    UINT64                     gfx_dw_val;           /* last gfx_sync_val carrying deferred label writes */
    UINT64                     cmp_dw_val;           /* last cmp_sync_val carrying deferred label writes */
    UINT64                     upload_sync_val;      /* sync val of latest upload_cl */
    bool                       upload_on_cmp;        /* whether latest upload_cl ran on async_compute_host_queue */
    UINT64                     gfx_waited_cmp_dw;
    UINT64                     cmp_waited_gfx_dw;
    UINT64                     gfx_waited_upload;
    UINT64                     cmp_waited_upload;
    struct xs_dw_queue        *shared_dw;
    struct xs_dw_queue        *async_cmp_dw;
    HANDLE                     sched_thread, sched_event;
    volatile LONG              sched_held;           /* held entries on all queues */
    volatile LONG              sched_stop;
    struct xs_host_list        *cl_pool[4][64];      /* closed host lists available to record, by host type */
    UINT32                     cl_pool_count[4];
    struct xs_host_alloc       *host_alloc_free[4];
    struct xs_host_alloc       *host_alloc_retire_head[4];
    struct xs_host_alloc       *host_alloc_retire_tail[4];
    struct xs_host_chunk       *host_chunks[4];
    UINT32                     host_chunk_count[4];
    LONG                       ws_waits, ws_cuts, ws_held, ws_rel_value, ws_rel_flight, ws_rel_present, ws_rel_age,
                               ws_signals_held;      /* per frame, printed by FRAME_T */
    LONG                       desc_evictions, desc_evictions_old; /* paged heap evictions; of pages idle > 60 frames */
    ID3D12Resource            *rb_buf;               /* read-back ring (READBACK heap, mapped): GPU copies into title memory */
    BYTE                      *rb_ptr;
    UINT32                     rb_size;
    volatile LONG              rb_head;
    volatile LONG              stage_epoch;          /* bumped at every ExecuteCommandLists */
    volatile LONG              stage_hits_fast, stage_hits_hash, stage_misses;  /* per-frame statistics */
    LONG64                     stage_miss_bytes;
    /* Mirror slots (struct xs_stage_ent), all under dev->lock */
    struct xs_stage_ent       *stage_ents;           /* one per bucket reserved, committed in steps; [0] unused */
    UINT32                     stage_ent_count, stage_ent_commit, stage_free, stage_hash_bits;
    UINT32                    *stage_heads;          /* 1 << stage_hash_bits bucket heads */
    UINT32                     stage_q_head[4];      /* per ring quarter: the entries whose slot lies in it */
    struct xs_stage_gpu_copy  *stage_gpu_copies;     /* GPU-ordered updates for in-flight mirror slots (stage_lock) */
    UINT32                     stage_gpu_copy_count, stage_gpu_copy_cap, stage_gpu_copy_batch;
    UINT64                     stage_gpu_copy_seq;
    volatile LONG              stage_gpu_copy_pending;
    volatile LONG              stage_sync_serial;
    volatile LONG              stage_n_memo, stage_n_shared, stage_n_new, stage_n_same, stage_n_copy, stage_n_stale,
                               stage_n_recycle, stage_n_pending, stage_n_fault,   /* per frame, printed by FRAME_T */
                               stage_n_refresh,   /* record-time snapshots rewritten at ExecuteCommandLists */
                               tbl_n_resync, tbl_n_changed; /* table ranges synced again at ExecuteCommandLists */
    LONG64                     stage_copy_bytes;
    LONG64                     upload_bytes; /* reserved in upload chunks (host -> GPU copies) */
    LONG64                     upload_tex_bytes; /* of which detiled texture subresources */
    /* Placed buffer scan at the recorded placed_watch_generation (dev->lock). */
    struct xs_resource       **wbuf_cache;
    UINT32                     wbuf_count, wbuf_cap;
    UINT64                     wbuf_generation;
    LONG                       ei_clamped[4], ei_windowed; /* indirect executes clamped by a dispatch, by kind; ones
                                                              served from a clamp window instead */

    struct xs_upload_chunk    *upload_recording, *upload_pool;
    BYTE                      *uav_upload_snapshot;
    ID3D12Resource            *null_uav_buf;
    ID3D12Resource            *pair_lock_buf; /* zeroed R32 lock for buffer_atomic_*_x2 */
    ID3D12Resource            *zero_gpu_buf;
    ID3D12RootSignature       *indirect_clamp_rs;
    ID3D12PipelineState       *indirect_clamp_pso;
    bool                       indirect_clamp_attempted; /* published when initialization finishes */
    bool                       indirect_clamp_compute_only;
    ID3D12RootSignature       *detile_rs;
    ID3D12PipelineState       *detile_pso;
    bool                       detile_attempted;
    ID3D12RootSignature       *depth_copy_rs;
    struct xs_screen_light     screen_light;
    struct {
        bool                   is_u16;
        DXGI_FORMAT            dsv_fmt;
        ID3D12PipelineState   *pso;
    }                          depth_copy_psos[8];
    UINT32                     depth_copy_pso_count;
    struct xs_resource        *depth_twins[64];
    UINT32                     depth_twin_count;
    struct vkd3d_buffer_zero_range *pending_zero;
    UINT32                     pending_zero_count;
    UINT32                     pending_zero_cap;
#define XS_DESC_STRIPE_COUNT 64u
#define XS_DESC_STRIPE_MASK  (XS_DESC_STRIPE_COUNT - 1u)

    struct { SRWLOCK lock; BYTE pad[64 - sizeof(SRWLOCK)]; } desc_stripe_locks[XS_DESC_STRIPE_COUNT];
    CRITICAL_SECTION           upload_lock;
    SRWLOCK                    desc_global_lock;
    SRWLOCK                    texture_view_lock;
    bool                       desc_stripe_enabled;
    CRITICAL_SECTION           pool_lock;
    struct xs_mem_pool         mem_pools[XS_MEM_POOL_COUNT];
    CRITICAL_SECTION           pso_locks[64];
    bool                       has_vram_stride_buf;

    /* Async PSO compilation & background precompile pool (16 workers).
     * Rings: [0]=URGENT_SCREEN, [1]=URGENT_WORLD, [2]=PRECOMPILE_MESH, [3]=PRECOMPILE_CS,
     *        [4]=HEAVY (1..4 MiB SPV, 4 workers), [5]=GIANT (>= 4 MiB SPV, 1 worker). */
    CRITICAL_SECTION           precompile_lock;
    CONDITION_VARIABLE         precompile_cv;
    CRITICAL_SECTION           pso_ready_lock;
    CONDITION_VARIABLE         pso_ready_cv;
    struct xs_precompile_ring  precompile_rings[6];
    struct xs_precompile_worker precompile_args[16];
    bool                       precompile_pair_wait;
    HANDLE                     precompile_threads[16];
    UINT32                     precompile_thread_count;
    HANDLE                     pso_host_sem;   /* caps concurrent heavy (1..4 MiB SPV) compiles to bound peak RSS */
    HANDLE                     pso_in3d_sem;   /* caps concurrent host PSO compiles to 3 workers during active 3D gameplay */
    UINT32                     pso_inflight_stages[32]; /* active shader stage tags being compiled (precompile_lock) */
    CRITICAL_SECTION           pso_giant_lock; /* unused: kept for its Initialize/Delete pairing */
    HANDLE                     pso_giant_sem;  /* caps concurrent giant (>= 4 MiB SPV) compiles (XS_GIANT_PARALLEL) */
    LONG                       giant_workers;  /* precompile workers that take giant PSOs, = the cap */
    volatile LONG              precompile_stop;
    volatile LONG              in_3d_world;
    volatile LONG              frame_world_wait_ms;
    volatile LONG              frame_screen_wait_ms;
    volatile LONG              frame_pso_drops;
    LONG64                     frame_pso_deadline;   /* tick (ms) until which draws of this frame may wait for pipelines; 0 = unset */
    volatile LONG              frame_compute_wait_ms; /* time dispatches of this frame already waited for their pipelines */
    LONG64                     last_present_ms;      /* tick of the last present (pipeline waits stop when it is too old) */
    struct xs_cmd_queue       *present_queue;        /* queue of the last present (dump_present_lock), for keep-alive presents */
    volatile LONG              frame_left_out;       /* dispatches of left-out passes this frame (not drops) */
    volatile LONG              precompile_enq[6];
    volatile LONG              precompile_done[6];
    volatile LONG              precompile_inflight;      /* items currently queued or building on rings 0,1,4,5 */
    volatile LONG              precompile_gate_waiters;  /* threads halted at 3D entry waiting for cached/queued PSOs */
    volatile LONG              precompile_gate_pumper;   /* single waiter driving loading-screen keepalive presents */

    /* Device-owned cache of placed textures lazily created for CreatePlacedRawSRV/UAVX */
    SRWLOCK                    raw_va_lock;
    struct xs_desc_heap       *desc_heap_by_id[256];
    struct xs_resource       **raw_placed_res;
    UINT32                     raw_placed_count;
    UINT32                     raw_placed_cap;
    struct xs_resource       **raw_va_buckets; /* XS_RAW_HASH_BUCKETS (65536) exact-VA hash table */
    struct xs_resource       **raw_dirty_list;
    struct xs_resource        *static_upload_views;
    UINT64                     static_upload_bytes;
    UINT32                     static_upload_watch_count;
    UINT32                     raw_dirty_count;
    UINT32                     raw_dirty_cap;
    UINT32                     raw_cold_cursor;
    UINT64                     raw_va_min;
    UINT64                     raw_va_max;
    /* ... and of when they go again (resource.c, xs_device_sweep_host_copies) */
    UINT64                     raw_host_bytes[2];   /* host memory of the listed copies: [0] video, [1] system (dev->lock) */
    UINT64                     raw_tex_sysmem_bytes;/* non-buffer raw texture copies spilled to system memory (dev->lock) */
    UINT64                     last_watch_sync_seq; /* last sched_enq_seq covered by xs_sched_pump watch sync (submit_lock) */
    ULONGLONG                  last_watch_sync_ms;
    UINT                       last_watch_sync_flags;
    ULONGLONG                  raw_sweep_ms;        /* tick of the last sweep */
    volatile LONG              raw_sweep_busy;      /* a sweep is running */
    PTP_WORK                   raw_sweep_work;
    struct xs_raw_sweep       *raw_sweep_result;
    UINT32                     raw_sweep_count;     /* sweeps so far */
    UINT64                     raw_dropped;         /* copies dropped so far, and their host memory as above */
    UINT64                     raw_dropped_bytes[2];
    volatile LONG              raw_stat_new, raw_stat_hit;       /* since the last RAW_SWEEP line: copies made, and
                                                                  * requests answered by a copy that was there */
    volatile LONG              raw_stat_views[XS_RAW_AT_COUNT];  /* ... views of copies created, by place of the slot */
    volatile LONG              pending_tex_total;
    volatile LONG              pending_tex_held_stat;
    volatile LONG              pending_tex_pub_stat;
    volatile LONG              stale_gen_stat;
    volatile LONG              retired_texture_slots, retired_texture_unmapped;
    volatile LONG              raw_dirty_overflow_stat;
    UINT64                     pool0_video_free_bytes;

    /* Deferred host Vulkan resource release queue (prevents GPU MMU faults when title frees placed wrappers in-flight) */
    struct xs_retired_host_res *retired_res;
    UINT32                      retired_count;
    UINT32                      retired_cap;
    UINT32                      retired_first;
    bool                        retired_unordered;
    UINT32                      placed_cold_cursor;
    UINT32                      collect_gen;    /* stamp of the current dirty-placed collection */
    LONG                        placed_uav_buf_count;
    UINT64                      last_shadow_verify_frame;
    volatile UINT64             dbg_present_count;
    volatile LONG               present_waiting;
    struct xs_sparse_state     *sparse;
    struct wine_d3d12_uniform_buffer_limits host_uniform_buffer_limits;
    struct xs_watch_plan       *watch_plan;
    wine_d3d12_set_scarlett_descriptor_table set_scarlett_descriptor_table;
    wine_d3d12_create_wide_buffer_srv create_wide_buffer_srv;
    BOOL (CDECL *create_raw_window_srv)(ID3D12Device *, ID3D12Resource *, UINT64, UINT64, D3D12_CPU_DESCRIPTOR_HANDLE);
    BOOL (CDECL *create_ssbo_srv)(ID3D12Device *, ID3D12Resource *, UINT64, UINT64, D3D12_CPU_DESCRIPTOR_HANDLE);
    BOOL (CDECL *create_ssbo_uav)(ID3D12Device *, ID3D12Resource *, UINT64, UINT64, D3D12_CPU_DESCRIPTOR_HANDLE);
    HRESULT (CDECL *create_ssbo_root_sig)(ID3D12Device *, const void *, SIZE_T, REFIID, void **);
    HRESULT (CDECL *create_quad_root_sig)(ID3D12RootSignature *, const void *, SIZE_T, UINT, ID3D12RootSignature **);
    void (CDECL *set_quad_mask)(ID3D12GraphicsCommandList *, ID3D12RootSignature *, UINT);
    UINT64 stage_device_id;
    struct xs_va_history va_history; /* published with va_index.change */
    UINT64 placed_watch_generation; /* changes when a placed buffer enters or leaves the scan (dev->lock) */
    struct xs_desc_heap *deferred_view_heap; /* always collected at submit while registered */
    volatile LONG64 texture_view_epoch; /* advances before any immutable texture view is retired */
    ID3D12PipelineState *indirect_batch_pso;
    UINT indirect_batch_source_size;
    ID3D12CommandSignature *mesh_merge_signature;
    ID3D12CommandSignature *mesh_stride_signatures[64];
    bool mesh_merge_direct;
    bool compute_batch_enabled;
    bool volatile_buffer_clear;
    HRESULT (CDECL *create_mesh_merge_root)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *, ID3D12RootSignature **, UINT *);
    HRESULT (CDECL *bind_mesh_merge)(ID3D12GraphicsCommandList *, UINT64, UINT64 *);
    HRESULT (CDECL *set_mesh_merge_view)(ID3D12GraphicsCommandList *, UINT64, UINT, UINT64);
    BOOL packed_float16;
    bool host_vrs_unsupported;
    bool packed_float16_fma;
    struct xs_pool_fit *pool_fits[XS_MEM_POOL_COUNT];
    SRWLOCK pool_growth[XS_MEM_POOL_COUNT];
    CONDITION_VARIABLE transient_write_idle;
    wine_d3d12_create_wide_buffer_srv create_raw_metadata_view;
    UINT32 transient_writes[4];
    struct xs_mirror_pages *mirror_map;
    volatile LONG sparse_legacy_watch_intervals; /* number of intervals in the last legacy watch scan */
    SRWLOCK epoch_queues_lock;
    struct xs_watch_scatter *watch_scatter;
    ID3D12RootSignature *linear_upload_root;
    ID3D12PipelineState *linear_upload_pso;
    bool linear_upload_attempted;
    struct xs_texture_snapshot texture_upload_snapshots[XS_TEXTURE_PACK_WORKERS]; /* reused under upload_lock */
    struct xs_texture_upload_storage *texture_upload_storage; /* reused under upload_lock */
    ID3D12RootSignature *indirect_two_source_rs;
    ID3D12PipelineState *indirect_two_source_pso;
    bool placed_watch_snapshot_active; /* dev->lock, at most one upload scan */
    bool placed_watch_notified; /* dev->lock, consume on a buffer snapshot */
    struct xs_resource *placed_watch_retired; /* final releases during the borrowed scan */
    bool wide_buffer_robust_reads;
    bool host_push_root_cbv;
    BOOL (CDECL *supports_static_upload_srv_range)(ID3D12Device *, UINT64, UINT64);
    struct xs_resource *static_upload_watch_views;
    UINT32 static_upload_count;
    struct xs_resource **static_upload_cache;
    UINT32 static_upload_cache_capacity, static_upload_cache_count;
    bool static_upload_snapshot_active; /* dev->lock, serialized by the collector */
    struct xs_upload_chunk *upload_pending; /* fenced batches under upload_lock */
    struct
    {
        struct xs_resource *resource;
        bool add;
    } placed_watch_changes[16]; /* dev->lock, applied after the borrowed scan */
    UINT32 placed_watch_change_count;
    SRWLOCK indirect_upload_lock;
    struct xs_upload_slab *indirect_upload_available;
    UINT32 indirect_upload_free_count;
    struct xs_indirect_upload *indirect_upload_large;
    UINT64 indirect_upload_large_bytes;
    UINT64 indirect_upload_large_allocated, indirect_upload_large_freed, indirect_upload_large_hits;
    UINT32 indirect_upload_slab_count, indirect_upload_slab_peak;
    struct xs_desc_flush_pool *desc_flush_pool;
    ID3D12RootSignature *indirect_initializer_rs;
    ID3D12PipelineState *indirect_initializer_pso;
    bool indirect_initializer_enabled, indirect_initializer_attempted;
    HRESULT (CDECL *add_mesh_merge_view)(ID3D12GraphicsCommandList *, UINT64, UINT64, UINT *);
    UINT mesh_merge_draw_limit;
    HRESULT (CDECL *create_mesh_address_root)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *, ID3D12RootSignature **, UINT *);
    HRESULT (CDECL *get_mesh_address)(ID3D12GraphicsCommandList *, UINT64, UINT *);
    HRESULT (CDECL *bind_mesh_address)(ID3D12GraphicsCommandList *, UINT64, UINT);
    /* Persistent threadpool work & scratch state for multi-core watch/full-scan diffing (upload_lock) */
    PTP_WORK full_scan_work;
    struct xs_uav_full_scan_ctx *full_scan_ctx;
    PTP_WORK ww_diff_work;
    PTP_WORK ww_copy_work;
    struct xs_ww_diff_ctx *ww_diff_ctx;
    PTP_WORK tex_detile_work;
    void *tex_detile_pack;
    struct xs_stage_watch_cache *stage_watch_cache;
    struct xs_stage_watch_cache *desc_worker_watches[12];
    void                        *desc_scan_job;
    PTP_WORK                     desc_scan_work;
    CRITICAL_SECTION submit_lock; /* serializes host queue submissions outside sched_lock (order: submit_lock -> sched_lock) */
    UINT64 sched_enq_seq; /* monotonic sequence for held items under sched_lock */
    /* Per-frame execution counters for the top-right metrics HUD (flushed on CL Close / ExecuteCommandLists) */
    volatile LONG hud_draws, hud_dispatches, hud_meshes, hud_indirects;
    volatile LONG hud_pso_binds, hud_barriers, hud_copies;
    volatile LONG hud_q_submits[4], hud_q_cls;
    volatile LONG last_frame_left_out;
    /* Opt-in Streamline 2.14.16 DLSS-G state (NULL when XS_DLSSG is off) */
    struct xs_dlssg_state *dlssg;
    struct xs_linear_pool *linear_pool;
    SRWLOCK raw_mirror_lock; /* implicit root buffer creation, before dev->lock */
    UINT64 wbuf_changed_groups; /* dev->lock, changes since the last borrowed snapshot */
    SRWLOCK fence_list_lock; /* leaf lock guarding live xs_fence list for device-removal poisoning */
    struct xs_fence *fences_head;
    volatile LONG fences_poisoned;
    ID3D12Fence *removal_fence; /* never signaled; wakes removal_event on host device removal */
    HANDLE removal_event;
    struct xs_spill_reserve spill[XS_MEM_POOL_COUNT]; /* unused L0 heaps under the matching pool_growth lock */
    SRWLOCK large_upload_lock;
    struct xs_large_upload_heap *large_upload_heaps;
    UINT large_upload_heap_count;
    bool large_upload_slabs;
    struct xs_mesh_plan *mesh_plan;
};
void xs_linear_pool_release(struct xs_linear_pool *pool);
void xs_linear_invalidate_locked(struct xs_device *dev, UINT64 base, UINT64 size);
C_ASSERT(offsetof(struct xs_device, m_NullConstantBufferAddress) == 0x10);
C_ASSERT(offsetof(struct xs_device, m_OutOfLineFlags) == 0x18);

struct xs_uav_tile
{
    struct gameos_read_epoch epoch;
    bool confirmed;
};

struct xs_resource
{
    struct xs_unknown_hdr     hdr;
    struct xs_priv_store      priv;
    struct xs_device         *dev;
    D3D12_RESOURCE_DESC       desc;
    D3D12_RESOURCE_DESC1      desc1;
    D3D12_HEAP_PROPERTIES     heap_props;
    D3D12_HEAP_FLAGS          heap_flags;
    D3D12_RESOURCE_STATES     current_state;
    D3D12_GPU_VIRTUAL_ADDRESS xbox_va;
    D3D12_GPU_VIRTUAL_ADDRESS host_va;
    UINT64                    size_bytes;
    UINT32                    xg_layout;
    UINT32                    validation_flags;
    ID3D12Resource           *host_res;
    struct xs_texture_view   *texture_views;
    UINT64                    texture_upload_epoch; /* first host copy is current after this submit epoch */
    ID3D12Resource           *upload_res;
    ID3D12Resource           *uav_depth_twin;
    DXGI_FORMAT               uav_depth_twin_fmt;
    ID3D12Resource           *uav_stencil_twin;
    ID3D12DescriptorHeap     *uav_depth_twin_srv_heap;
    struct xs_light_views   *light_views;
    ID3D12DescriptorHeap     *uav_depth_dsv_heap;
    volatile LONG             uav_twin_dirty; /* bit 0: depth twin written, bit 1: stencil twin written */
    D3D12_RESOURCE_DESC       host_desc;
    UINT32                    host_base_mip;
    bool                      host_is_pooled;
    UINT64                    vram_bytes;      /* device-local bytes charged to dev->vram_placed_bytes */
    bool                      host_in_sysmem;  /* backing is in system memory, including driver fallback */
    UINT8                     host_pool_idx;
    UINT32                    host_pool_block;
    UINT64                    host_pool_off;
    UINT64                    host_pool_size;
    void                     *cpu_ptr;
    void                     *xmem_committed_ptr;
    void                     *mapped_upload_ptr;
    BYTE                     *uav_buf_shadow;
    void                     *uav_watch_alloc_base;
    bool                      uav_watch_active;
    bool                      uav_watch_initial;
    UINT8                     uav_watch_retry;     /* submissions since the last attempt to (re)arm the write watch */
    bool                      uav_shadow_on_heap;
    bool                      uav_watch_notified;  /* storage or mapping event, under dev->lock */
    UINT64                    dbg_watch_compared, dbg_watch_uploaded;
    UINT32                    dbg_watch_copies;
    UINT64                    dbg_meter_copy; /* texture-copy byte offset and count, for XS_EXPOSURE_TRACE */
    void                     *xg_comp;
    UINT32                    xg_mips;
    UINT32                    xg_slices;
    UINT32                    xg_sub_count;
    UINT64                   *xg_sub_off;
    UINT64                   *xg_sub_len;
    bool                      is_placed_x;
    bool                      is_raw_placed;
    bool                      in_raw_dirty_list;
    UINT32                    ei_spacing; /* learned distance between single-record indirect executes reading it */
    struct xs_resource       *raw_hash_next, **raw_hash_prev;
    struct xs_resource       *static_upload_next, **static_upload_prev;
    bool                      static_upload_watch, static_upload_initial;
    bool                      static_upload_partial; /* whole-view checksum predates a page refresh */
    UINT8                     static_upload_clean_streak; /* consecutive unchanged full-hash scans */
    /* host copy of a raw title texture (is_raw_placed), see xs_device_sweep_host_copies in resource.c */
    UINT32                    wbuf_idx;           /* slot in dev->wbuf_cache[] (dev->lock) */
    UINT32                    raw_index;          /* slot in dev->raw_placed_res[], ~0u = not listed (dev->lock) */
    UINT8                     raw_idle;           /* enum xs_raw_idle_state, changed under dev->lock */
    bool                      raw_host_sysmem;    /* its host memory is in a system-memory pool block */
    bool                      defer_host_release; /* xs_resource_free_body: the host image leaves through the retire queue */
    bool                      swept_raw_release;  /* dropped by RAW_SWEEP (0 descriptor refs verified across 2 sweeps) */
    bool                      raw_deferred_dirty; /* stream_dirty arrived while idle; replay on reuse */
    bool                      raw_deferred_remap; /* remap arrived while idle; replay on reuse */
    ULONGLONG                 raw_touch_ms;       /* when it was made or last asked for (dev->lock) */
    UINT64                    raw_use_generation; /* changes when a caller obtains the cached copy (dev->lock) */
    UINT64                    raw_host_bytes;     /* host memory it takes */
    UINT32                    raw_range_head;     /* first entry in raw_range_index (dev->lock) */
    bool                      is_tiled;
    bool                      owns_cpu_mem;
    bool                      cpu_dirty;
    bool                      stream_dirty;       /* frame-boundary streamed/remapped texture recheck */
    bool                      gpu_written;        /* GPU wrote this texture (RT/DS/UAV/Copy/Resolve): never overwrite from CPU */
    bool                      cpu_read_mapped;    /* title explicitly Map()ped this GPU-written texture for CPU read */
    bool                      is_implicit_raw_va; /* implicit UAV buffer created by xs_find_or_create_raw_va */
    UINT64                    raw_va_touch_frame; /* last dbg_present_count when implicit raw VA buffer was used */
    UINT64                    uploaded_subres_mask;
    UINT32                    uploaded_subres_count;
    UINT64                    last_upload_checksum;
    UINT64                    last_full_checksum; /* full-content checksum for tiled stream rechecks */
    ULONGLONG                 last_scan_ms;
    ULONGLONG                 last_change_ms;
    UINT32                    collect_gen;    /* collection that last took it as a candidate */
    struct xs_sparse_view    *sparse;
    struct xs_texture_footprint *xg_host_footprints; /* owned by the texture, populated under upload_lock */
    bool                      xg_upload_all_mips;
    struct gameos_read_epoch  texture_read_epoch; /* collection lock, covers cpu_ptr through size_bytes */
    UINT64                    texture_readable;
    struct gameos_read_epoch  static_upload_read_epoch; /* full private mirror or readable prefix of a scanned view */
    bool                      placed_watch_registered;
    struct xs_resource       *placed_watch_retired_next;
    union
    {
        struct gameos_read_epoch static_upload_watch_epoch; /* private watch eligibility, under upload_lock */
        struct gameos_read_epoch static_upload_mirror_epoch; /* non-private content, under the collector */
    };
    union
    {
        UINT64                static_upload_watch_base; /* private write watch, under upload_lock */
        UINT64                static_upload_readable;   /* untracked view, under the collector */
    };
    union
    {
        UINT64                static_upload_watch_generation; /* private write watch */
        struct gameos_read_epoch *static_upload_wide_epochs; /* non-private views over 64 KiB through 2 MiB */
        struct xs_static_upload_region *static_upload_regions; /* non-private views larger than 2 MiB */
        struct xs_linear_upload_watch *linear_upload_watch; /* non-buffer, under the collector */
    };
    bool                      static_upload_window;
    UINT32                    xg_linear_plane_pitch;
    UINT64                    texture_upload_probe; /* predicts where to run the full linear checksum */
    UINT32                    va_registry_slot; /* one-based index in dev->va_nodes, dev->lock */
    UINT64                    host_bda; /* cached VkDeviceAddress of host_res buffer (0 = unknown/unsupported) */
    struct xs_uav_tile       *uav_tiles; /* per 64 KiB of upload shadow, under upload_lock */
    struct gameos_watch_slice *uav_coverage; /* readable runs of a partially resident buffer, under upload_lock */
    UINT32                    uav_coverage_count;
};

/* A GPU write, a readback merge or a rollback can alter the shadow
 * independently of guest page protection. Discard the affected proofs. */
static inline void xs_uav_invalidate_tiles(struct xs_resource *res, UINT64 offset, UINT64 size)
{
    UINT64 i;

    if (!res->uav_tiles || !size || offset >= res->desc.Width) return;
    size = min(size, res->desc.Width - offset);
    for (i = offset >> 16; i <= (offset + size - 1) >> 16; ++i)
    {
        res->uav_tiles[i].confirmed = false;
        res->uav_tiles[i].epoch.sequence = 0;
    }
}

static inline void xs_resource_mark_cpu_dirty(struct xs_resource *res)
{
    __atomic_store_n(&res->cpu_dirty, true, __ATOMIC_RELEASE);
}

static inline bool xs_buffer_has_current_host_backing(const struct xs_resource *res)
{
    return res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            && (!res->is_placed_x || !res->cpu_ptr
                || (!res->mapped_upload_ptr && (res->uav_buf_shadow || res->sparse)));
}

/* An inline V# names an address, so it need not hold a resource pointer.
 * At use, match the installed host range against the caller's live resource.
 * Looking up the guest address again could select a newer overlapping buffer. */
static inline bool xs_buffer_srv_targets(const struct xs_desc_entry *view,
        const struct xs_resource *res, UINT64 bytes)
{
    UINT64 offset;

    if (view->kind != XS_DESC_SRV || view->needs_population || !bytes || bytes > view->size_bytes
            || res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || view->gpu_va < res->xbox_va)
        return false;
    offset = view->gpu_va - res->xbox_va;
    if (offset >= res->desc.Width || bytes > res->desc.Width - offset) return false;
    if (view->res) return view->res == res;

    return view->is_buf_srv && !view->staged_q_gen && res->host_res && res->host_va
            && view->staged_host_sz >= bytes && view->staged_host_va >= res->host_va
            && view->staged_host_va - res->host_va == offset;
}

static inline UINT32 xs_native_buffer_va_generation(const struct xs_device *dev, UINT64 generation)
{
    return generation <= UINT_MAX && !(generation & 1)
            && generation == ReadAcquire64(&dev->va_index.change) ? (UINT32)generation : 0;
}

struct xs_heap
{
    struct xs_unknown_hdr     hdr;
    struct xs_priv_store      priv;
    struct xs_device         *dev;
    D3D12_HEAP_DESC           desc;
    ID3D12Heap               *host_heap;
    D3D12_GPU_VIRTUAL_ADDRESS gpu_va;
    void                     *cpu_base;
    bool                      owns_cpu_mem;
};

struct xs_desc_pending_page
{
    UINT32 generation;
    UINT16 newer, older; /* one-based host pool indices */
};

struct xs_stride_dirty
{
    UINT64 pages[40]; /* one bit per 4 KiB page, covers 10 MiB */
    LONG pending;
};

struct xs_desc_heap
{
    struct xs_unknown_hdr       hdr;
    struct xs_priv_store        priv;
    struct xs_device           *dev;
    D3D12_DESCRIPTOR_HEAP_DESC  desc;
    ID3D12DescriptorHeap       *host_heap;
    UINT32                      heap_id;
    UINT32                      host_num_descs;
    UINT32                      xbox_inc;
    UINT32                      host_inc;
    BYTE                       *shadow_cpu;
    bool                        shadow_from_xmem;
    bool                        shadow_external;
    bool                        shadow_watch_active;
    bool                        shadow_watch_initial;
    bool                        is_detached;
    bool                        immutable_views;
    LONG                        next_detached_slot;
    struct xs_desc_entry       *entries;
    D3D12_CPU_DESCRIPTOR_HANDLE host_cpu_start;
    D3D12_GPU_DESCRIPTOR_HANDLE host_gpu_start;
    ID3D12Resource             *stride_buf;
    UINT32                     *stride_ptr;
    UINT32                      stride_elems;
    bool                        stride_vram;
    bool                        stride_gpu_init;
    struct xs_stride_dirty      stride_dirty[8];
    UINT64                      rt_generation;
    UINT16                     *ring_pt;          /* xbox page -> host page (0 = unmapped), paged heaps only */
    UINT16                     *pool_owner;       /* pool page -> xbox page + 1 (0 = free) */
    UINT32                     *pool_touch;       /* pool page -> last frame touched */
    UINT64                     *pool_touch_epoch; /* pool page -> device submit epoch when last touched */
    UINT32                     *pool_gen;         /* pool page -> generation incremented on every (re)map */
    UINT32                      pool_cursor;
    SRWLOCK                     page_lock;        /* leaf lock: never take another lock while holding it */
    SRWLOCK                     twin_lock;        /* protects typed_twins / typed_twin_slot / raw_window */
    SRWLOCK                     watch_admit_lock; /* serializes non-evicting watch_pages admission */
    SRWLOCK                     flush_lock;       /* serializes xs_desc_flush_pending_pages per heap */
    SRWLOCK                     raw_snap_lock;    /* protects raw_srv_snapshots on detached snapshot heap */
    struct xs_desc_pending_page *pending_pages;   /* one population per host assignment */
    UINT32                      pending_count;
    SRWLOCK                     pending_tex_lock; /* leaf lock protecting pending_textures */
    volatile LONG               pending_tex_count;
    struct xs_desc_texture_pending *pending_textures; /* compatible texture swaps held until their upload */
    bool                        publishing_textures;
    ID3D12DescriptorHeap       *null_page_src;    /* 256 null CBVs used to initialise newly mapped pages */
    UINT32                     *typed_twin_slot; /* primary host slot -> 1-based typed twin offset */
    struct xs_typed_twin       *typed_twins;
    UINT32                     *typed_twin_buckets;
    struct xs_twin_range        twin_range[2]; /* ordinary, wide raw */
    UINT64                      typed_twin_safe_epoch;
    UINT32                      border_color_table[4];
    struct xs_desc_watch_page  *watch_pages;
    UINT16                      watch_page_count;
    UINT16                      watch_page_limit;
    UINT32                      watch_pages_used;
    struct xs_desc_table_cache *table_cache;
    UINT64                     *raw_copy_slots; /* raw SRV and UAV copies, protected by desc_lock */
    struct xs_texture_index    *texture_index; /* explicit texture copies, separate from copied entry data */
    UINT16                     *watch_page_map; /* guest watch block to retained page, one-based */
    UINT32                      watch_replace_seed;
    UINT16                      pool_pins[XS_DESC_POOL_PAGES]; /* page population and retirement may overlap */
    UINT16                      pending_head;     /* newest queued host pool index, one-based */
    struct xs_desc_eviction    *eviction;
    struct xs_raw_srv_snapshot *raw_srv_snapshots;
    struct xs_detached_ring    *detached_ring;
    struct xs_retired_wide_twin *retired_wide_twins;
    UINT32                      retired_wide_twin_count;
    bool                        raw_metadata_view;
    UINT32                     *pending_tex_bits; /* allocated on first hold, one bit per destination */
};

struct xs_root_table_range
{
    D3D12_DESCRIPTOR_RANGE_TYPE range_type;
    UINT32                      offset_in_descs;
    UINT32                      num_descs;
};

#define XS_MAX_TABLE_RANGES 16

struct xs_root_param
{
    D3D12_ROOT_PARAMETER_TYPE  type;
    D3D12_SHADER_VISIBILITY    visibility;
    UINT32                     shader_reg;
    UINT32                     reg_space;
    UINT32                     num_dwords;
    UINT32                     user_data_offset;
    UINT32                     host_param_index;
    UINT32                     vk_binding;   /* binding in root_desc_set for CBV/SRV/UAV */
    UINT32                     pc_offset;    /* byte offset in PushConstant for 32BIT_CONSTANTS */
    UINT32                     table_idx;    /* sequential descriptor table index (0, 1, ...) */
    UINT32                     num_ranges;
    UINT32                     table_sync_end; /* max (offset + count) across ALL declared ranges */
    struct xs_root_table_range ranges[XS_MAX_TABLE_RANGES];
};

struct xs_static_sampler_info
{
    UINT32 filter;
    UINT32 addr_u;
    UINT32 addr_v;
    UINT32 addr_w;
    UINT32 cmp_func;
    UINT32 border_color;
};

struct xs_mesh_batch_layout
{
    ID3D12RootSignature *host_rs;
    UINT descriptor_set, record_dwords, address_offset;
    bool addresses, shared_srv;
};

struct xs_root_sig
{
    struct xs_unknown_hdr       hdr;
    struct xs_priv_store        priv;
    struct xs_device           *dev;
    ID3D12RootSignature        *host_rs;
    D3D12_ROOT_SIGNATURE_FLAGS  orig_flags;
    UINT32                      num_params;
    struct xs_root_param       *params;
    UINT32                      total_user_data_dwords;
    UINT32                      num_static_samplers;
    struct xs_static_sampler_info static_samplers[64];
    UINT32                      vk_set_count;
    UINT32                      root_desc_set;
    UINT32                      static_samp_set;
    UINT32                      total_pc_const_bytes;
    UINT32                      desc_table_pc_offset;
    UINT32                      num_desc_tables;
    bool                        has_root_descs;
    bool                        has_root_srv;
    bool                        ssbo_root_srv;
    bool                        is_direct_indexed;
    bool                        has_inline_sampler_slots;
    UINT64                      blob_hash;
    void                       *orig_blob;
    SIZE_T                      orig_blob_size;
    struct xs_mesh_batch_layout mesh_merge, mesh_merge_texel;
    UINT                       mesh_merge_srv;
    ID3D12RootSignature        *compute_batch_rs;
    INIT_ONCE                   quad_once;
    ID3D12RootSignature        *quad_rs;
    UINT                       compute_batch_dwords;
    bool                       compute_batch_cbv;
    UINT16                     compute_batch_max_records;
    struct xs_prepared_mesh   *prepared_meshes;
};

static inline UINT32 xs_root_push_bytes(const struct xs_root_sig *rs)
{
    return rs->num_desc_tables ? rs->desc_table_pc_offset + rs->num_desc_tables * 4u : rs->total_pc_const_bytes;
}

/* The SSBO root signature appends one displacement per Vulkan root binding.
 * The ordinary guest layout and physical-address draw records stay unchanged. */
static inline UINT32 xs_root_view_end(const struct xs_root_sig *rs, bool ssbo)
{
    UINT32 i, end = xs_root_push_bytes(rs);

    if (ssbo && rs->params)
        for (i = 0; i < rs->num_params; ++i)
            if (rs->params[i].type == D3D12_ROOT_PARAMETER_TYPE_SRV
                    || rs->params[i].type == D3D12_ROOT_PARAMETER_TYPE_UAV
                    || rs->params[i].type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                end += sizeof(UINT32);
    return end;
}

static inline UINT32 xs_quad_mask_offset(const struct xs_root_sig *rs, bool ssbo)
{
    UINT32 i;

    for (i = 0; i < rs->num_params; ++i)
    {
        const struct xs_root_param *param = &rs->params[i];

        if (param->type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && param->num_dwords % 4)
            return param->pc_offset + param->num_dwords * 4u;
    }
    return xs_root_view_end(rs, ssbo);
}

struct xs_shader_blob
{
    void  *data;
    SIZE_T size;
};

/* Shader translation options carried alongside the A8 render-target mask. */
#define XS_SHADER_QUAD_MASK_SHIFT 8
#define XS_SHADER_QUAD_MASK_FLAGS (0xfu << XS_SHADER_QUAD_MASK_SHIFT)
/* Full coverage uses the unmodified pipeline, leaving this encoding for dynamic coverage. */
#define XS_QUAD_MASK_DYNAMIC 0xfu
/* The shader compiler uses SPV_KHR_shader_ballot when the device enabled it. */
#define XS_SHADER_KHR_BALLOT (1u << 12)
/* Use core subgroup vote/ballot forms when the device lacks the KHR extensions. */
#define XS_SHADER_CORE_VOTE (1u << 13)
#define XS_SHADER_COHERENT_HEAP_SSBO_UAV (1u << 14)
#define XS_SHADER_SSBO_ROOT_UAV (1u << 15)
#define XS_SHADER_SSBO_BUF_UAV (1u << 16)
#define XS_SHADER_SSBO_ROOT_SRV (1u << 17)
#define XS_SHADER_SSBO_ROOT_FLAGS (XS_SHADER_SSBO_ROOT_SRV | XS_SHADER_SSBO_ROOT_UAV)
#define XS_SHADER_SSBO_BUF_SRV (1u << 18)
#define XS_SHADER_VECTOR_RAW_METADATA (1u << 19)
#define XS_SHADER_RAW_WINDOW (1u << 20)
#define XS_SHADER_PACKED_FLOAT16_FMA (1u << 21)
#define XS_SHADER_WIDE_BUFFER_ROBUST_READS (1u << 22)
#define XS_SHADER_BUFFER_EXEC_GUARD (1u << 23)
#define XS_SHADER_PACKED_FLOAT16 (1u << 24)
#define XS_SHADER_WIDE_BUFFER_SRV (1u << 25)
#define XS_SHADER_IRRADIANCE_EXACT (1u << 26)
/* Bit 26 is stage-specific. The irradiance variant is compute-only. */
#define XS_SHADER_COMPACT_MESH_IO (1u << 26)
#define XS_SHADER_WATER_WAVE_EXACT (1u << 27)
#define XS_SHADER_IMAGE_ATOMIC64 (1u << 28)
#define XS_SHADER_PACKED_B5_UAV (1u << 29)
#define XS_SHADER_FRAGMENT_BARYCENTRIC (1u << 30)
#define XS_SHADER_MS_NO_PS (1u << 31)

static inline UINT32 xs_blob_tag(const struct xs_shader_blob *b)
{
    const BYTE *p = b ? (const BYTE *)b->data : NULL;
    if (!p || b->size < 8) return 0;
    return ((UINT32)p[4] << 24) | ((UINT32)p[5] << 16) | ((UINT32)p[6] << 8) | p[7];
}

/* POD graphics state saved with an observed mesh pipeline. Shaders and the root
 * signature live beside it. Version 1 has no input layout and no stream output. */
#define XS_OBSERVED_GFX_VERSION 1u
struct xs_observed_gfx_state
{
    UINT32 version;
    UINT32 depth_bounds;
    UINT32 sample_mask;
    UINT32 num_render_targets;
    UINT32 ib_strip_cut;
    UINT32 topology;
    UINT32 dsv_format;
    UINT32 sample_count;
    UINT32 sample_quality;
    UINT32 node_mask;
    UINT32 flags;
    UINT32 rtv_formats[8];
    D3D12_BLEND_DESC blend;
    D3D12_RASTERIZER_DESC rasterizer;
    D3D12_DEPTH_STENCIL_DESC depth;
};

struct xs_pso
{
    struct xs_unknown_hdr            hdr;            /* +0x00 */
    UINT32                           m_Packet[8];    /* +0x10..+0x2F (read unconditionally by SetPipelineState!) */
    struct xs_priv_store             priv;
    struct xs_device                *dev;
    bool                             is_compute;
    bool                             is_mesh;
    bool                             is_bvh_builder;      /* a program of the title's XboxBvhBuilder.dll (see xs_pso_create_compute) */
    UINT8                            pass_class;          /* XS_PASS_* (see xs_pso_classify) */
    UINT8                            orig_ring;           /* original ring (0..3) before any heavy/giant deferral */
    bool                             stream_has_depth_state; /* the creation stream carried a depth-stencil subobject */
    bool                             depth_bounds_enable; /* DEPTH_STENCIL1.DepthBoundsTestEnable */
    bool                             domain_mesh_1d;      /* Opt-in compact indirect argument convention. */
    bool                             compact_mesh_io;
    volatile LONG                    compile_done;
    volatile LONG                    used_compute_captured;
    bool                             compile_failed;
    bool                             unsafe;          /* a stage has UNHANDLED translation gaps (XS_STRICT) */
    UINT32                           cs_group_threads[3]; /* compute: threads per group and dimension (0 = not read yet) */
    UINT32                           table_acc[96];   /* static table accesses of all stages (XS_KIND_CHECK) */
    UINT32                           table_acc_count;
    bool                             rect_compile_attempted;
    bool                             has_rect_gs;
    bool                             compile_requested; /* First actual use, protected by precompile_lock. */
    volatile LONG                    urgent_queued;
    volatile LONG                    rect_urgent_queued;
    volatile LONG                    wait_gave_up;        /* a draw already waited for this pipeline and timed out */
    volatile LONG                    is_giant;            /* >= 4 MiB SPIR-V deferred to ring 5; do not stall frames */
    volatile LONG                    rect_compile_done;
    struct xs_root_sig              *rs;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gfx_desc;
    D3D12_COMPUTE_PIPELINE_STATE_DESC  cmp_desc;
    D3D12_INPUT_ELEMENT_DESC        *input_elems;
    char                           **semantic_names;
    UINT                             num_input_elems;
    struct xs_shader_blob            vs, ps, hs, ds, gs, cs, ms, as;
    ID3D12PipelineState             *host_pso;
    ID3D12PipelineState             *host_rect_pso;
    UINT8                            quad_pixel_mask;
    bool                             dump_indirect_record;
    bool                             dump_record_albedo;
    SRWLOCK                          quad_variant_lock;
    struct xs_pso                   *quad_variants[15];
    CRITICAL_SECTION                 compile_lock;
    bool                             indirect_read_only;
    ID3D12PipelineState             *mesh_merge_pso;
    ID3D12PipelineState             *mesh_merge_texel_pso;
    ID3D12PipelineState             *compute_batch_pso;
    bool                             volatile_buffer_clear;
    bool                             indirect_initializer;
    bool                             cull_setup, cull_batch, cull_pack;
    bool                             indexed_setup, indexed_cull;
    bool                             compute_batch_xyz;
#define XS_PSO_MAX_TABLES 8u
#define XS_PSO_SLOT_WORDS 8u /* 512 descriptor slots per root table */
    bool                             table_slots_known;
    bool                             is_dlssg_mv_pso;
    bool                             is_dlssg_hudless_pso;
    UINT32                           table_slot_max[XS_PSO_MAX_TABLES];
    UINT64                           table_slot_mask[XS_PSO_MAX_TABLES][XS_PSO_SLOT_WORDS];
    LONG                             capture_id;
    struct xs_prepared_mesh         *preload_target;
};
C_ASSERT(offsetof(struct xs_pso, m_Packet) == 0x10);

void xs_observed_gfx_state_init(struct xs_observed_gfx_state *state, const struct xs_pso *p);

static inline bool xs_mesh_preload_eligible(const struct xs_pso *p)
{
    return p->is_mesh && !p->is_compute && p->ms.size && p->rs && p->rs->orig_blob
            && !p->quad_pixel_mask && !p->num_input_elems && !p->as.size
            && !p->vs.size && !p->gs.size && !p->hs.size && !p->ds.size && !p->cs.size;
}

struct xs_fence
{
    struct xs_unknown_hdr hdr;
    struct xs_priv_store  priv;
    struct xs_device     *dev;
    ID3D12Fence          *host_fence;
    ID3D12Fence          *published_fence;
    D3D12_FENCE_FLAGS     flags;
    volatile UINT64       shadow_val;
    UINT64               *gpu_va_mem;
    struct xs_fence      *list_prev;
    struct xs_fence      *list_next;
    bool                  in_device_list;
};

#define XS_INDIRECT_BATCH_RECORDS 256u
#define XS_INDIRECT_BATCH_STRIDE 32u
#define XS_MESH_MERGE_MAX_DWORDS 64u

struct xs_indirect_job_table
{
    UINT32 count;
    UINT32 offsets[XS_INDIRECT_BATCH_RECORDS];
};

struct xs_indirect_source
{
    struct xs_resource *resource;
    ID3D12Resource *host;
    UINT64 base;
};

struct xs_indirect_upload
{
    struct xs_indirect_upload *next;
    struct xs_upload_slab *slab;
    ID3D12Resource *resource;
    BYTE *data;
    UINT64 va;
    UINT size;
    struct xs_large_upload_heap *heap;
    struct xs_indirect_upload *heap_next;
    UINT heap_offset;
};

struct xs_ia_snapshot
{
    UINT_PTR source;
    BYTE *data;
    UINT size, readable, capacity;
    D3D12_GPU_VIRTUAL_ADDRESS va;
};

struct xs_cmd_alloc
{
    struct xs_unknown_hdr   hdr;
    struct xs_priv_store    priv;
    struct xs_device       *dev;
    D3D12_COMMAND_LIST_TYPE type;
    ID3D12CommandAllocator *host_alloc;
    D3D12_COMMAND_LIST_TYPE host_type;
    SRWLOCK                 alloc_lock;
    struct xs_host_alloc   *pooled_alloc;
    BYTE                   *scratch_pool;
    UINT32                  scratch_used;
    UINT32                  scratch_cap;
    struct xs_indirect_upload *indirect_uploads, *indirect_upload;
    UINT32                  indirect_upload_offset;
    struct xs_resource    **indirect_sources;
    UINT32                  indirect_source_count, indirect_source_capacity;
    struct xs_ia_snapshot   ia_snapshot;
    UINT64 mirror_pages[192];
    struct xs_mirror_spill_ref *mirror_spills;
};
void xs_mirror_pages_release(struct xs_device *dev, UINT64 mirror_pages[192],
        struct xs_mirror_spill_ref **mirror_spills);
void xs_mirror_pages_handoff(struct xs_device *dev, struct xs_cmd_alloc *src,
        UINT64 dst_pages[192], struct xs_mirror_spill_ref **dst_spills);
void xs_mirror_pages_reset(struct xs_cmd_alloc *alloc);
void xs_device_release_indirect_upload_list(struct xs_device *dev, struct xs_indirect_upload *uploads);
void xs_mirror_pages_destroy(struct xs_device *dev);
ID3D12Resource *xs_mirror_spill_backing(const struct xs_device *dev, UINT64 va, UINT64 *offset, UINT64 *available);

/* kind: 0 = store val; 1 = store the GPU clock, 2 = store the system clock (D3D12XBOX_WRITE_VALUE_BOP_FLAG_*
 * timestamps: the value is the time at which the GPU got there) */
struct xs_dwrite { UINT64 va; UINT64 val; UINT32 size; UINT32 kind; struct xs_fence *fence; };

/* Wait32BitValueX / Wait64BitValueX: the queue runs a list up to here and then stands until the value at the
 * address compares true: (memory & mask) FUNC ref, FUNC = D3D12_COMPARISON_FUNC. The title orders the work of its
 * queues this way (its lighting compute lists wait for a value the depth pass writes at the bottom of the pipe). */
struct xs_gpu_wait { UINT64 va; UINT64 ref; UINT64 mask; UINT8 func; UINT8 size; };

/* A closed recording can belong to both the guest list and deferred submissions. */
struct xs_volatile_clear;
struct xs_host_list
{
    ID3D12GraphicsCommandList6 *list;
    LONG refcount;
    D3D12_COMMAND_LIST_TYPE type;
    struct xs_host_alloc *host_alloc;
    volatile LONG alloc_recording;
    struct xs_volatile_clear *volatile_clears;
    /* Paged-ring descriptor pages the tables bound while this piece was recorded: xbox page << 16 | host page at
     * the bind. A submission maps them again (queue.c xs_refresh_submit_pages): shaders read the page table when
     * they run, and a piece can reach the queue frames after its binds, when the pages have aged out. */
    struct xs_desc_heap *page_heap;
    UINT32 *pages;
    UINT32 page_count, page_cap;
    UINT64 page_frame;
    INT8 dlssg_mv_slot; /* XS_DLSSG: mv_pool index recorded on this piece, or -1 */
    INT8 dlssg_hl_slot; /* XS_DLSSG: hl_pool index recorded on this piece, or -1 */
    struct xs_rt_work *rt_work;
};
bool xs_submit_page_refresh_enabled(void);
void xs_note_table_pages(struct xs_host_list *recording, struct xs_desc_heap *h, UINT32 first, UINT32 count);

/* An earlier piece of a list that was cut at a wait: its own host list, the waits standing before it and the end of
 * the timeline writes / read-backs recorded in it. The piece being recorded is xs_cmd_list.host_recording. */
struct xs_cl_part
{
    struct xs_host_list *recording;
    UINT32 wait_begin, wait_count;
    UINT32 dw_end, rb_end;
};

/* Work a title queue was given that cannot run yet (see queue.c "Queue order"). */
struct xs_held;
bool xs_waits_enabled(void);
HRESULT xs_device_acquire_initial_host_alloc(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *alloc);
HRESULT xs_cmd_alloc_reset_host(struct xs_cmd_alloc *alloc);
void xs_cmd_alloc_reset_snapshots(struct xs_cmd_alloc *alloc);
void xs_cmd_alloc_release_host(struct xs_cmd_alloc *alloc);
void xs_cmd_alloc_set_host_name(struct xs_cmd_alloc *alloc, LPCWSTR name);
HRESULT xs_device_open_host_list(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *alloc, ID3D12PipelineState *pso, struct xs_host_list **out);
HRESULT xs_host_list_reopen(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *alloc, ID3D12PipelineState *pso, struct xs_host_list *recording);
UINT64 xs_host_rt_scratch(struct xs_cmd_list *cl);
HRESULT xs_host_list_close(struct xs_host_list *recording);
void xs_host_list_release_alloc(struct xs_host_list *recording);
HRESULT xs_device_get_host_list(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        ID3D12CommandAllocator *alloc, ID3D12PipelineState *pso, struct xs_host_list **out);
void xs_device_put_host_list(struct xs_device *dev, struct xs_host_list *recording);
void xs_device_destroy_host_list_pool(struct xs_device *dev);
UINT64 xs_gpu_clock_now(struct xs_device *dev);
void xs_dump_note_target(struct xs_device *dev, struct xs_resource *res, char kind, bool selected);
/* A record-time snapshot of title memory. size is the number of bytes copied
 * from src, copy_sz is the extent. Allocator-owned overflow snapshots use
 * quarter 4, generation 0 and a GPU address relative to the ring base. */
struct xs_stg_rec
{
    UINT64 ring_off, key_va, hash_lo, hash_hi;
    const void *src;
    BYTE *overflow;
    UINT32 size, copy_sz, quarter, q_gen;
};
bool xs_stage_refresh_enabled(void);
void xs_stage_refresh_snapshots(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count);
bool xs_stage_check_mode(void);
void xs_queue_stage_check(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count);
/* A binding records its mirror reads for xs_stage_sync_lists. Without a
 * recording, the mirror is refreshed immediately, with reuse during a watch scan. */
struct xs_tbl_note { struct xs_desc_heap *heap; UINT32 start, count; };
void xs_cl_note_table(struct xs_cmd_list *cl, struct xs_desc_heap *heap, UINT32 start, UINT32 count);
LONG xs_cl_resync_tables(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count);
extern __thread struct xs_stage_context
{
    struct xs_cmd_list *list;
    struct xs_stage_watch_cache *watch;
} xs_stage_context;
bool xs_read_epoch_current(const struct gameos_read_epoch *epoch);
bool xs_desc_memory_readable(const void *ptr, SIZE_T size);
bool xs_stage_capture_view(struct xs_cmd_list *cl, UINT64 va, UINT32 size, UINT64 host_va,
        struct xs_stage_ref *ref, struct gameos_read_epoch *epoch);
bool xs_stage_reuse_view(struct xs_cmd_list *cl, const struct xs_stage_ref *ref);
UINT64 xs_stage_sync_lists(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count, bool *queued_copy);
/* XS_STAGE_LATE: title memory written between a list's hand-over and its host submission (resource.c) */
struct xs_stage_late;
int xs_stage_late_mode(void);
struct xs_stage_late *xs_stage_late_capture(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count);
void xs_stage_late_addref(struct xs_stage_late *late);
void xs_stage_late_release(struct xs_stage_late *late);
UINT64 xs_stage_late_sync(struct xs_device *dev, struct xs_stage_late *const *lates, UINT count, UINT queue_type,
        UINT32 waits);
void xs_stage_late_frame(struct xs_device *dev, UINT64 frame);
struct xs_stage_watch_cache *xs_stage_watch_get_worker(struct xs_device *dev, UINT32 worker_idx);
void xs_cl_sref_reset(struct xs_cmd_list *cl);
void xs_cl_sref_merge(struct xs_cmd_list *cl, const struct xs_cmd_list *bundle);
enum xs_readback_kind
{
    XS_RB_BUFFER_DIRECT = 0,
    XS_RB_BUFFER_MERGE  = 1,
    XS_RB_RAW_VA        = 2,
    XS_RB_TEXTURE       = 3,
    XS_RB_TEX_TO_VA     = 4,
    XS_RB_PASS          = 5,
};

/* A GPU copy into title memory: the host copies into the device's read-back ring at rb_off,
 * and the bytes are put at the title's address when the list has run (see xs_apply_readback). */
struct xs_readback
{
    union
    {
        UINT64 title_va;
        struct xs_pass_copy *capture;
    };
    UINT64 res_cookie;
    UINT32 rb_off;
    UINT32 bytes;
    UINT32 row_pitch;
    UINT32 src_sub_off;
    UINT8  kind;
    struct xs_linear_copy *linear;
};
void xs_readbacks_ref(const struct xs_readback *records, UINT count);
bool xs_cl_push_readback(struct xs_cmd_list *cl, const struct xs_readback *rec);
void xs_pass_copy_ref(struct xs_pass_copy *copy);
void xs_pass_copy_release(struct xs_pass_copy *copy);
void xs_pass_copy_save(struct xs_pass_copy *copy);
void xs_pass_barrier(struct xs_cmd_list *cl);
bool xs_pass_selected(const struct xs_pso *pso);
void xs_pass_watch(struct xs_cmd_list *cl, const struct xs_resource *r, const char *role,
        UINT32 tag, UINT table, UINT slot);
UINT32 xs_pass_begin(struct xs_cmd_list *cl, const char *op, ID3D12Resource *args,
        UINT64 offset, UINT32 bytes, UINT32 x, UINT32 y, UINT32 z);
void xs_pass_end(struct xs_cmd_list *cl, UINT32 event);
void xs_readbacks_release(const struct xs_readback *records, UINT count);
bool xs_linear_readback_enabled(void);
struct xs_dwrite_batch
{
    struct xs_dwrite_batch *next;
    LONG *done;
    UINT64 fence_value;
    const struct xs_dwrite *w;
    UINT32 n;
    const struct xs_readback *rb;
    UINT32 rb_n;
    ID3D12Fence *epoch_fence;
};
void xs_apply_readback(struct xs_device *dev, const struct xs_readback *r);
void xs_apply_va_write(struct xs_device *dev, UINT64 va, UINT64 val, UINT32 size, bool streamed);
bool xs_resource_tile_into_cpu(struct xs_device *dev, UINT64 src_va, UINT64 res_cookie,
        const void *linear_src, UINT32 row_pitch, UINT32 slice_pitch,
        UINT32 copy_off, void *extra_dst, UINT32 extra_bytes);

struct xs_cmd_list
{
    struct xs_unknown_hdr   hdr;                  /* +0x00 */
    D3D12_COMMAND_LIST_TYPE m_Type;               /* +0x10 */
    UINT32                  m_Pad14;              /* +0x14 */
    BYTE                    m_InlineBlock[0x550]; /* +0x18..+0x567 (m_Putter NULL + m_GraphicsPSOShadow) */

    struct xs_priv_store         priv;
    struct xs_device            *dev;
    ID3D12GraphicsCommandList6  *host_cl;
    UINT64                       rt_scratch, rt_scratch_size;
    struct xs_cmd_alloc         *alloc;
    struct xs_pso               *cur_pso;
    struct xs_root_sig          *cur_gfx_rs;
    struct xs_root_sig          *cur_cmp_rs;
    struct xs_desc_heap         *bound_srv_heap;
    struct xs_desc_heap         *bound_smp_heap;
    UINT32                       gfx_user_data[64];
    UINT32                       cmp_user_data[64];
    UINT8                        gfx_root_kind[64]; /* 0=unset, 1=table, 2=consts, 3=cbv, 4=srv, 5=uav */
    UINT64                       gfx_root_val[64];
    UINT8                        cmp_root_kind[64]; /* 0=unset, 1=table, 2=consts, 3=cbv, 4=srv, 5=uav */
    UINT64                       cmp_root_val[64];
    UINT64                       gfx_host_constants_valid;
    UINT32                       gfx_host_writes_skipped;
    UINT32                       gfx_host_constants[64];
    UINT8                        gfx_host_view_kind[64];
    UINT64                       gfx_host_view[64];
    bool                         gfx_root_dedup;
    bool                         gfx_roots_clobbered;
    bool                         cmp_roots_clobbered;
    ID3D12RootSignature          *gfx_counted_root;
    bool                         gfx_quad;
    ID3D12Resource              *indirect_scratch;
    D3D12_GPU_VIRTUAL_ADDRESS    indirect_scratch_va;
    UINT64                       indirect_scratch_size;
    UINT64                       indirect_scratch_used;
    D3D12_RESOURCE_STATES        indirect_scratch_state;
    /* Clamp window (command_list.c, "Indirect clamp windows"): records [eiw_base, eiw_end) of eiw_res at eiw_spacing,
     * clamped as kind eiw_kind into the scratch at eiw_dst; eil_*: the last single-record execute, to learn spacing. */
    struct xs_resource          *eiw_res, *eil_res;
    UINT64                       eiw_base, eiw_end, eiw_dst, eil_aoff;
    UINT32                       eiw_spacing, eiw_kind, eiw_stride;
    bool                         gfx_ud_dirty;
    bool                         cmp_ud_dirty;
    D3D12_PRIMITIVE_TOPOLOGY     cur_topology;
    D3D12_VIEWPORT               cur_viewports[16];
    UINT                         cur_viewport_count;
    D3D12_RECT                   cur_scissors[16];
    UINT                         cur_scissor_count;
    D3D12_CPU_DESCRIPTOR_HANDLE  cur_host_rtvs[8];
    UINT                         cur_host_rtv_count;
    BOOL                         cur_host_rtv_single;
    D3D12_CPU_DESCRIPTOR_HANDLE  cur_host_dsv;
    bool                         cur_has_host_dsv;
    D3D12_VERTEX_BUFFER_VIEW     cur_vbs[16];
    D3D12_GPU_VIRTUAL_ADDRESS    cur_vb_xbox_vas[16];
    D3D12_GPU_VIRTUAL_ADDRESS    cur_ib_xbox_va;
    const BYTE                  *ib_snapshot_source;
    D3D12_GPU_VIRTUAL_ADDRESS    cur_ib_host_va;
    DXGI_FORMAT                  cur_ib_fmt;
    bool                         host_ib_set;      /* the host list has a usable index buffer bound */
    bool                         is_recording;
    ID3D12PipelineState          *bound_host_pso;
    UINT64                       disabled_quad_samples;
    struct {
        char   kind;
        UINT32 a, b, c;
        UINT32 h0, h1;
        UINT32 sz0, sz1;
        char   name[48];
    } dbg_ops[2048];
    UINT32                       dbg_op_count;
    UINT32                       ckpt_serial;     /* XS_CHECKPOINTS: GPU checkpoint markers */
    UINT32                      ckpt_args[3];
    struct xs_stg_rec          *stg;         /* XS_STAGE_CHECK: transient stagings recorded by this list */
    UINT32                      stg_count, stg_cap;
    struct xs_stage_ref        *sref;        /* mirror slots this list bound since Reset (see xs_stage_sync_lists) */
    UINT32                      sref_count, sref_cap;
    UINT32                     *sref_idx;    /* open addressing over sref, value = index + 1 */
    UINT32                      sref_idx_cap, sref_hits;
    struct xs_tbl_note         *tbl;         /* descriptor table ranges bound since Reset (xs_cl_resync_tables) */
    UINT32                      tbl_count, tbl_cap;
    struct xs_dwrite           *dw;          /* GPU-timeline memory writes (Write*BitValue*X), applied after completion */
    UINT32                      dw_count, dw_cap;
    struct xs_readback         *rb;          /* GPU copies into title memory, landed after completion */
    UINT32                      rb_count, rb_cap;
    struct xs_gpu_wait         *waits;       /* Wait32/64BitValueX of this recording */
    UINT32                      wait_count, wait_cap;
    UINT32                      cur_wait_begin; /* first wait standing before the piece being recorded */
    struct xs_cl_part          *parts;       /* closed earlier pieces (the list was cut at a wait) */
    UINT32                      part_count, part_cap;
    bool                        part_work;   /* the piece being recorded has work in it (not only state) */
    bool                        part_wait_barrier; /* piece already emitted its Wait*BitValueX full barrier */
    /* XS_DUMP_TARGETS: what the list draws into, and the last pass that was logged */
    struct xs_resource         *dump_rt[8], *dump_ds;
    struct xs_resource         *dlssg_rt0;
    UINT32                      dump_nrt, dump_rt_gen, dump_logged_rt_gen;
    const struct xs_pso        *dump_logged_pso;
    UINT64                      dump_logged_frame;
    D3D12_COMMAND_LIST_TYPE     host_type;
    /* state the title set that a new host list needs again after a cut */
    D3D12_INDEX_BUFFER_VIEW     cur_ib_view;
    bool                        cur_ib_valid;
    UINT32                      cur_vb_mask;
    FLOAT                       cur_blend_factor[4];
    bool                        cur_blend_factor_set;
    UINT                        cur_stencil_ref;
    bool                        cur_stencil_ref_set;
    FLOAT                       cur_depth_bounds[2];
    bool                        cur_depth_bounds_set;
    UINT32                       ckpt_count;
    char                        *ckpt_log;
    SIZE_T                       ckpt_len, ckpt_cap;
    struct xs_resource          *twin_last_res;   /* last depth/stencil twin resource transitioned as a whole */
    D3D12_RESOURCE_STATES        twin_last_state; /* host state twin_last_res was left in */
    ID3D12QueryHeap             *dbg_ts_heap;   /* XS_OP_TIMING (debug) */
    ID3D12Resource              *dbg_ts_buf;
    UINT32                       dbg_ts_count;
    ID3D12Resource              *dbg_bc_buf;    /* XS_BREADCRUMB (debug) readback marker */
    UINT32                       dbg_cmp_tbl_idx[8];
    UINT32                       dbg_gfx_tbl_idx[8];
    UINT32                       dbg_cmp_tbl_sync[8];
    UINT64                       gfx_guest_tables, cmp_guest_tables;
    struct
    {
        struct xs_indirect_job_table *table;
        struct xs_indirect_source source;
        UINT64 scratch_offset;
        UINT kind, jobs;
    } ei_batch;
    UINT32                       indirect_observed_spacing;
    bool                         indirect_predicated;
    struct
    {
        UINT32 *count, *records;
        ID3D12PipelineState *pipeline;
        const struct xs_indirect_job_table *job;
        struct xs_indirect_source source;
        ID3D12CommandSignature *signature;
        UINT first_slot, draws, spacing;
        UINT64 token;
    } mesh_merge;
    UINT64                       mesh_merge_tables;
    UINT                         mesh_merge_heap_mask;
    UINT                         mesh_merge_runs, mesh_merge_appended;
#define XS_COMPUTE_BATCH_BUCKETS 16u
    struct xs_compute_batch_slot
    {
        UINT32 *group_map;
        UINT64 map_va;
        UINT32 map_cap_bytes;
        const struct xs_pso *pso;
        const struct xs_root_sig *rs;
        ID3D12PipelineState *pipeline;
        UINT64 table_vals[XS_PSO_MAX_TABLES];
        UINT32 table_slots[XS_PSO_MAX_TABLES];
        UINT32 table_mask;
        UINT groups, dispatches;
    } compute_batches[XS_COMPUTE_BATCH_BUCKETS];
    UINT                         compute_batch_count;
    UINT64                       cull_offsets_va;
    UINT64                       cull_target_address;
    bool                         cull_compute_copy;
    ID3D12Resource              *cull_target_buffer;
    struct vkd3d_deferred_copy_args *cull_upload;
    UINT32                       cull_record_count;
    struct
    {
        struct xs_resource *arena;
        UINT32 *upload;
        struct vkd3d_buffer_clear_span *streams;
        UINT capacity, allocated, count;
    } indexed_reset;
    bool                         bar_seen_gfx, bar_seen_cmp;
    UINT64                       compute_paged_tables; /* tables of the currently bound paged resource heap */
    UINT64                       noted_mirror_tables[4]; /* table certificates already recorded on this list */
    struct xs_host_list         *host_recording; /* owns host_cl */
    struct xs_indirect_source   indirect_recent_sources[2];
    struct xs_indirect_source   indirect_batch_secondary;
    struct xs_desc_heap        *gfx_tbl_heap[XS_PSO_MAX_TABLES];
    UINT32                      gfx_tbl_idx[XS_PSO_MAX_TABLES];
    struct xs_desc_heap        *cmp_tbl_heap[XS_PSO_MAX_TABLES];
    UINT32                      cmp_tbl_idx[XS_PSO_MAX_TABLES];
    struct xs_desc_heap        *gfx_synced_dh[XS_PSO_MAX_TABLES];
    UINT32                      gfx_synced_idx[XS_PSO_MAX_TABLES];
    UINT64                      gfx_synced_mask[XS_PSO_MAX_TABLES][XS_PSO_SLOT_WORDS];
    struct xs_desc_heap        *cmp_synced_dh[XS_PSO_MAX_TABLES];
    UINT32                      cmp_synced_idx[XS_PSO_MAX_TABLES];
    UINT64                      cmp_synced_mask[XS_PSO_MAX_TABLES][XS_PSO_SLOT_WORDS];
    struct xs_pso              *gfx_synced_pso;
    struct xs_pso              *cmp_synced_pso;
    UINT32                      gfx_tbl_dirty_mask;
    UINT32                      cmp_tbl_dirty_mask;
    /* Per-command-list execution counts flushed to dev on Close for the realtime metrics HUD */
    UINT32                      hud_draws, hud_dispatches, hud_meshes, hud_indirects;
    UINT32                      hud_pso_binds, hud_barriers, hud_copies;
    /* XS_DRAW_SIG (debug): what this list drew since Reset, by shader pair and kind of call */
    struct xs_drawsig_ent      *dsig;
    UINT32                      dsig_count, dsig_cap, dsig_last;
    /* XS_EI_PROBE (debug): the single-record indirect executions of this list since Reset */
    struct xs_eiprobe_ent      *eip;
    UINT32                      eip_count, eip_cap, eip_done;
    struct xs_eiprobe_pre      *eipp;
    UINT32                      eipp_count, eipp_cap;
    /* Redundant back-to-back UAV/memory barrier tracking (XS_BARRIER_COALESCE, cleared on any GPU work) */
    bool                        uav_barrier_clean;
    UINT32                      uav_barrier_sb;
    UINT32                      uav_barrier_sa;
    /* Deferred cross-call enhanced barrier coalescing (XS_DEFER_BARRIERS) */
    bool                        defer_bar_active;
    UINT32                      defer_mem_sb;
    UINT32                      defer_mem_sa;
    UINT32                      defer_mem_ab;
    UINT32                      defer_mem_aa;
    UINT32                      defer_img_n;
    void                       *defer_imgs;
#define XS_CL_MAX_TEX_RB 32u
    struct
    {
        struct xs_resource   *res;
        D3D12_RESOURCE_STATES state;
    } tex_rb[XS_CL_MAX_TEX_RB];
    UINT32                      tex_rb_count;
    struct gameos_read_epoch    ib_read_epoch;
    UINT64                      ib_readable;
};
C_ASSERT(offsetof(struct xs_cmd_list, m_Type) == 0x10);
C_ASSERT(offsetof(struct xs_cmd_list, m_InlineBlock) == 0x18);
C_ASSERT(offsetof(struct xs_cmd_list, priv) >= 0x568);

struct xs_present_slot
{
    ID3D12Resource *buffer;
    ID3D12CommandAllocator *allocator;
    struct xs_resource *source;
    UINT64 fence_value;
};

struct xs_cmd_queue
{
    struct xs_unknown_hdr    hdr;          /* +0x00 */
    D3D12_COMMAND_LIST_TYPE  m_Type;       /* +0x10 */
    UINT32                   m_Pad14;      /* +0x14 */
    struct xs_priv_store     priv;
    struct xs_device        *dev;
    ID3D12CommandQueue      *host_queue;
    D3D12_COMMAND_QUEUE_DESC desc;

    /* PresentX swapchain state */
    CRITICAL_SECTION         sc_lock;
    HWND                     sc_hwnd;
    IDXGISwapChain3         *swapchain;
    UINT32                   sc_width;
    UINT32                   sc_height;
    DXGI_FORMAT              sc_format;
    struct xs_present_slot   present_slots[3];
    ID3D12GraphicsCommandList *present_cl;
    ID3D12Fence             *present_fence;
    ID3D12Fence             *epoch_fence;      /* signalled with the device submit epoch after every submission */
    UINT64                   epoch_last;
    SRWLOCK                     epoch_lock;  /* serialises epoch increment + Signal (timeline must not go backwards) */
    struct xs_held             *held_head, *held_tail; /* work given to this queue that waits (dev->sched_lock) */
    UINT32                      held_count;
    volatile LONG               held_present_count;
    volatile LONG64             present_enq_seq;
    volatile LONG64             present_done_seq;
    HANDLE                      present_done_event;
    bool                        shares_host_queue; /* host_queue is shared (direct or async_compute_host_queue) */
    bool                        is_async_compute_host; /* host_queue is dev->async_compute_host_queue (q1..q4) */
    struct xs_dw_queue         *dw;                /* ordered CPU publication */
    ID3D12Fence                *dw_fence;          /* host-local fallback completion point */
    /* GPU busy-time accounting (XS_GPU_PROF): one record per submission, completed by a waiter thread */
    struct xs_gp_rec           *gp_ring;
    UINT32                      gp_head, gp_tail;   /* ring indices (mod XS_GP_RING) */
    CRITICAL_SECTION            gp_lock;
    HANDLE                      gp_thread, gp_event;
    LONG64                      gp_busy_ticks, gp_last_done;
    LONG                        gp_subs, gp_pending;
#define XS_GP_RING 8192
    UINT64                   present_fence_val;
    UINT64                   capture_frame;
    bool                     capture_active;
    UINT64                   capture_notice_until;
    const char              *capture_notice;
    HANDLE                   present_event;
    UINT64                   present_count;
    /* Pre-submit XMem placed texture/buffer upload state (per-queue ring: zero cross-queue fence deadlocks!) */
#define XS_UPLOAD_SLOTS 64
    ID3D12CommandAllocator    *upload_alloc[XS_UPLOAD_SLOTS];
    ID3D12GraphicsCommandList *upload_cl[XS_UPLOAD_SLOTS];
    struct xs_dirty_tex_item *held_texs;
    UINT32                    held_texs_cap;
    UINT64                     upload_slot_fence_val[XS_UPLOAD_SLOTS];
    UINT32                     upload_slot;
    ID3D12Fence               *upload_fence;
    UINT64                     upload_fence_val;
    ID3D12Resource            *detile_scratch;
    bool                       detile_failed_recording;
    HANDLE                     upload_event;
    ID3D12Fence               *sync_fence;
    UINT64                     sync_fence_val;
    HANDLE                     sync_event;
    UINT64                     upload_epoch_val;
    UINT64                     upload_epoch_slots; /* slots retired by epoch_fence instead of upload_fence */
    /* XS_PSO_OVERLAY: one mapped upload buffer per present slot (sc_lock), and the drops of the last frame */
    ID3D12Resource            *overlay_buffers[3];
    BYTE                      *overlay_data[3];
    LONG                       overlay_drops;
    bool                       submitting; /* host submission popped from held_head is in flight (dev->sched_lock) */
    /* XS_HUD: realtime top-right FPS & shader/runtime debugging overlay (all guarded by sc_lock) */
    struct xs_hud_state       *hud;
    ID3D12Resource            *hud_buffers[3];
    BYTE                      *hud_data[3];
};
C_ASSERT(offsetof(struct xs_cmd_queue, m_Type) == 0x10);

struct xs_query_heap
{
    struct xs_unknown_hdr hdr;
    struct xs_priv_store  priv;
    struct xs_device     *dev;
    D3D12_QUERY_HEAP_DESC desc;
    ID3D12QueryHeap      *host_qh;
};

struct xs_cmd_sig
{
    struct xs_unknown_hdr         hdr;
    struct xs_priv_store          priv;
    struct xs_device             *dev;
    D3D12_COMMAND_SIGNATURE_DESC  desc;
    UINT32                        first_arg_type;
    bool                          dispatches_compute;
    ID3D12CommandSignature       *host_sig;
};

struct xs_state_obj
{
    struct xs_unknown_hdr hdr;
    struct xs_priv_store  priv;
    struct xs_device     *dev;
    UINT64                stack_size;
    BYTE                  dummy_id[32];
};

struct xs_blob
{
    struct xs_unknown_hdr hdr;
    void                 *data;
    SIZE_T                size;
};

/* External Scarlett GUIDs */
extern const GUID XS_IID_IGraphicsUnknown;
extern const GUID XS_IID_ID3D12Device10;
extern const GUID XS_IID_ID3D12Device11;
extern const GUID XS_IID_ID3D12Resource1;
extern const GUID XS_IID_ID3D12Resource2;
extern const GUID XS_IID_ID3D12Heap1;
extern const GUID XS_IID_ID3D12Fence1;
extern const GUID XS_IID_ID3D12GraphicsCommandList7;
extern const GUID XS_IID_ID3D12GraphicsCommandList8;
extern const GUID XS_IID_ID3D12XboxDmaCommandList;
extern const GUID XS_IID_ID3D12StateObject;
extern const GUID XS_IID_ID3D12StateObjectProperties;

/* Internal helpers across modules */
DXGI_FORMAT xs_sanitize_format(DXGI_FORMAT fmt);
void xs_sanitize_resource_desc(const D3D12_RESOURCE_DESC *src, D3D12_RESOURCE_DESC *dst, UINT32 *xg_layout_out, bool *is_tiled_out);
D3D12_RESOURCE_STATES xs_barrier_layout_to_state(D3D12_BARRIER_LAYOUT lay);

HRESULT xs_device_create(const D3D12XBOX_CREATE_DEVICE_PARAMETERS *params, REFIID riid, void **out);
void    xs_device_addref(struct xs_device *dev);
void    xs_device_release(struct xs_device *dev);

bool xs_create_shader_upload(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc, bool device_local,
        ID3D12Resource **buffer, void **mapped);
void xs_enqueue_zero_buf(struct xs_device *dev, ID3D12Resource *host_res, UINT64 size);
HRESULT xs_resource_create_committed(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *heap_props,
        D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *clear_val, REFIID riid, void **out);
HRESULT xs_resource_create_placed_x(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *clear_val, REFIID riid, void **out);
HRESULT xs_resource_create_placed(struct xs_device *dev, struct xs_heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *clear_val, REFIID riid, void **out);
struct xs_resource *xs_resource_get_or_create_raw(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *rdesc, DXGI_FORMAT view_fmt, UINT32 req_base_mip);
struct xs_resource *xs_resource_get_or_create_sparse_srv(struct xs_device *dev, UINT64 va, UINT64 size, bool whole_tiles);
struct xs_resource *xs_resource_get_or_create_static_upload_window(struct xs_device *dev, UINT64 va, UINT32 size);
void xs_device_release_raw_placed_resources(struct xs_device *dev);
void xs_device_sweep_host_copies(struct xs_device *dev);
void xs_device_drain_texture_events(struct xs_device *dev);
void xs_device_stop_host_sweep(struct xs_device *dev);
void xs_device_stop_scheduler(struct xs_device *dev);
void xs_device_flush_deferred(struct xs_device *dev);
void xs_device_mark_va_range_dirty(struct xs_device *dev, UINT64 dst_va, UINT64 len_bytes);
void xs_device_retire_host_res(struct xs_device *dev, ID3D12Resource *res);
void xs_device_retire_host_object(struct xs_device *dev, IUnknown *obj);
void xs_device_drain_retired_resources(struct xs_device *dev, bool force_all);
void xs_device_reserve_spill_heaps(struct xs_device *dev);
void xs_device_destroy_mem_pools(struct xs_device *dev);
HRESULT xs_heap_create(struct xs_device *dev, const D3D12_HEAP_DESC *desc, REFIID riid, void **out);
struct xs_resource *xs_va_lookup(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset_out);
struct xs_resource *xs_va_lookup_addref(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset_out);
bool xs_va_owns_range_locked(struct xs_device *dev, const struct xs_va_range *range,
        const struct xs_resource *owner, ID3D12Resource *image);
bool xs_alias_trace_enabled(void);
void xs_trace_timeline_write(struct xs_device *dev, UINT64 va, UINT64 size, const struct xs_resource *target,
        const char *what);
bool xs_va_compare_history(const struct xs_device *dev, const struct xs_va_range *range,
        UINT64 previous, UINT64 current);

static inline bool xs_va_region_unchanged(const struct xs_device *dev, UINT64 va, UINT64 previous, UINT64 current)
{
    const struct xs_va_history *history = &dev->va_history;
    UINT32 region = (va >> XS_VA_REGION_SHIFT) % XS_VA_REGION_COUNT;

    if ((current & 1) || current <= previous
            || __atomic_load_n(&history->regions[region], __ATOMIC_RELAXED) > previous
            || __atomic_load_n(&history->wide_change, __ATOMIC_RELAXED) > previous)
        return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return current == ReadNoFence64(&dev->va_index.change);
}

static inline bool xs_va_range_unchanged(const struct xs_device *dev, const struct xs_va_range *range,
        UINT64 previous, UINT64 current)
{
    return !range->first || (!(current & 1) && (previous == current
            || xs_va_compare_history(dev, range, previous, current)));
}

UINT32 xs_va_lookup_exact(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, struct xs_resource **out, UINT32 cap);
bool xs_bvh_builder_enabled(void);
/* Pass classes of compute programs, from the names inside their containers (xs_pso_classify in device.c). */
#define XS_PASS_LEFT_OUT      0x01u  /* never built, never run while the title's ray tracing has no structures */
#define XS_PASS_RAY_MISS      0x02u  /* CS_RayMiss_<hash>: dropped for the opaque and transparent layers */
#define XS_PASS_PROBE_RESOLVE 0x04u  /* CS_ScreenProbes_TemporalResolve: the indirect-light stand-in follows it */
#define XS_PASS_RADIANCE      0x08u  /* CS_CacheScreenSpaceRadiance: outgoing light from visible surfaces */
#define XS_PASS_RAY_RESOLVE   0x20u  /* indirect material shading of committed intersections */
#define XS_PASS_HDR_OUTPUT    0x10u  /* Resolved scene colour before bloom and metering */
void xs_release_light_views(struct xs_resource *resource);
bool xs_pso_left_out(const struct xs_pso *p);
bool xs_single_queue_mode(void);
bool xs_shader_report_mode(void);
int xs_shader_strict_mode(void);
UINT32 xs_cl_dbg_read_breadcrumb(struct xs_cmd_list *cl);
void xs_cl_dbg_poison_breadcrumb(struct xs_cmd_list *cl);
void xs_opt_collect_async_cl(struct xs_cmd_list *cl);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_ia(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, const BYTE **snapshot_source);
bool xs_stage_draw_indices(struct xs_cmd_list *cl, UINT count, UINT first, D3D12_INDEX_BUFFER_VIEW *view);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_root_view(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, bool writable);
bool xs_placed_buffer_needs_mirror(const struct xs_resource *res,
        D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size);
/* The same translations for the buffers behind descriptor heap slots: title memory that has to be staged goes to a
 * shared mirror slot (xs_stage_mirror) instead of a snapshot per call. */
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_sized_mirror(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, struct xs_resource **native_res, UINT64 *native_offset);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv_mirror(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv_descriptor(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, UINT32 *va_generation, struct xs_resource **resource);
ID3D12Resource *xs_stage_cpu_bytes(struct xs_cmd_list *cl, const void *src, UINT size, UINT *offset);
#define XS_PLACED_TEXTURES_PER_SUBMIT 4096u
struct xs_dirty_tex_item
{
    struct xs_resource *res;
    UINT64              csum;
    UINT64              full_checksum; /* zero unless verified for this upload */
    UINT64              readable_mask;
    UINT32              readable_count;
    bool                whole_readable;
    bool                defer_checksum;
    bool                publish_epoch; /* submitted batch populated the first host mip */
    UINT64              upload_probe;
    struct gameos_read_epoch read_epoch;
};

void xs_device_mark_transient_submitted(struct xs_device *dev, ID3D12CommandQueue *host_queue);
ID3D12Fence *xs_device_prepare_transient_signal(struct xs_device *dev, UINT64 *value);
void xs_resource_track_static_upload(struct xs_resource *res);
void xs_raw_reactivate(struct xs_device *dev, struct xs_resource *r);
UINT32 xs_device_collect_dirty_placed_resources(struct xs_device *dev, struct xs_dirty_tex_item *out_texs, UINT32 cap);
UINT32 xs_device_collect_raw_dirty_textures(struct xs_device *dev, struct xs_dirty_tex_item *out_texs,
        UINT32 start, UINT32 cap);
void xs_stage_free_gpu_copies(struct xs_device *dev);
void xs_diag_typed_upload(struct xs_resource *res, UINT32 index);
struct xs_upload_recording
{
    struct xs_cmd_queue *queue;
    ID3D12GraphicsCommandList *list;
    D3D12_COMMAND_LIST_TYPE type;
    UINT32 slot;
    bool attempted;
};
void xs_host_list_free_clears(struct xs_host_list *recording);
bool xs_host_list_prepare_clears(struct xs_host_list *recording, struct xs_upload_recording *upload);
ID3D12GraphicsCommandList *xs_get_upload_list(struct xs_upload_recording *upload);
ID3D12GraphicsCommandList *xs_try_get_upload_list(struct xs_upload_recording *upload);
bool xs_upload_slot_ready(const struct xs_upload_recording *upload);
bool xs_device_sync_watched_gpu_memory(struct xs_device *dev, struct xs_upload_recording *upload,
        D3D12_COMMAND_LIST_TYPE cl_type, bool sync_watches);
struct gameos_watch_interval;
bool xs_collect_physical_watches(struct gameos_watch_interval *intervals, UINT32 count);
bool xs_watch_parallel_enabled(void);
void xs_device_refresh_private_uploads(struct xs_device *dev);
void xs_device_retire_uploads(struct xs_device *dev, ID3D12Fence *fence, UINT64 value);
void xs_texture_publish_epoch(const struct xs_dirty_tex_item *tex, UINT64 epoch);
void xs_device_destroy_uploads(struct xs_device *dev);
void xs_device_init_watch_scatter(struct xs_device *dev);
bool xs_record_linear_upload(struct xs_cmd_list *cl, ID3D12Resource *source, UINT offset,
        struct xs_resource *target, UINT size);
bool xs_device_upload_placed_textures(struct xs_upload_recording *upload,
        struct xs_dirty_tex_item *texs, UINT32 count, bool *recorded);
bool xs_stage_flush_gpu_copies(struct xs_device *dev, struct xs_upload_recording *upload,
        bool *recorded, UINT64 max_stage_seq);
void xs_device_retry_placed_textures(struct xs_device *dev, const struct xs_dirty_tex_item *texs, UINT32 count);
void xs_device_release_dirty_tex_refs(const struct xs_dirty_tex_item *texs, UINT32 count);

HRESULT xs_desc_heap_create(struct xs_device *dev, const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID riid, void **out);
void xs_desc_heap_release(struct xs_desc_heap *h);
void xs_device_release_detached_heaps(struct xs_device *dev);
void xs_release_texture_views_locked(struct xs_resource *res);
UINT32 xs_desc_sweep_detached_fenced_chunk_locked(struct xs_device *dev, struct xs_desc_heap *det,
        UINT32 base, UINT32 end, ULONGLONG now_ms, bool under_pressure);
void xs_desc_get_detached_sweep_stats(const struct xs_device *dev,
        LONG *evicted, LONG *remat, LONG *hold_cleared);
UINT32 xs_desc_host_index(struct xs_desc_heap *h, UINT32 xbox_idx);
bool xs_desc_resolve_cpu(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE h,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_CPU_DESCRIPTOR_HANDLE *host_out);
bool xs_desc_resolve_gpu(struct xs_device *dev, D3D12_GPU_DESCRIPTOR_HANDLE h,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_GPU_DESCRIPTOR_HANDLE *host_out);
bool xs_desc_sync_range(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 start_idx, UINT32 count);
bool xs_desc_sync_mask(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 start_idx,
        const UINT64 *mask, UINT32 max_slot);
void xs_desc_publish_pending_textures(struct xs_device *dev);
void xs_desc_sync_heap_full(struct xs_device *dev, struct xs_desc_heap *h);
void xs_desc_sync_heap_page_list(struct xs_device *dev, struct xs_desc_heap *h,
        void *const *pages, ULONG_PTR count, UINT64 gran);
void xs_desc_create_cbv(struct xs_device *dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_srv(struct xs_device *dev, struct xs_resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_placed_srv_x(struct xs_device *dev, struct xs_resource *res, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_placed_raw_srv_x(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_uav(struct xs_device *dev, struct xs_resource *res, struct xs_resource *counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_placed_uav_x(struct xs_device *dev, struct xs_resource *res, const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_placed_raw_uav_x(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc, const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_rtv(struct xs_device *dev, struct xs_resource *res, const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_dsv(struct xs_device *dev, struct xs_resource *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_sampler(struct xs_device *dev, const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_create_sampler_x(struct xs_device *dev, const D3D12XBOX_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void xs_desc_copy(struct xs_device *dev, UINT num_dst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts, const UINT *dst_sizes,
        UINT num_src, const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type);
void xs_desc_copy_simple(struct xs_device *dev, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type);

HRESULT xs_cmd_queue_create(struct xs_device *dev, const D3D12_COMMAND_QUEUE_DESC *desc, REFIID riid, void **out);
HRESULT xs_cmd_alloc_create(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void **out);
struct xs_indirect_job_table *xs_cmd_alloc_indirect_table(struct xs_cmd_alloc *alloc, UINT64 *va);
bool xs_cmd_alloc_keep_indirect_source(struct xs_cmd_alloc *alloc, struct xs_resource *source);
void *xs_cmd_alloc_indirect_upload(struct xs_cmd_alloc *alloc, UINT size, UINT page_size, UINT64 *va,
        ID3D12Resource **resource, UINT *offset);
bool xs_cmd_grow_indirect_upload(struct xs_cmd_alloc *alloc, const void *data, UINT size, UINT grown_size);
HRESULT xs_cmd_list_create(struct xs_device *dev, UINT node_mask, D3D12_COMMAND_LIST_TYPE type,
        struct xs_cmd_alloc *alloc, struct xs_pso *init_pso, REFIID riid, void **out);
HRESULT xs_fence_create(struct xs_device *dev, UINT64 init_val, D3D12_FENCE_FLAGS flags, REFIID riid, void **out);
void xs_device_poison_fences_on_removal(struct xs_device *dev);
HRESULT xs_root_sig_create(struct xs_device *dev, UINT node_mask, const void *blob, SIZE_T size, REFIID riid, void **out);
HRESULT xs_pso_create_graphics(struct xs_device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out);
HRESULT xs_pso_create_compute(struct xs_device *dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **out);
HRESULT xs_pso_create_stream(struct xs_device *dev, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **out);
ID3D12PipelineState *xs_pso_materialize(struct xs_pso *pso);
ID3D12PipelineState *xs_pso_materialize_rect(struct xs_pso *pso);
bool xs_root_sig_enable_quad_mask(struct xs_root_sig *rs);
ID3D12PipelineState *xs_pso_materialize_quad(struct xs_pso *pso, bool rect, UINT32 quad_mask);
LONG xs_device_on_frame_present(struct xs_device *dev);
void xs_device_enter_3d_world(struct xs_device *dev, LONG level);
void xs_device_present_keepalive(struct xs_device *dev);
bool xs_device_ensure_indirect_clamp(struct xs_device *dev);
bool xs_device_ensure_indirect_initializer(struct xs_device *dev);
bool xs_indirect_batch_enabled(void);
bool xs_device_ensure_detile(struct xs_device *dev);
ID3D12PipelineState *xs_device_get_depth_copy_pso(struct xs_device *dev, bool is_u16,
        DXGI_FORMAT dsv_fmt, ID3D12RootSignature **rs_out);
HRESULT xs_query_heap_create(struct xs_device *dev, const D3D12_QUERY_HEAP_DESC *desc, REFIID riid, void **out);
HRESULT xs_cmd_sig_create(struct xs_device *dev, const D3D12_COMMAND_SIGNATURE_DESC *desc, struct xs_root_sig *rs, REFIID riid, void **out);
HRESULT xs_state_obj_create(struct xs_device *dev, REFIID riid, void **out);
HRESULT xs_blob_create(SIZE_T size, const void *init_data, void **out);

/* Dynamic host d3d12.dll entrypoints (avoid symbol collision with d3d12_xs exports) */
HRESULT xs_host_D3D12CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID riid, void **out);
HRESULT xs_host_D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC *desc,
        D3D_ROOT_SIGNATURE_VERSION ver, ID3DBlob **blob, ID3DBlob **err);
HRESULT xs_host_D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
        ID3DBlob **blob, ID3DBlob **err);
HRESULT xs_host_D3D12CreateRootSignatureDeserializer(const void *src, SIZE_T size, REFIID riid, void **out);
HRESULT xs_host_D3D12CreateVersionedRootSignatureDeserializer(const void *src, SIZE_T size, REFIID riid, void **out);
void xs_root_sig_sanitize(BYTE *buf, SIZE_T size, D3D12_ROOT_SIGNATURE_FLAGS *orig_flags_out);
void xs_root_sig_parse(struct xs_root_sig *rs, const BYTE *sanitized, SIZE_T size);
struct xs_desc_lock_guard
{
    bool  global;
    UINT8 count;
    UINT8 stripes[XS_DESC_STRIPE_COUNT];
};

static inline void xs_desc_lock_global(struct xs_device *dev)
{
    UINT32 s;
    if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[10], 1, __ATOMIC_RELAXED);
    AcquireSRWLockExclusive(&dev->desc_global_lock);
    for (s = 0; s < XS_DESC_STRIPE_COUNT; ++s)
        AcquireSRWLockExclusive(&dev->desc_stripe_locks[s].lock);
}

static inline void xs_desc_unlock_global(struct xs_device *dev)
{
    UINT32 s;
    for (s = XS_DESC_STRIPE_COUNT; s; --s)
        ReleaseSRWLockExclusive(&dev->desc_stripe_locks[s - 1u].lock);
    ReleaseSRWLockExclusive(&dev->desc_global_lock);
}

static inline UINT8 xs_desc_stripe_index(UINT32 heap_id, UINT32 page)
{
    return (UINT8)(((heap_id * 11u) + page) & XS_DESC_STRIPE_MASK);
}

static inline void xs_desc_lock_pages(struct xs_device *dev, UINT32 heap_id, UINT32 first_page, UINT32 last_page,
        struct xs_desc_lock_guard *guard)
{
    UINT32 n = last_page >= first_page ? (last_page - first_page + 1u) : 1u;

    guard->count = 0;
    if (!dev->desc_stripe_enabled || n >= XS_DESC_STRIPE_COUNT / 2u)
    {
        guard->global = true;
        xs_desc_lock_global(dev);
        return;
    }
    guard->global = false;
    if (n == 1u)
    {
        UINT8 s = xs_desc_stripe_index(heap_id, first_page);
        guard->stripes[0] = s;
        guard->count = 1;
        AcquireSRWLockExclusive(&dev->desc_stripe_locks[s].lock);
        return;
    }
    {
        UINT64 mask = 0;
        UINT32 p;
        for (p = first_page; p <= last_page; ++p)
            mask |= 1ull << xs_desc_stripe_index(heap_id, p);
        while (mask)
        {
            UINT8 s = (UINT8)__builtin_ctzll(mask);
            mask &= mask - 1ull;
            guard->stripes[guard->count++] = s;
            AcquireSRWLockExclusive(&dev->desc_stripe_locks[s].lock);
        }
    }
}

static inline void xs_desc_lock_two_ranges(struct xs_device *dev,
        UINT32 heap_a, UINT32 first_a, UINT32 last_a,
        UINT32 heap_b, UINT32 first_b, UINT32 last_b,
        struct xs_desc_lock_guard *guard)
{
    UINT32 na = last_a >= first_a ? (last_a - first_a + 1u) : 1u;
    UINT32 nb = last_b >= first_b ? (last_b - first_b + 1u) : 1u;

    guard->count = 0;
    if (!dev->desc_stripe_enabled || na + nb >= XS_DESC_STRIPE_COUNT / 2u)
    {
        guard->global = true;
        xs_desc_lock_global(dev);
        return;
    }
    guard->global = false;
    {
        UINT64 mask = 0;
        UINT32 p;
        for (p = first_a; p <= last_a; ++p) mask |= 1ull << xs_desc_stripe_index(heap_a, p);
        for (p = first_b; p <= last_b; ++p) mask |= 1ull << xs_desc_stripe_index(heap_b, p);
        while (mask)
        {
            UINT8 s = (UINT8)__builtin_ctzll(mask);
            mask &= mask - 1ull;
            guard->stripes[guard->count++] = s;
            AcquireSRWLockExclusive(&dev->desc_stripe_locks[s].lock);
        }
    }
}

static inline void xs_desc_unlock_pages(struct xs_device *dev, const struct xs_desc_lock_guard *guard)
{
    UINT8 i;
    if (guard->global)
    {
        xs_desc_unlock_global(dev);
        return;
    }
    for (i = guard->count; i; --i)
        ReleaseSRWLockExclusive(&dev->desc_stripe_locks[guard->stripes[i - 1u]].lock);
}

void xs_desc_flush_pending_pages(struct xs_device *dev, struct xs_desc_heap *h);
void xs_desc_flush_pending_pages_batched(struct xs_device *dev, struct xs_desc_heap *h);
void xs_desc_flush_pool_destroy(struct xs_device *dev);
void xs_desc_audit_heap_usage(struct xs_device *dev);
bool xs_desc_has_dirty_stride(struct xs_device *dev);
bool xs_desc_flush_stride_bufs(struct xs_device *dev, struct xs_upload_recording *upload, bool *recorded);
UINT64 xs_device_gpu_safe_epoch(struct xs_device *dev);
bool xs_device_wait_safe_epoch(struct xs_device *dev, UINT64 target, DWORD timeout_ms);
UINT64 xs_vram_budget(void);

/* Opt-in Streamline 2.14.16 DLSS 4.5 Frame Generation (dlssg.c) */
bool xs_dlssg_enabled(void);
bool xs_dlssg_is_active(const struct xs_device *dev);
struct xs_dlssg_state *xs_dlssg_pre_device_init(void);
bool xs_dlssg_post_device_init(struct xs_device *dev);
void xs_dlssg_shutdown(struct xs_device *dev);
HRESULT xs_dlssg_create_shared_queue(struct xs_device *dev, const D3D12_COMMAND_QUEUE_DESC *desc,
        ID3D12CommandQueue **out_native_queue);
ID3D12Device *xs_dlssg_device_for_present(struct xs_device *dev);
ID3D12CommandQueue *xs_dlssg_queue_for_present(struct xs_cmd_queue *q);
bool xs_dlssg_upgrade_factory(struct xs_device *dev, IDXGIFactory4 **factory);
void xs_dlssg_classify_pso(struct xs_pso *p);
void xs_dlssg_on_mv_dispatch(struct xs_cmd_list *cl);
void xs_dlssg_on_hudless_draw(struct xs_cmd_list *cl);
void xs_dlssg_on_recording_submitted(struct xs_device *dev, struct xs_host_list *rec);
void xs_dlssg_on_recording_reset(struct xs_device *dev, struct xs_host_list *rec);
void xs_dlssg_pre_present(struct xs_cmd_queue *q, ID3D12GraphicsCommandList *present_cl,
        UINT32 color_w, UINT32 color_h, DXGI_FORMAT color_fmt);
void xs_dlssg_before_swapchain_present(struct xs_cmd_queue *q);
void xs_dlssg_post_present(struct xs_cmd_queue *q);
UINT32 xs_dlssg_get_hud_mult(const struct xs_device *dev);
void xs_sparse_init(struct xs_device *dev);
bool xs_sparse_finish(struct xs_device *dev);
void xs_sparse_destroy(struct xs_device *dev);
bool xs_sparse_create_buffer(struct xs_resource *res, const D3D12_RESOURCE_DESC *desc);
bool xs_sparse_supports_srv_range(struct xs_device *dev, UINT64 offset, UINT64 size);
void xs_sparse_detach(struct xs_device *dev, struct xs_sparse_view *view);
void xs_sparse_release(struct xs_device *dev, struct xs_sparse_view *view);
bool xs_sparse_prepare(struct xs_upload_recording *upload, bool *recorded);
bool xs_record_sparse_uploads(struct xs_upload_recording *upload, bool *recorded);
bool xs_record_zero_buffer_ranges(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        UINT32 count, const struct vkd3d_buffer_zero_range *ranges);
void xs_flush_sparse_uploads(void);
struct xs_upload_address_span
{
    struct xs_upload_chunk *chunk;
    D3D12_GPU_VIRTUAL_ADDRESS address;
    UINT64 offset, size;
};
void *xs_reserve_upload_address(struct xs_device *dev, UINT64 size, UINT64 alignment,
        struct xs_upload_address_span *span);
void *xs_resize_upload_address(struct xs_device *dev, struct xs_upload_address_span *span, UINT64 size);
bool xs_sparse_failed(struct xs_device *dev);
void xs_sparse_fail(struct xs_device *dev);
bool xs_stage_sparse_upload(struct xs_device *dev, ID3D12GraphicsCommandList *list, ID3D12Resource *dst,
        UINT64 offset, const void *data, SIZE_T size);
void xs_upload_batch_begin(void *storage, SIZE_T storage_size);
void xs_upload_batch_end(void *storage);
struct xs_sparse_upload_run
{
    UINT32 offset, size;
};
bool xs_stage_sparse_upload_runs(struct xs_device *dev, ID3D12GraphicsCommandList *list, ID3D12Resource *dst,
        UINT64 offset, const BYTE *snapshot, SIZE_T size, const struct xs_sparse_upload_run *runs, UINT32 count);
void xs_sparse_accept_readback(struct xs_resource *res, UINT64 offset, const void *data, SIZE_T size);
void xs_diag_dump(struct xs_device *dev);
void xs_dbg_alloc_dump(void);
HRESULT xs_host_D3D12GetDebugInterface(REFIID riid, void **out);

/* Shader cache/translator cumulative counters (shader_cache.c) */
extern volatile LONG   xs_shader_stat_mem_hits;
extern volatile LONG   xs_shader_stat_disk_hits;
extern volatile LONG   xs_shader_stat_translated;
extern volatile LONG   xs_shader_stat_failed;
extern volatile LONG   xs_shader_stat_unhandled;
extern volatile LONG64 xs_shader_stat_spv_bytes;

/* Per-frame metrics snapshot consumed by the top-right realtime HUD (hud.c) */
struct xs_hud_frame
{
    UINT64 frame_num;
    double wall_ms;
    double ft_ms[XS_FT_COUNT];
    LONG   ft_calls[XS_FT_COUNT];
    double gpu_busy_ms;
    LONG   gpu_subs, gpu_pending;
    bool   gpu_prof_active;
    UINT64 upload_bytes, upload_tex_bytes, stage_miss_bytes, stage_copy_bytes;
    LONG   ei_clamped[4], ei_windowed;
    LONG   stage_hits_fast, stage_hits_hash, stage_misses;
    LONG   stage_n_memo, stage_n_shared, stage_n_new, stage_n_same, stage_n_copy;
    LONG   stage_n_stale, stage_n_recycle, stage_n_pending, stage_n_fault, stage_n_refresh;
    LONG   tbl_n_resync, tbl_n_changed, desc_evictions, desc_evictions_old;
    LONG   ws_waits, ws_cuts, ws_held, ws_rel_value, ws_rel_flight, ws_rel_present, ws_rel_age, ws_signals_held;
    LONG   draws, dispatches, meshes, indirects, pso_binds, barriers, copies;
    LONG   q_submits[4], q_cls;
    LONG   pso_drops, pso_left_out;
};

bool xs_hud_enabled(void);
void xs_hud_on_frame(struct xs_cmd_queue *q, const struct xs_hud_frame *frame);
void xs_hud_record_locked(struct xs_cmd_queue *q, UINT bb_idx, ID3D12Resource *bb,
        DXGI_FORMAT sc_fmt, bool keepalive);
void xs_hud_destroy_locked(struct xs_cmd_queue *q);

/* xg_xs imports used for detiling placed textures */
HRESULT CDECL XGCreateTextureComputer(const void *desc, void **out);

#endif /* __WINE_D3D12_XS_PRIVATE_H */
