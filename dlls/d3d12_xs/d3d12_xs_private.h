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
#include "wine/debug.h"

/* Scarlett Monolithic 2.4 Descriptor Increments */
#define XS_DESC_INC_CBV_SRV_UAV 32u
#define XS_DESC_INC_SAMPLER     16u
#define XS_DESC_INC_RTV         112u
#define XS_DESC_INC_DSV         128u

/* Scarlett Root Signature Xbox-only high flag bits (must be stripped for PC host) */
#define XS_ROOT_SIG_XBOX_FLAG_MASK 0xff000000u

/* Scarlett Resource Xbox-only flag bits (must be stripped for PC host) */
#define XS_RESOURCE_XBOX_FLAG_MASK 0xfff00000u

/* Scarlett Virtual Memory Range */
#define XS_GPU_VA_MIN 0x0000000080000000ull
#define XS_GPU_VA_MAX 0x0000010000000000ull

/* Scarlett Hardware Version (Anaconda = Series X) */
#define XS_HW_VERSION_ANACONDA 5u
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
struct xs_resource;
struct xs_heap;
struct xs_desc_heap;
struct xs_root_sig;
struct xs_pso;
struct xs_fence;
struct xs_cmd_alloc;
struct xs_cmd_list;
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
    UINT64              srv_first_elem;
    UINT32              srv_num_elems;
    UINT32              srv_stride;
    UINT32              elem_stride;
    UINT32              srv_buf_flags;
    UINT32              srv_comp_map;
    UINT8               uav_twin_kind; /* 0=none, 1=depth twin, 2=stencil twin */
};

#define XS_DESC_HEAP_HOST_MAX 999936u
#define XS_DESC_STRIDE_SLOT   999935u
/* Scarlett heaps can be larger than the host Vulkan limit (NVIDIA: 2^20 per descriptor type). Slots below
 * XS_DESC_RING_BASE are identity-mapped; above it, 256-slot pages are mapped on demand into the host pool
 * [XS_DESC_RING_BASE, XS_DESC_NULL_PAGE * 256) through a page table stored in the stride buffer at element
 * XS_DESC_STRIDE_SLOT + xbox_page. Unmapped pages resolve to XS_DESC_NULL_PAGE (null descriptors). */
#define XS_DESC_PAGE_SHIFT    8u
#define XS_DESC_RING_BASE     491520u
#define XS_DESC_RING_PAGE0    (XS_DESC_RING_BASE >> XS_DESC_PAGE_SHIFT)            /* 1920 */
#define XS_DESC_NULL_PAGE     ((XS_DESC_STRIDE_SLOT >> XS_DESC_PAGE_SHIFT) - 1u)    /* 3904 */
#define XS_DESC_POOL_PAGES    (XS_DESC_NULL_PAGE - XS_DESC_RING_PAGE0)              /* 1984 */
#define XS_DESC_MAX_XBOX_PAGES 8192u /* covers Xbox heaps up to 2M descriptors */
/* stride buffer: [0, STRIDE_SLOT) strides | page table (Xbox page -> host page) | reverse (host pool page -> Xbox page, +1 null) */
#define XS_DESC_REV_BASE      (XS_DESC_STRIDE_SLOT + XS_DESC_MAX_XBOX_PAGES)
#define XS_DESC_STRIDE_ELEMS  (XS_DESC_REV_BASE + XS_DESC_POOL_PAGES + 1u)
#define XS_DESC_DIAG_SLOT     (XS_DESC_STRIDE_SLOT - 1u) /* debug: R32_UINT UAV diagnostic ring (XS_DIAG_TAGS) */
#define XS_DIAG_WORDS         (1u << 20)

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
};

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
struct xs_retired_host_res
{
    ID3D12Resource *res;
    bool            unmap;
    bool            is_pooled;
    UINT8           pool_idx;
    UINT32          pool_block;
    UINT64          pool_off;
    UINT64          pool_size;
    ULONGLONG       retire_ms;
    UINT64          retire_frame, retire_epoch;
};

#define XS_MEM_POOL_COUNT 2u /* 0 = DEFAULT non-RT/DS textures, 1 = DEFAULT buffers */
struct xs_pool_range
{
    UINT64 off;
    UINT64 size;
};

struct xs_pool_block
{
    ID3D12Heap           *heap;
    UINT64                size;
    UINT64                used;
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

/* VA Registry node for unified Scarlett CPU/GPU memory */
struct xs_va_node
{
    UINT64              base;
    UINT64              size;
    struct xs_resource *res;
};

/* ============================================================================
 * Monolithic 2.4 Core Object Structs (Exact ABI Header Offsets)
 * ============================================================================ */

struct xs_device
{
    struct xs_unknown_hdr hdr;                        /* +0x00 */
    UINT64                m_NullConstantBufferAddress;/* +0x10 */
    UINT8                 m_OutOfLineFlags;           /* +0x18 (MUST BE 1!) */
    UINT8                 m_PadHeader[0x3f];          /* +0x19..+0x57 */

    struct xs_priv_store  priv;
    ID3D12Device2        *host_dev;
    ID3D12Device         *host_dev0;
    CRITICAL_SECTION      lock;

    /* Placed / committed resource VA registry */
    struct xs_va_node    *va_nodes;
    UINT32                va_count;
    UINT32                va_cap;

    /* Active descriptor heaps registry (for handle -> heap/index lookup) */
    struct xs_desc_heap **desc_heaps;
    struct xs_cmd_queue  *epoch_queues[16];
    LONG                  epoch_queue_count;
    LONG64                submit_epoch;
    LONG64                vram_placed_bytes; /* device-local bytes backing title resources (budgeted) */
    ID3D12Resource       *diag_buf;          /* XS_DIAG_TAGS: CPU-readable R32_UINT ring */
    UINT32               *diag_ptr;
    UINT32                diag_read;
    UINT32                desc_heap_count;
    UINT32                desc_heap_cap;

    /* Internal non-shader-visible backing heaps for freestanding off-heap Scarlett CPU descriptors */
    struct xs_desc_heap  *detached_heaps[4];

    /* Null CBV buffer for m_NullConstantBufferAddress */
    ID3D12Resource       *null_cbv_res;

    /* Frame pacing state (SetFrameIntervalX / WaitFrameEventX) */
    UINT32                frame_interval_us;
    UINT32                frame_period;
    UINT64                frame_token_counter;
    LARGE_INTEGER         qpc_freq;
    LARGE_INTEGER         last_origin_qpc;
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

    /* Shared texture detile/upload staging ring buffer (used by xs_device_flush_dirty_placed_resources) */
    ID3D12Resource            *tex_upload_buf;
    ID3D12Resource            *null_uav_buf;
    ID3D12Resource            *zero_gpu_buf;
    ID3D12RootSignature       *indirect_clamp_rs;
    ID3D12PipelineState       *indirect_clamp_pso;
    bool                       indirect_clamp_attempted;
    ID3D12RootSignature       *depth_copy_rs;
    struct {
        bool                   is_u16;
        DXGI_FORMAT            dsv_fmt;
        ID3D12PipelineState   *pso;
    }                          depth_copy_psos[8];
    UINT32                     depth_copy_pso_count;
    struct xs_resource        *depth_twins[64];
    UINT32                     depth_twin_count;
    struct {
        ID3D12Resource        *host_res;
        UINT64                 size;
    }                         *pending_zero;
    UINT32                     pending_zero_count;
    UINT32                     pending_zero_cap;
    BYTE                      *tex_upload_ptr;
    UINT64                     tex_upload_size;
    UINT64                     tex_upload_head;
    ID3D12Fence               *tex_upload_fence;
    UINT64                     tex_upload_fence_val;
    HANDLE                     tex_upload_event;
    CRITICAL_SECTION           upload_lock;
    CRITICAL_SECTION           desc_lock;
    CRITICAL_SECTION           pool_lock;
    struct xs_mem_pool         mem_pools[XS_MEM_POOL_COUNT];
    CRITICAL_SECTION           pso_locks[64];

    /* Async PSO compilation & background precompile pool (16 workers).
     * Rings: [0]=URGENT_SCREEN, [1]=URGENT_WORLD, [2]=PRECOMPILE_MESH, [3]=PRECOMPILE_CS. */
    CRITICAL_SECTION           precompile_lock;
    CONDITION_VARIABLE         precompile_cv;
    CRITICAL_SECTION           pso_ready_lock;
    CONDITION_VARIABLE         pso_ready_cv;
    struct {
        struct xs_pso        **items;
        UINT32                 head;
        UINT32                 tail;
        UINT32                 cap;
    } precompile_rings[4];
    struct {
        struct xs_device      *dev;
        UINT32                 role; /* 0=screen+urgent only, 1=mesh-first, 2=cs-first */
    } precompile_args[16];
    HANDLE                     precompile_threads[16];
    UINT32                     precompile_thread_count;
    volatile LONG              precompile_stop;
    volatile LONG              in_3d_world;
    volatile LONG              frame_world_wait_ms;
    volatile LONG              frame_screen_wait_ms;
    volatile LONG              frame_pso_drops;
    volatile LONG              precompile_enq[4];
    volatile LONG              precompile_done[4];

    /* Device-owned cache of placed textures lazily created for CreatePlacedRawSRV/UAVX */
    struct xs_resource       **raw_placed_res;
    UINT32                     raw_placed_count;
    UINT32                     raw_placed_cap;
    struct xs_resource       **raw_va_buckets; /* XS_RAW_HASH_BUCKETS (65536) exact-VA hash table */
    struct xs_resource       **raw_dirty_list;
    UINT32                     raw_dirty_count;
    UINT32                     raw_dirty_cap;
    UINT32                     raw_cold_cursor;
    UINT64                     raw_va_min;
    UINT64                     raw_va_max;

    /* Deferred host Vulkan resource release queue (prevents GPU MMU faults when title frees placed wrappers in-flight) */
    struct xs_retired_host_res *retired_res;
    UINT32                      retired_count;
    UINT32                      retired_cap;
    UINT32                      placed_cold_cursor;
    LONG                        placed_uav_buf_count;
    volatile UINT64             dbg_present_count;
};
C_ASSERT(offsetof(struct xs_device, m_NullConstantBufferAddress) == 0x10);
C_ASSERT(offsetof(struct xs_device, m_OutOfLineFlags) == 0x18);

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
    ID3D12Resource           *upload_res;
    ID3D12Resource           *uav_depth_twin;
    DXGI_FORMAT               uav_depth_twin_fmt;
    ID3D12Resource           *uav_stencil_twin;
    ID3D12DescriptorHeap     *uav_depth_twin_srv_heap;
    ID3D12DescriptorHeap     *uav_depth_dsv_heap;
    volatile LONG             uav_twin_dirty; /* bit 0: depth twin written, bit 1: stencil twin written */
    D3D12_RESOURCE_DESC       host_desc;
    UINT32                    host_base_mip;
    bool                      host_is_pooled;
    UINT64                    vram_bytes;      /* device-local bytes charged to dev->vram_placed_bytes */
    bool                      host_in_sysmem;  /* backed by system memory (VRAM budget exceeded) */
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
    void                     *xg_comp;
    UINT32                    xg_mips;
    UINT32                    xg_slices;
    UINT32                    xg_sub_count;
    UINT64                   *xg_sub_off;
    UINT64                   *xg_sub_len;
    bool                      is_placed_x;
    bool                      is_raw_placed;
    bool                      in_raw_dirty_list;
    struct xs_resource       *raw_hash_next;
    bool                      is_tiled;
    bool                      owns_cpu_mem;
    bool                      cpu_dirty;
    UINT64                    uploaded_subres_mask;
    UINT32                    uploaded_subres_count;
    UINT64                    last_upload_checksum;
    ULONGLONG                 last_scan_ms;
    ULONGLONG                 last_change_ms;
};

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
    LONG                        next_detached_slot;
    struct xs_desc_entry       *entries;
    D3D12_CPU_DESCRIPTOR_HANDLE host_cpu_start;
    D3D12_GPU_DESCRIPTOR_HANDLE host_gpu_start;
    ID3D12Resource             *stride_buf;
    UINT32                     *stride_ptr;
    UINT16                     *ring_pt;          /* xbox page -> host page (0 = unmapped), paged heaps only */
    UINT16                     *pool_owner;       /* pool page -> xbox page + 1 (0 = free) */
    UINT32                     *pool_touch;       /* pool page -> last frame touched */
    UINT64                     *pool_touch_epoch; /* pool page -> device submit epoch when last touched */
    UINT32                      pool_cursor;
    SRWLOCK                     page_lock;        /* leaf lock: never take another lock while holding it */
    UINT16                     *pending_pages;    /* newly (re)mapped xbox pages awaiting population */
    UINT32                      pending_count;
    ID3D12DescriptorHeap       *null_page_src;    /* 256 null CBVs used to initialise newly mapped pages */
    UINT32                      border_color_table[4];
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
    struct xs_root_table_range ranges[XS_MAX_TABLE_RANGES];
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
    UINT32                      vk_set_count;
    UINT32                      root_desc_set;
    UINT32                      static_samp_set;
    UINT32                      total_pc_const_bytes;
    UINT32                      desc_table_pc_offset;
    UINT32                      num_desc_tables;
    bool                        has_root_descs;
    bool                        is_direct_indexed;
    UINT64                      blob_hash;
    void                       *orig_blob;
    SIZE_T                      orig_blob_size;
};

struct xs_shader_blob
{
    void  *data;
    SIZE_T size;
};

struct xs_pso
{
    struct xs_unknown_hdr            hdr;            /* +0x00 */
    UINT32                           m_Packet[8];    /* +0x10..+0x2F (read unconditionally by SetPipelineState!) */
    struct xs_priv_store             priv;
    struct xs_device                *dev;
    bool                             is_compute;
    bool                             is_mesh;
    volatile LONG                    compile_done;
    bool                             compile_failed;
    bool                             unsafe;          /* a stage has UNHANDLED translation gaps (XS_STRICT) */
    UINT32                           table_acc[96];   /* static table accesses of all stages (XS_KIND_CHECK) */
    UINT32                           table_acc_count;
    bool                             rect_compile_attempted;
    bool                             has_rect_gs;
    volatile LONG                    urgent_queued;
    volatile LONG                    rect_urgent_queued;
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
    CRITICAL_SECTION                 compile_lock;
};
C_ASSERT(offsetof(struct xs_pso, m_Packet) == 0x10);

struct xs_fence
{
    struct xs_unknown_hdr hdr;
    struct xs_priv_store  priv;
    struct xs_device     *dev;
    ID3D12Fence          *host_fence;
    D3D12_FENCE_FLAGS     flags;
    volatile UINT64       shadow_val;
    UINT64               *gpu_va_mem;
};

struct xs_cmd_alloc
{
    struct xs_unknown_hdr   hdr;
    struct xs_priv_store    priv;
    struct xs_device       *dev;
    D3D12_COMMAND_LIST_TYPE type;
    ID3D12CommandAllocator *host_alloc;
    BYTE                   *scratch_pool;
    UINT32                  scratch_used;
    UINT32                  scratch_cap;
};

struct xs_dwrite { UINT64 va; UINT64 val; UINT32 size; };
struct xs_stg_rec { UINT64 ring_off; const void *src; UINT32 size; };
extern __thread struct xs_cmd_list *xs_rec_cl;
bool xs_stage_check_mode(void);
void xs_queue_stage_check(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count);
struct xs_dwrite_batch { UINT64 fence_value; struct xs_dwrite *w; UINT32 n; };
void xs_apply_va_write(struct xs_device *dev, UINT64 va, UINT64 val, UINT32 size);
void xs_queue_defer_writes(struct xs_cmd_queue *q, struct xs_cmd_list *const *lists, UINT count);

struct xs_cmd_list
{
    struct xs_unknown_hdr   hdr;                  /* +0x00 */
    D3D12_COMMAND_LIST_TYPE m_Type;               /* +0x10 */
    UINT32                  m_Pad14;              /* +0x14 */
    BYTE                    m_InlineBlock[0x550]; /* +0x18..+0x567 (m_Putter NULL + m_GraphicsPSOShadow) */

    struct xs_priv_store         priv;
    struct xs_device            *dev;
    ID3D12GraphicsCommandList6  *host_cl;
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
    bool                         gfx_roots_clobbered;
    bool                         cmp_roots_clobbered;
    ID3D12Resource              *indirect_scratch;
    D3D12_GPU_VIRTUAL_ADDRESS    indirect_scratch_va;
    UINT64                       indirect_scratch_size;
    UINT64                       indirect_scratch_used;
    D3D12_RESOURCE_STATES        indirect_scratch_state;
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
    DXGI_FORMAT                  cur_ib_fmt;
    bool                         is_recording;
    bool                         pso_bound_on_host;
    bool                         rect_pso_bound_on_host;
    struct {
        char   kind;
        UINT32 a, b, c;
        UINT32 h0, h1;
        UINT32 sz0, sz1;
        char   name[48];
    } dbg_ops[512];
    UINT32                       dbg_op_count;
    UINT32                       ckpt_serial;     /* XS_CHECKPOINTS: GPU checkpoint markers */
    UINT32                      ckpt_args[3];
    struct xs_stg_rec          *stg;         /* XS_STAGE_CHECK: transient stagings recorded by this list */
    UINT32                      stg_count, stg_cap;
    struct xs_dwrite           *dw;          /* GPU-timeline memory writes (Write*BitValue*X), applied after completion */
    UINT32                      dw_count, dw_cap;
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
};
C_ASSERT(offsetof(struct xs_cmd_list, m_Type) == 0x10);
C_ASSERT(offsetof(struct xs_cmd_list, m_InlineBlock) == 0x18);
C_ASSERT(offsetof(struct xs_cmd_list, priv) >= 0x568);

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
    ID3D12Resource          *sc_buffers[3];
    ID3D12CommandAllocator  *present_alloc;
    ID3D12GraphicsCommandList *present_cl;
    ID3D12Fence             *present_fence;
    ID3D12Fence             *epoch_fence;      /* signalled with the device submit epoch after every submission */
    UINT64                   epoch_last;
    SRWLOCK                     epoch_lock;  /* serialises epoch increment + Signal (timeline must not go backwards) */
    ID3D12Fence                *dw_fence;    /* deferred GPU-timeline writes: completion fence */
    UINT64                      dw_val;
    CRITICAL_SECTION            dw_lock;
    struct xs_dwrite_batch     *dw_batches;
    UINT32                      dw_batch_count, dw_batch_cap;
    HANDLE                      dw_thread, dw_work_event;
    UINT64                   present_fence_val;
    HANDLE                   present_event;
    UINT64                   present_count;
    /* Pre-submit XMem placed texture/buffer upload state (per-queue ring: zero cross-queue fence deadlocks!) */
#define XS_UPLOAD_SLOTS 32
    ID3D12CommandAllocator    *upload_alloc[XS_UPLOAD_SLOTS];
    ID3D12GraphicsCommandList *upload_cl[XS_UPLOAD_SLOTS];
    UINT64                     upload_slot_fence_val[XS_UPLOAD_SLOTS];
    UINT32                     upload_slot;
    ID3D12Fence               *upload_fence;
    UINT64                     upload_fence_val;
    HANDLE                     upload_event;
    ID3D12Fence               *sync_fence;
    UINT64                     sync_fence_val;
    HANDLE                     sync_event;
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
void xs_device_release_raw_placed_resources(struct xs_device *dev);
void xs_device_mark_va_range_dirty(struct xs_device *dev, UINT64 dst_va, UINT64 len_bytes);
void xs_device_retire_host_res(struct xs_device *dev, ID3D12Resource *res);
void xs_device_drain_retired_resources(struct xs_device *dev, bool force_all);
void xs_device_destroy_mem_pools(struct xs_device *dev);
HRESULT xs_heap_create(struct xs_device *dev, const D3D12_HEAP_DESC *desc, REFIID riid, void **out);
struct xs_resource *xs_va_lookup(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset_out);
bool xs_single_queue_mode(void);
bool xs_shader_report_mode(void);
int xs_shader_strict_mode(void);
UINT32 xs_cl_dbg_read_breadcrumb(struct xs_cmd_list *cl);
void xs_cl_dbg_poison_breadcrumb(struct xs_cmd_list *cl);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_sized(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va);
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_uav(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va);
D3D12_GPU_VIRTUAL_ADDRESS xs_stage_cpu_bytes(struct xs_device *dev, const void *src, UINT64 byte_size);
struct xs_dirty_tex_item
{
    struct xs_resource *res;
    UINT64              csum;
    UINT64              readable_mask;
    UINT32              readable_count;
    bool                whole_readable;
};

void xs_device_mark_transient_submitted(struct xs_device *dev, ID3D12CommandQueue *host_queue);
UINT32 xs_device_collect_dirty_placed_resources(struct xs_device *dev, struct xs_dirty_tex_item *out_texs, UINT32 cap);
bool xs_device_sync_watched_gpu_memory(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        D3D12_COMMAND_LIST_TYPE cl_type);
bool xs_device_upload_placed_textures(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        const struct xs_dirty_tex_item *texs, UINT32 count);
void xs_device_release_dirty_tex_refs(const struct xs_dirty_tex_item *texs, UINT32 count);

HRESULT xs_desc_heap_create(struct xs_device *dev, const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID riid, void **out);
void xs_desc_heap_release(struct xs_desc_heap *h);
void xs_device_release_detached_heaps(struct xs_device *dev);
UINT32 xs_desc_host_index(const struct xs_desc_heap *h, UINT32 xbox_idx);
bool xs_desc_resolve_cpu(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE h,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_CPU_DESCRIPTOR_HANDLE *host_out);
bool xs_desc_resolve_gpu(struct xs_device *dev, D3D12_GPU_DESCRIPTOR_HANDLE h,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_GPU_DESCRIPTOR_HANDLE *host_out);
void xs_desc_sync_range(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 start_idx, UINT32 count);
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
HRESULT xs_cmd_list_create(struct xs_device *dev, UINT node_mask, D3D12_COMMAND_LIST_TYPE type,
        struct xs_cmd_alloc *alloc, struct xs_pso *init_pso, REFIID riid, void **out);
HRESULT xs_fence_create(struct xs_device *dev, UINT64 init_val, D3D12_FENCE_FLAGS flags, REFIID riid, void **out);
HRESULT xs_root_sig_create(struct xs_device *dev, UINT node_mask, const void *blob, SIZE_T size, REFIID riid, void **out);
HRESULT xs_pso_create_graphics(struct xs_device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out);
HRESULT xs_pso_create_compute(struct xs_device *dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **out);
HRESULT xs_pso_create_stream(struct xs_device *dev, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **out);
ID3D12PipelineState *xs_pso_materialize(struct xs_pso *pso);
ID3D12PipelineState *xs_pso_materialize_rect(struct xs_pso *pso);
void xs_device_on_frame_present(struct xs_device *dev);
bool xs_device_ensure_indirect_clamp(struct xs_device *dev);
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
void xs_desc_flush_pending_pages(struct xs_device *dev, struct xs_desc_heap *h);
UINT64 xs_device_gpu_safe_epoch(struct xs_device *dev);
void xs_diag_dump(struct xs_device *dev);
void xs_dbg_alloc_dump(void);
void xs_raw_va_mirror(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va);
HRESULT xs_host_D3D12GetDebugInterface(REFIID riid, void **out);

/* xg_xs imports used for detiling placed textures */
HRESULT CDECL XGCreateTextureComputer(const void *desc, void **out);

#endif /* __WINE_D3D12_XS_PRIVATE_H */
