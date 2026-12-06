/*
 * Device-local backing for GameOS physical buffer mappings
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
 */

#include "d3d12_xs_private.h"
#include "shader_private.h"
#include "ntstatus.h"
#include "winternl.h"
#include "wine/gameos_memory.h"
#include "vkd3d.h"

#if defined(__x86_64__) && !defined(__arm64ec__)
#include <emmintrin.h>
#endif

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

#define XS_SPARSE_TILE 65536u
#define XS_SPARSE_BANK_TILES 1024u
#define XS_SPARSE_BANK_WORDS (XS_SPARSE_BANK_TILES / 64)
#define XS_SPARSE_BANK_SIZE (XS_SPARSE_BANK_TILES * XS_SPARSE_TILE)
#define XS_SPARSE_FRAME_COUNT GAMEOS_PHYSICAL_MAX_FRAMES
#define XS_SPARSE_CPU_PAGE 4096u
#define XS_SPARSE_ALL_PAGES 0xffffu
#define XS_SPARSE_QUERY_HEADER offsetof(struct gameos_physical_mapping_query, frames)
#define XS_SPARSE_MAPPINGS_HEADER offsetof(struct gameos_physical_mappings, mappings)
#define XS_SPARSE_WRITES_HEADER offsetof(struct gameos_physical_writes, frames)
#define XS_SPARSE_COVERAGE_HEADER offsetof(struct gameos_physical_watch_coverage, ranges)
#define XS_SPARSE_UPLOAD_TILES 64u
#define XS_SPARSE_PARALLEL_MIN_BYTES (512u * 1024)
#define XS_SPARSE_SCATTER_MIN_RUNS 128u
#define XS_SPARSE_SCATTER_ALIGNMENT 256u
#define XS_SPARSE_SCATTER_MAX_PATCHES (XS_SPARSE_UPLOAD_TILES * XS_SPARSE_TILE / sizeof(UINT32))
#define XS_SPARSE_REFRESH_TILES 64u
#define XS_SPARSE_REFRESH_MIN_VIEW 128u

struct xs_sparse_bank;
struct xs_sparse_upload_diff;

struct xs_sparse_slot
{
    struct xs_sparse_bank *bank;
    struct xs_sparse_slot *next_free;
    const BYTE *legacy_source;
    UINT32 frame, offset, refs, active_refs, unwatched, dirty;
    UINT64 source_generation, allocation;
    bool initialized, needs_scan, shadow_has_data;
};

struct xs_sparse_bank
{
    struct xs_sparse_bank *next;
    ID3D12Heap *heap;
    ID3D12Resource *buffer;
    VkDeviceMemory memory;
    BYTE *shadow;
    struct xs_sparse_slot *free;
    UINT32 used;
    bool scatter;
    UINT64 active[XS_SPARSE_BANK_WORDS];
    UINT64 scan[XS_SPARSE_BANK_WORDS];
    UINT64 dirty[XS_SPARSE_BANK_WORDS];
    struct xs_sparse_slot slots[XS_SPARSE_BANK_TILES];
};

struct xs_sparse_mapping
{
    struct xs_sparse_mapping *next;
    struct gameos_physical_alias lease;
    UINT64 retire_epoch;
    UINT32 count;
    bool by_frame, active;
    struct xs_sparse_slot *slots[];
};

struct xs_sparse_view
{
    struct xs_sparse_view *next, **prev;
    struct xs_sparse_mapping *mapping;
    ID3D12Resource *host;
    struct vkd3d_sparse_buffer buffer;
    bool bound;
};

struct xs_sparse_state
{
    CRITICAL_SECTION lock;
    struct xs_sparse_view *views, *detached;
    struct xs_sparse_mapping *retired;
    struct xs_sparse_bank *banks;
    struct xs_sparse_slot **frames;
    UINT32 view_count, frame_count, frame_capacity;
    UINT64 source_generation, upload_epoch;
    const BYTE *frame_view;
    struct gameos_physical_alias_batch *alias_batch;
    struct gameos_physical_alias_index alias_index;
    UINT32 alias_capacity;
    bool alias_batch_valid, alias_batch_unavailable, alias_refresh_unavailable;
    bool frames_changed, sources_changed, watch_plan_valid, write_delta_unavailable;
    bool mapping_validation_unavailable, write_history_unavailable;
    bool watch_coverage_complete, watch_validation_unavailable, watch_coverage_unavailable;
    struct gameos_physical_mapping_query *watch_query;
    struct gameos_physical_mapping_index watch_index;
    struct gameos_physical_mappings *watch_mappings;
    struct gameos_physical_mapping *last_mappings;
    struct gameos_physical_writes *writes;
    struct gameos_physical_watch_coverage *watch_coverage, *watch_coverage_scratch;
    UINT32 mapping_capacity, last_mapping_count, range_count;
    LONG frame_view_unavailable;
    LONG failed;
    BYTE snapshot[XS_SPARSE_TILE];
    struct xs_sparse_upload_diff *upload_diffs;
    ID3D12RootSignature *scatter_root;
    ID3D12PipelineState *scatter_pipeline;
    HRESULT (CDECL *create)(ID3D12Device *, uint64_t, uint64_t, struct vkd3d_sparse_buffer *, ID3D12Resource **);
    BOOL (CDECL *supports_srv_range)(ID3D12Device *, uint64_t, uint64_t);
    HRESULT (CDECL *bind)(ID3D12CommandQueue *, unsigned int, const VkSparseBufferMemoryBindInfo *);
    HRESULT (CDECL *buffer_memory)(ID3D12Resource *, uint32_t, VkDeviceMemory *);
    LONG (WINAPI *gameos)(ULONG, void *, ULONG, void *, ULONG);
};

static void xs_sparse_init_scatter(struct xs_device *dev, HMODULE backend)
{
    HRESULT (CDECL *create_root)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *, ID3D12RootSignature **);
    static const D3D12_ROOT_PARAMETER params[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants.Num32BitValues = 1},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {.NumParameters = ARRAY_SIZE(params), .pParameters = params};
    struct xs_sparse_state *state = dev->sparse;
    const char *option = XS_GETENV("XS_SPARSE_SCATTER");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    struct xs_spirv_result spv;
    HRESULT hr;

    if (!option || strcmp(option, "1")
            || !xs_sparse_supports_srv_range(dev, XS_SPARSE_SCATTER_ALIGNMENT, XS_SPARSE_BANK_SIZE)
            || !(create_root = (void *)GetProcAddress(backend, "vkd3d_create_compute_root_signature")))
        return;
    if (FAILED(create_root(dev->host_dev0, &root_desc, &state->scatter_root))) return;
    if (!xs_spirv_build_sparse_scatter_cs(&spv))
        hr = E_OUTOFMEMORY;
    else
    {
        pipeline_desc.pRootSignature = state->scatter_root;
        pipeline_desc.CS.pShaderBytecode = spv.words;
        pipeline_desc.CS.BytecodeLength = spv.word_count * sizeof(*spv.words);
        hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &pipeline_desc,
                &IID_ID3D12PipelineState, (void **)&state->scatter_pipeline);
        HeapFree(GetProcessHeap(), 0, spv.words);
    }
    if (FAILED(hr))
    {
        WARN("Could not initialize sparse scatter uploads, hr %#lx.\n", (long)hr);
        ID3D12RootSignature_Release(state->scatter_root);
        state->scatter_root = NULL;
    }
}

void xs_sparse_init(struct xs_device *dev)
{
    const char *option = XS_GETENV("XS_SPARSE_BUFFERS");
    const D3D12_COMMAND_QUEUE_DESC desc = { D3D12_COMMAND_LIST_TYPE_DIRECT };
    BOOL (CDECL *supports)(ID3D12CommandQueue *);
    struct xs_sparse_state *state;
    ID3D12CommandQueue *queue = NULL;
    HMODULE backend, ntdll;

    if (!option || strcmp(option, "1") || !xs_waits_enabled()) return;
    if (!(backend = GetModuleHandleW(L"wined3d.dll")) || !(ntdll = GetModuleHandleW(L"ntdll.dll"))) return;
    if (!(state = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*state)))) return;
    state->create = (void *)GetProcAddress(backend, "vkd3d_create_sparse_buffer_window");
    state->supports_srv_range = (void *)GetProcAddress(backend, "vkd3d_supports_raw_buffer_srv_range");
    state->bind = (void *)GetProcAddress(backend, "vkd3d_queue_bind_sparse_buffers");
    state->buffer_memory = (void *)GetProcAddress(backend, "vkd3d_get_sparse_buffer_memory");
    state->gameos = (void *)GetProcAddress(ntdll, "NtDirectGraphicsCall");
    supports = (void *)GetProcAddress(backend, "vkd3d_queue_supports_sparse_buffers");
    if (!state->create || !state->bind || !state->buffer_memory || !state->gameos || !supports
            || FAILED(ID3D12Device2_CreateCommandQueue(dev->host_dev, &desc, &IID_ID3D12CommandQueue, (void **)&queue))
            || !supports(queue)
            || !(state->frames = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    XS_SPARSE_FRAME_COUNT * sizeof(*state->frames))))
    {
        if (queue) ID3D12CommandQueue_Release(queue);
        HeapFree(GetProcessHeap(), 0, state);
        WARN("Sparse buffers are unavailable on the host queue.\n");
        return;
    }

    InitializeCriticalSection(&state->lock);
    state->frames_changed = true;
    dev->shared_host_queue = queue;
    dev->sparse = state;
    xs_sparse_init_scatter(dev, backend);
}

bool xs_sparse_failed(struct xs_device *dev)
{
    return dev->sparse && InterlockedCompareExchange(&dev->sparse->failed, 0, 0);
}

void xs_sparse_fail(struct xs_device *dev)
{
    ID3D12Device5 *host;

    if (!dev->sparse || InterlockedExchange(&dev->sparse->failed, 1)) return;
    ERR("Cannot prepare placed sparse buffers for submission.\n");
    if (SUCCEEDED(ID3D12Device2_QueryInterface(dev->host_dev, &IID_ID3D12Device5, (void **)&host)))
    {
        ID3D12Device5_RemoveDevice(host);
        ID3D12Device5_Release(host);
    }
}

static void xs_sparse_track_frame(struct xs_sparse_state *state, UINT32 frame)
{
    struct gameos_physical_watch_coverage *coverage = state->watch_coverage;

    /* A frame that lost its last reference and returned can have changed
     * aliases while unleased, even if the membership bitmap matches. */
    if (state->watch_plan_valid && (coverage->frames[frame / 64] & (1ull << (frame % 64))))
    {
        if (coverage->recheck_count == ARRAY_SIZE(coverage->recheck_frames))
            state->watch_plan_valid = false;
        else
            coverage->recheck_frames[coverage->recheck_count++] = frame;
    }
    state->watch_index.frames[frame / 64] |= 1ull << (frame % 64);
    ++state->frame_count;
    state->frames_changed = true;
}

static void xs_sparse_put_slot(struct xs_sparse_state *state, struct xs_sparse_slot *slot)
{
    if (!slot || --slot->refs) return;
    /* A temporarily unmapped frame still owns its GPU contents. Its slot
     * can be recycled after the guest frees that allocation. */
    state->watch_index.frames[slot->frame / 64] &= ~(1ull << (slot->frame % 64));
    --state->frame_count;
    state->frames_changed = true;
}

static void xs_sparse_free_slot(struct xs_sparse_state *state, struct xs_sparse_slot *slot)
{
    state->frames[slot->frame] = NULL;
    slot->frame = 0;
    slot->next_free = slot->bank->free;
    slot->bank->free = slot;
}

static void xs_sparse_update_scan_mask(struct xs_sparse_slot *slot)
{
    UINT32 i = slot->offset / XS_SPARSE_TILE;
    UINT64 bit = 1ull << (i % 64);

    if (slot->active_refs && (slot->unwatched || slot->needs_scan || !slot->initialized))
        slot->bank->scan[i / 64] |= bit;
    else slot->bank->scan[i / 64] &= ~bit;
}

static void xs_sparse_deactivate_slot(struct xs_sparse_slot *slot)
{
    UINT32 i;

    if (!slot || --slot->active_refs) return;
    i = slot->offset / XS_SPARSE_TILE;
    slot->bank->active[i / 64] &= ~(1ull << (i % 64));
    xs_sparse_update_scan_mask(slot);
}

static void xs_sparse_deactivate_mapping(struct xs_sparse_mapping *map)
{
    UINT32 i;

    if (!map->active) return;
    for (i = 0; i < map->count; ++i) xs_sparse_deactivate_slot(map->slots[i]);
    map->active = false;
}

static void xs_sparse_drop_mapping(struct xs_sparse_state *state, struct xs_sparse_mapping *map)
{
    UINT32 i;

    xs_sparse_deactivate_mapping(map);
    for (i = 0; i < map->count; ++i) xs_sparse_put_slot(state, map->slots[i]);
    if (map->lease.cookie)
        state->gameos(GAMEOS_RELEASE_PHYSICAL_ALIAS, &map->lease, sizeof(map->lease), NULL, 0);
    HeapFree(GetProcessHeap(), 0, map);
}

static struct xs_sparse_bank *xs_sparse_create_bank(struct xs_device *dev, UINT32 memory_type_bits)
{
    const D3D12_HEAP_DESC heap_desc = {XS_SPARSE_BANK_SIZE, {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1},
            D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = XS_SPARSE_BANK_SIZE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_sparse_state *state = dev->sparse;
    struct xs_sparse_bank *bank;

    if ((UINT64)dev->vram_placed_bytes + XS_SPARSE_BANK_SIZE > xs_vram_budget()) return NULL;
    if (!(bank = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*bank)))) return NULL;
    if (FAILED(ID3D12Device2_CreateHeap(dev->host_dev, &heap_desc, &IID_ID3D12Heap, (void **)&bank->heap)))
        goto failed;
    if (state->scatter_pipeline)
    {
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        bank->scatter = SUCCEEDED(ID3D12Device2_CreatePlacedResource(dev->host_dev, bank->heap, 0, &desc,
                D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&bank->buffer));
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    }
    if ((!bank->scatter && FAILED(ID3D12Device2_CreatePlacedResource(dev->host_dev, bank->heap, 0, &desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&bank->buffer)))
            || FAILED(state->buffer_memory(bank->buffer, memory_type_bits, &bank->memory))
            || !(bank->shadow = VirtualAlloc(NULL, XS_SPARSE_BANK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
        goto failed;
    bank->next = state->banks;
    state->banks = bank;
    InterlockedAdd64(&dev->vram_placed_bytes, XS_SPARSE_BANK_SIZE);
    TRACE("Allocated %u MiB sparse bank for buffer %p.\n", XS_SPARSE_BANK_SIZE >> 20, bank->buffer);
    return bank;

failed:
    if (bank->buffer) ID3D12Resource_Release(bank->buffer);
    if (bank->heap) ID3D12Heap_Release(bank->heap);
    HeapFree(GetProcessHeap(), 0, bank);
    return NULL;
}

static bool xs_sparse_reclaim_batch(struct xs_sparse_state *state,
        struct gameos_physical_allocation *allocations, UINT32 count)
{
    UINT32 i;

    if (state->gameos(GAMEOS_QUERY_PHYSICAL_ALLOCATIONS, allocations, count * sizeof(*allocations), NULL, 0))
        return false;
    for (i = 0; i < count; ++i)
    {
        struct xs_sparse_slot *slot = state->frames[allocations[i].frame];
        if (slot->allocation != allocations[i].allocation) xs_sparse_free_slot(state, slot);
    }
    return true;
}

static void xs_sparse_reclaim_dormant(struct xs_sparse_state *state)
{
    struct gameos_physical_allocation allocations[128];
    struct xs_sparse_bank *bank;
    UINT32 i, count = 0;

    for (bank = state->banks; bank; bank = bank->next)
        for (i = 0; i < bank->used; ++i)
        {
            const struct xs_sparse_slot *slot = &bank->slots[i];
            if (!slot->frame || slot->refs) continue;
            allocations[count++] = (struct gameos_physical_allocation){.frame = slot->frame};
            if (count < ARRAY_SIZE(allocations)) continue;
            if (!xs_sparse_reclaim_batch(state, allocations, count)) return;
            count = 0;
        }
    if (count) xs_sparse_reclaim_batch(state, allocations, count);
}

static struct xs_sparse_bank *xs_sparse_find_bank(struct xs_sparse_state *state, UINT32 memory_type_bits)
{
    struct xs_sparse_bank *bank;
    VkDeviceMemory memory;

    for (bank = state->banks; bank; bank = bank->next)
        if ((bank->free || bank->used < XS_SPARSE_BANK_TILES)
                && SUCCEEDED(state->buffer_memory(bank->buffer, memory_type_bits, &memory))) break;
    return bank;
}

static struct xs_sparse_slot *xs_sparse_get_slot(struct xs_device *dev,
        const struct gameos_physical_tile *tile, UINT32 memory_type_bits)
{
    struct xs_sparse_state *state = dev->sparse;
    UINT32 frame = tile->frame;
    struct xs_sparse_slot *slot = state->frames[frame];
    struct xs_sparse_bank *bank;
    VkDeviceMemory memory;

    if (slot && slot->allocation != tile->allocation)
    {
        if (slot->refs) return NULL;
        xs_sparse_free_slot(state, slot);
        slot = NULL;
    }
    if (slot)
    {
        if (FAILED(state->buffer_memory(slot->bank->buffer, memory_type_bits, &memory))) return NULL;
        if (!slot->refs++)
            xs_sparse_track_frame(state, frame);
        return slot;
    }

    if (!(bank = xs_sparse_find_bank(state, memory_type_bits)))
    {
        xs_sparse_reclaim_dormant(state);
        bank = xs_sparse_find_bank(state, memory_type_bits);
    }
    if (!bank && !(bank = xs_sparse_create_bank(dev, memory_type_bits))) return NULL;
    if (bank->free)
    {
        slot = bank->free;
        bank->free = slot->next_free;
    }
    else
    {
        slot = &bank->slots[bank->used];
        slot->bank = bank;
        slot->offset = bank->used++ * XS_SPARSE_TILE;
    }
    slot->frame = frame;
    slot->allocation = tile->allocation;
    slot->refs = 1;
    slot->active_refs = 0;
    slot->unwatched = 0;
    slot->initialized = false;
    slot->needs_scan = true;
    slot->source_generation = 0;
    state->frames[frame] = slot;
    xs_sparse_track_frame(state, frame);
    return slot;
}

/* The returned snapshot pins every frame in the buffer, including the bytes
 * before its logical start. Keep the frame identities beside its fenced lease. */
static struct xs_sparse_mapping *xs_sparse_acquire(struct xs_sparse_state *state, UINT64 address, UINT64 size,
        bool initial)
{
    struct gameos_physical_tiles *tiles;
    struct xs_sparse_mapping *map;
    SIZE_T bytes;
    UINT32 count, i;
    bool resident = false;
    LONG status = STATUS_NOT_SUPPORTED;

    if (!address || !size || size > (UINT64)XS_SPARSE_TILE * (XS_SPARSE_FRAME_COUNT - 1)) return NULL;
    count = 1 + ((address & (XS_SPARSE_TILE - 1)) + size - 1) / XS_SPARSE_TILE;
    bytes = offsetof(struct gameos_physical_tiles, tiles) + (SIZE_T)count * sizeof(*tiles->tiles);
    if (!(map = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            sizeof(*map) + count * sizeof(*map->slots) + bytes))) return NULL;
    tiles = (void *)(map->slots + count);
    map->lease.address = address;
    map->lease.size = size;
    map->count = count;
    if (!ReadAcquire(&state->frame_view_unavailable))
    {
        status = state->gameos(GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME, &map->lease, sizeof(map->lease), tiles, bytes);
        map->by_frame = !status;
        if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
            InterlockedExchange(&state->frame_view_unavailable, 1);
    }
    if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
        status = state->gameos(GAMEOS_ACQUIRE_PHYSICAL_TILES, &map->lease, sizeof(map->lease), tiles, bytes);
    if (status || !map->lease.base
            || tiles->frame_size != XS_SPARSE_TILE || tiles->frame_count != count)
    {
        xs_sparse_drop_mapping(state, map);
        return NULL;
    }
    for (i = 0; i < count; ++i)
    {
        UINT32 frame = tiles->tiles[i].frame;

        if (frame >= XS_SPARSE_FRAME_COUNT || (map->by_frame && (UINT64)(frame + 1) * XS_SPARSE_TILE > map->lease.mapped_size))
        {
            xs_sparse_drop_mapping(state, map);
            return NULL;
        }
        if (frame) resident = true;
    }
    if (initial && !resident && !(tiles->flags & GAMEOS_PHYSICAL_TILES_RESERVED))
    {
        xs_sparse_drop_mapping(state, map);
        return NULL;
    }
    return map;
}

bool xs_sparse_supports_srv_range(struct xs_device *dev, UINT64 offset, UINT64 size)
{
    struct xs_sparse_state *state = dev->sparse;

    return state && state->supports_srv_range && state->supports_srv_range(dev->host_dev0, offset, size);
}

bool xs_sparse_create_buffer(struct xs_resource *res, const D3D12_RESOURCE_DESC *desc)
{
    struct xs_sparse_state *state = res->dev->sparse;
    struct xs_sparse_view *view;

    if (!state || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            || (res->xbox_va % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)
            || !(view = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*view)))) return false;
    if (!(view->mapping = xs_sparse_acquire(state, res->xbox_va, desc->Width, true))
            || FAILED(state->create(res->dev->host_dev0, desc->Width, view->mapping->lease.offset,
                    &view->buffer, &view->host)))
    {
        if (view->mapping) xs_sparse_drop_mapping(state, view->mapping);
        HeapFree(GetProcessHeap(), 0, view);
        return false;
    }

    EnterCriticalSection(&state->lock);
    view->prev = &state->views;
    if ((view->next = state->views)) view->next->prev = &view->next;
    state->views = view;
    ++state->view_count;
    state->alias_batch_valid = false;
    LeaveCriticalSection(&state->lock);
    res->host_res = view->host;
    res->sparse = view;
    TRACE("Sparse buffer %p at %#I64x width %#I64x.\n", res, res->xbox_va, desc->Width);
    return true;
}

void xs_sparse_detach(struct xs_device *dev, struct xs_sparse_view *view)
{
    struct xs_sparse_state *state = dev->sparse;

    EnterCriticalSection(&state->lock);
    *view->prev = view->next;
    if (view->next) view->next->prev = view->prev;
    --state->view_count;
    state->alias_batch_valid = false;
    xs_sparse_deactivate_mapping(view->mapping);
    state->sources_changed = !state->frame_view;
    view->prev = &state->detached;
    if ((view->next = state->detached)) view->next->prev = &view->next;
    state->detached = view;
    LeaveCriticalSection(&state->lock);
}

void xs_sparse_release(struct xs_device *dev, struct xs_sparse_view *view)
{
    struct xs_sparse_state *state = dev->sparse;

    EnterCriticalSection(&state->lock);
    *view->prev = view->next;
    if (view->next) view->next->prev = view->prev;
    xs_sparse_drop_mapping(state, view->mapping);
    LeaveCriticalSection(&state->lock);
    HeapFree(GetProcessHeap(), 0, view);
}

static void xs_sparse_activate_slot(struct xs_sparse_slot *slot)
{
    UINT32 index;

    if (slot->active_refs++) return;
    index = slot->offset / XS_SPARSE_TILE;
    slot->bank->active[index / 64] |= 1ull << (index % 64);
    slot->needs_scan = true;
    xs_sparse_update_scan_mask(slot);
}

static void xs_sparse_activate_mapping(struct xs_sparse_mapping *map, struct xs_sparse_mapping *previous,
        UINT32 count, const VkSparseMemoryBind *binds)
{
    UINT32 bind, i, end;

    /* A changed bind range names exactly the slots whose active ownership
     * moved. Transfer unchanged slots to the new mapping in place. Add
     * before removing so a tile moved within the view stays active. */
    for (bind = 0; bind < count; ++bind)
    {
        if (!binds[bind].memory) continue;
        i = binds[bind].resourceOffset / XS_SPARSE_TILE;
        end = i + binds[bind].size / XS_SPARSE_TILE;
        for (; i < end; ++i) xs_sparse_activate_slot(map->slots[i]);
    }
    if (previous)
    {
        for (bind = 0; bind < count; ++bind)
        {
            i = binds[bind].resourceOffset / XS_SPARSE_TILE;
            end = i + binds[bind].size / XS_SPARSE_TILE;
            for (; i < end; ++i) xs_sparse_deactivate_slot(previous->slots[i]);
        }
        previous->active = false;
    }
    map->active = true;
}

static void xs_sparse_append_bind(VkSparseMemoryBind *binds, UINT32 *count, UINT32 index,
        const struct xs_sparse_slot *slot)
{
    VkDeviceMemory memory = slot ? slot->bank->memory : VK_NULL_HANDLE;
    UINT64 offset = (UINT64)index * XS_SPARSE_TILE, bank_offset = slot ? slot->offset : 0;
    VkSparseMemoryBind *last = *count ? &binds[*count - 1] : NULL;

    if (last && last->resourceOffset + last->size == offset && last->memory == memory
            && (!memory || last->memoryOffset + last->size == bank_offset))
        last->size += XS_SPARSE_TILE;
    else
        binds[(*count)++] = (VkSparseMemoryBind){offset, XS_SPARSE_TILE, memory, bank_offset};
}

static bool xs_sparse_bind_view(struct xs_device *dev, struct xs_sparse_view *view,
        struct xs_sparse_mapping *previous, VkSparseBufferMemoryBindInfo *info)
{
    struct xs_sparse_state *state = dev->sparse;
    struct xs_sparse_mapping *map = view->mapping;
    struct gameos_physical_tiles *tiles = (void *)(map->slots + map->count);
    VkSparseMemoryBind *binds;
    UINT32 i, n = 0, holes = 0;

    if (!(binds = HeapAlloc(GetProcessHeap(), 0, map->count * sizeof(*binds)))) return false;
    for (i = 0; i < map->count; ++i)
    {
        const struct gameos_physical_tile *tile = &tiles->tiles[i];
        struct xs_sparse_slot *slot = NULL;

        if (tile->frame)
        {
            if (!(slot = xs_sparse_get_slot(dev, tile, view->buffer.requirements.memoryTypeBits)))
            {
                HeapFree(GetProcessHeap(), 0, binds);
                return false;
            }
        }
        else ++holes;
        map->slots[i] = slot;
        if (slot == (previous ? previous->slots[i] : NULL)) continue;
        xs_sparse_append_bind(binds, &n, i, slot);
    }
    TRACE("Sparse buffer %p maps %u tiles with %u holes in %u bind ranges.\n",
            view->host, map->count, holes, n);
    xs_sparse_activate_mapping(map, previous, n, binds);
    if (map->by_frame) state->frame_view = (const BYTE *)(UINT_PTR)map->lease.base;
    state->sources_changed = !state->frame_view;
    if (!n)
    {
        HeapFree(GetProcessHeap(), 0, binds);
        binds = NULL;
    }
    *info = (VkSparseBufferMemoryBindInfo){view->buffer.buffer, n, binds};
    return true;
}

static bool xs_sparse_check_aliases(struct xs_sparse_state *state)
{
    const SIZE_T header = offsetof(struct gameos_physical_alias_batch, checks);
    struct gameos_physical_alias_batch *batch = state->alias_batch;
    struct xs_sparse_view *view;
    UINT32 i;
    LONG status;

    if (state->alias_batch_unavailable) return false;
    if (!state->alias_batch_valid)
    {
        if (state->alias_capacity < state->view_count)
        {
            UINT32 capacity = max(state->view_count, 2 * state->alias_capacity);

            if (!(batch = realloc(batch, header + capacity * sizeof(*batch->checks)))) return false;
            state->alias_batch = batch;
            state->alias_capacity = capacity;
        }
        batch->mapping_generation = batch->protection_generation = 0;
        state->alias_index.generation = 0;
        batch->flags = 0;
        batch->count = state->view_count;
        for (i = 0, view = state->views; view; view = view->next, ++i)
            batch->checks[i] = (struct gameos_physical_alias_check){.cookie = view->mapping->lease.cookie};
        state->alias_batch_valid = true;
    }
    status = state->gameos(GAMEOS_CHECK_PHYSICAL_ALIASES, batch,
            header + batch->count * sizeof(*batch->checks), &state->alias_index, sizeof(state->alias_index));
    if (status == STATUS_NOT_SUPPORTED) state->alias_batch_unavailable = true;
    return !status;
}

static HRESULT xs_sparse_refresh_view(struct xs_device *dev, struct xs_sparse_view *view,
        VkSparseBufferMemoryBindInfo *info)
{
    struct xs_sparse_state *state = dev->sparse;
    struct xs_sparse_mapping *map = view->mapping, *retired;
    union
    {
        struct gameos_physical_tile_changes output;
        BYTE storage[offsetof(struct gameos_physical_tile_changes, changes)
                + XS_SPARSE_REFRESH_TILES * sizeof(struct gameos_physical_tile_change)];
    } refresh;
    VkSparseMemoryBind *binds;
    UINT32 i, count = 0;
    UINT64 replaced = 0;
    HRESULT hr = S_OK;
    LONG status;

    if (state->alias_refresh_unavailable || !map->by_frame || map->count < XS_SPARSE_REFRESH_MIN_VIEW)
        return S_FALSE;
    if (!(retired = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            sizeof(*retired) + XS_SPARSE_REFRESH_TILES * sizeof(*retired->slots))))
        return S_FALSE;
    if (!(binds = HeapAlloc(GetProcessHeap(), 0, XS_SPARSE_REFRESH_TILES * sizeof(*binds))))
    {
        HeapFree(GetProcessHeap(), 0, retired);
        return S_FALSE;
    }

    status = state->gameos(GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME, &map->lease, sizeof(map->lease),
            &refresh.output, sizeof(refresh.storage));
    if (status)
    {
        if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
            state->alias_refresh_unavailable = true;
        HeapFree(GetProcessHeap(), 0, binds);
        HeapFree(GetProcessHeap(), 0, retired);
        return S_FALSE;
    }

    /* Each replaced frame keeps both its old CPU pin and its GPU slot
     * until earlier submissions finish. Entries that only gained or lost
     * committed pages within the same frame retain the original binding. */
    retired->lease.cookie = refresh.output.retired_cookie;
    for (i = 0; i < refresh.output.count; ++i)
    {
        const struct gameos_physical_tile_change *change = &refresh.output.changes[i];
        struct xs_sparse_slot *old = map->slots[change->index];

        if ((old ? old->frame : 0) == change->tile.frame) continue;
        replaced |= 1ull << i;
        if (old) retired->slots[retired->count++] = old;
        map->slots[change->index] = NULL;
    }
    for (i = 0; i < refresh.output.count; ++i)
    {
        const struct gameos_physical_tile_change *change = &refresh.output.changes[i];
        struct xs_sparse_slot *slot = NULL;

        if (!(replaced & (1ull << i))) continue;
        if (change->tile.frame)
        {
            if (!(slot = xs_sparse_get_slot(dev, &change->tile, view->buffer.requirements.memoryTypeBits)))
            {
                hr = E_FAIL;
                break;
            }
            xs_sparse_activate_slot(slot);
        }
        map->slots[change->index] = slot;
        xs_sparse_append_bind(binds, &count, change->index, slot);
    }
    for (i = 0; i < retired->count; ++i) xs_sparse_deactivate_slot(retired->slots[i]);
    if (retired->count || retired->lease.cookie)
    {
        retired->retire_epoch = dev->submit_epoch;
        retired->next = state->retired;
        state->retired = retired;
    }
    else HeapFree(GetProcessHeap(), 0, retired);

    if (FAILED(hr) || !count)
    {
        HeapFree(GetProcessHeap(), 0, binds);
        count = 0;
        binds = NULL;
    }
    *info = (VkSparseBufferMemoryBindInfo){view->buffer.buffer, count, binds};
    TRACE("Refreshed %u of %u sparse tiles in %u bind ranges.\n", refresh.output.count, map->count, count);
    return hr;
}

static bool xs_sparse_update_bindings(struct xs_cmd_queue *q)
{
    struct xs_device *dev = q->dev;
    struct xs_sparse_state *state = dev->sparse;
    VkSparseBufferMemoryBindInfo *infos = NULL;
    struct xs_sparse_mapping *old, *previous;
    struct xs_sparse_view *view;
    UINT32 count = 0, i;
    bool success = false, batch;

    if (!state->views) return true;
    batch = xs_sparse_check_aliases(state);
    if (batch && (state->alias_batch->flags & GAMEOS_PHYSICAL_ALIASES_UNCHANGED)) return true;
    for (i = 0, view = state->views; view; view = view->next, ++i)
    {
        bool stale;

        previous = NULL;
        old = view->mapping;
        stale = batch ? state->alias_batch->checks[i].status
                : state->gameos(GAMEOS_CHECK_PHYSICAL_ALIAS, &old->lease, sizeof(old->lease), NULL, 0);
        if (!stale && view->bound) continue;
        if (!infos && !(infos = HeapAlloc(GetProcessHeap(), 0, state->view_count * sizeof(*infos)))) goto done;
        if (stale)
        {
            HRESULT hr = view->bound ? xs_sparse_refresh_view(dev, view, &infos[count]) : S_FALSE;

            if (FAILED(hr)) goto done;
            if (hr == S_OK)
            {
                if (infos[count].bindCount) ++count;
                continue;
            }
            if (!(view->mapping = xs_sparse_acquire(state, old->lease.address, old->lease.size, false)))
            {
                view->mapping = old;
                goto done;
            }
            old->retire_epoch = dev->submit_epoch;
            old->next = state->retired;
            state->retired = old;
            state->alias_batch_valid = false;
            if (view->bound) previous = old;
            view->bound = false;
        }
        if (!xs_sparse_bind_view(dev, view, previous, &infos[count])) goto done;
        if (infos[count].bindCount) ++count;
        view->bound = true;
    }
    success = !count || (SUCCEEDED(state->bind(q->host_queue, count, infos))
            && SUCCEEDED(ID3D12Device2_GetDeviceRemovedReason(dev->host_dev)));
done:
    while (count) HeapFree(GetProcessHeap(), 0, (void *)infos[--count].pBinds);
    if (infos) HeapFree(GetProcessHeap(), 0, infos);
    return success;
}

static void xs_sparse_refresh_legacy_sources(struct xs_sparse_state *state)
{
    UINT64 generation = ++state->source_generation;
    struct xs_sparse_view *view;
    UINT32 i;

    /* Older GameOS versions give each lease its own contiguous CPU alias.
     * Select an alias from a live view before reading those frames. */
    for (view = state->views; view; view = view->next)
    {
        const struct xs_sparse_mapping *map = view->mapping;

        for (i = 0; i < map->count; ++i)
        {
            struct xs_sparse_slot *slot = map->slots[i];

            if (!slot || slot->source_generation == generation) continue;
            slot->source_generation = generation;
            slot->legacy_source = (const BYTE *)(UINT_PTR)map->lease.base + (SIZE_T)i * XS_SPARSE_TILE;
        }
    }
    state->sources_changed = false;
}

static bool xs_sparse_reuse_watch_coverage(struct xs_sparse_state *state, UINT64 generation)
{
    ULONG size;
    LONG status;

    if (!state->watch_plan_valid || !state->watch_coverage_complete || state->watch_coverage_unavailable)
        return false;
    size = XS_SPARSE_COVERAGE_HEADER + state->range_count * sizeof(*state->watch_coverage->ranges);
    state->watch_index.generation = generation;
    status = state->gameos(GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE, state->watch_coverage, size,
            &state->watch_index, sizeof(state->watch_index));
    if (status)
    {
        if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED) state->watch_coverage_unavailable = true;
        return false;
    }
    memcpy(state->watch_coverage->frames, state->watch_index.frames, sizeof(state->watch_index.frames));
    state->watch_coverage->recheck_count = 0;
    state->watch_query->generation = state->watch_index.generation;
    TRACE("Retained %u sparse write watch intervals after frame membership changed.\n", state->range_count);
    return true;
}

static bool xs_sparse_refresh_frame_list(struct xs_sparse_state *state)
{
    UINT32 i, n, count = state->frame_count;
    UINT64 generation;

    if (!state->frames_changed) return true;
    generation = state->watch_query ? state->watch_query->generation : 0;
    if (!state->watch_query || count > state->frame_capacity)
    {
        UINT32 capacity = min(XS_SPARSE_FRAME_COUNT, max(count, 2 * state->frame_capacity));
        struct gameos_physical_mapping_query *query = malloc(XS_SPARSE_QUERY_HEADER + capacity * sizeof(*query->frames));
        struct gameos_physical_writes *writes = malloc(XS_SPARSE_WRITES_HEADER + capacity * sizeof(*writes->frames));

        if (!query || !writes)
        {
            free(query);
            free(writes);
            return false;
        }
        free(state->watch_query);
        free(state->writes);
        state->watch_query = query;
        state->writes = writes;
        state->frame_capacity = capacity;
    }

    /* GameOS accepts the bitmap for validation and recent writes. The
     * full queries still need a sorted list of the same leased frames. */
    state->watch_query->generation = 0;
    state->watch_query->frame_count = state->writes->frame_count = count;
    for (i = 0, n = 0; n < count && i < ARRAY_SIZE(state->watch_index.frames); ++i)
    {
        UINT64 frames = state->watch_index.frames[i];

        while (frames)
        {
            UINT32 frame = i * 64 + __builtin_ctzll(frames);

            state->watch_query->frames[n] = frame;
            if (state->write_delta_unavailable) state->writes->frames[n].frame = frame;
            ++n;
            frames &= frames - 1;
        }
    }
    state->frames_changed = false;
    if (!xs_sparse_reuse_watch_coverage(state, generation)) state->watch_plan_valid = false;
    return true;
}

static int __cdecl xs_sparse_compare_mapping(const void *pa, const void *pb)
{
    const struct gameos_physical_mapping *a = pa, *b = pb;
    return (a->address > b->address) - (a->address < b->address);
}

static bool xs_sparse_enable_watch(struct xs_sparse_state *state, UINT64 address, UINT64 size)
{
    UINT64 args[2] = {address, size};
    return !state->gameos(GAMEOS_ENABLE_WRITE_WATCH, args, sizeof(args), NULL, 0);
}

static void xs_sparse_mark_unwatched(struct xs_sparse_state *state, const struct gameos_physical_mapping *mapping)
{
    struct xs_sparse_slot *slot = state->frames[mapping->frame];

    state->watch_coverage_complete = false;
    slot->unwatched |= mapping->pages;
    xs_sparse_update_scan_mask(slot);
}

static bool xs_sparse_build_watch_plan(struct xs_sparse_state *state, struct gameos_physical_mappings *maps)
{
    struct gameos_physical_watch_coverage *coverage = state->watch_coverage_scratch;
    const struct gameos_watch_interval *old_ranges = state->watch_coverage ? state->watch_coverage->ranges : NULL;
    struct gameos_watch_interval *ranges;
    UINT32 i, j, count = maps->mapping_count;
    UINT32 range_count = 0, old_range = 0;
    struct gameos_physical_mapping *previous;
    UINT64 address, end;

    if (state->watch_plan_valid && count == state->last_mapping_count
            && (!count || !memcmp(state->last_mappings, maps->mappings, count * sizeof(*previous))))
        return true;
    state->watch_plan_valid = false;
    if (!(coverage = realloc(coverage, XS_SPARSE_COVERAGE_HEADER + count * sizeof(*ranges)))) return false;
    state->watch_coverage_scratch = coverage;
    ranges = coverage->ranges;
    if (count)
    {
        if (!(previous = realloc(state->last_mappings, count * sizeof(*previous)))) return false;
        state->last_mappings = previous;
        memcpy(previous, maps->mappings, count * sizeof(*previous));
        qsort(maps->mappings, count, sizeof(*previous), xs_sparse_compare_mapping);
    }

    state->watch_coverage_complete = true;
    for (i = 0; i < state->watch_query->frame_count; ++i)
    {
        struct xs_sparse_slot *slot = state->frames[state->watch_query->frames[i]];

        slot->unwatched = 0;
        xs_sparse_update_scan_mask(slot);
    }
    for (i = 0; i < count; i = j)
    {
        const struct gameos_physical_mapping *m = &maps->mappings[i];

        j = i + 1;
        if (m->pages != XS_SPARSE_ALL_PAGES)
        {
            xs_sparse_mark_unwatched(state, m);
            continue;
        }
        address = m->address;
        while (j < count && maps->mappings[j].pages == XS_SPARSE_ALL_PAGES
                && maps->mappings[j].address == address + (UINT64)(j - i) * XS_SPARSE_TILE) ++j;
        end = address + (UINT64)(j - i) * XS_SPARSE_TILE;

        /* Registration follows the CPU address range. GameOS rearms a
         * replaced mapping, and the next scan still checks kernel watch
         * coverage. An unsuccessful scan discards the saved ranges. */
        while (old_range < state->range_count && old_ranges[old_range].end <= address) ++old_range;
        if ((old_range < state->range_count && old_ranges[old_range].start <= address
                && old_ranges[old_range].end >= end) || xs_sparse_enable_watch(state, address, end - address))
        {
            ranges[range_count++] = (struct gameos_watch_interval){address, end};
            continue;
        }
        if (j == i + 1)
        {
            xs_sparse_mark_unwatched(state, m);
            continue;
        }
        /* A group may cross a reservation where watch cannot be enabled. */
        for (; i < j; ++i)
        {
            m = &maps->mappings[i];
            if (xs_sparse_enable_watch(state, m->address, XS_SPARSE_TILE))
                ranges[range_count++] = (struct gameos_watch_interval){m->address, m->address + XS_SPARSE_TILE};
            else
                xs_sparse_mark_unwatched(state, m);
        }
    }
    memcpy(coverage->frames, state->watch_index.frames, sizeof(coverage->frames));
    coverage->recheck_count = coverage->reserved = 0;
    state->watch_coverage_scratch = state->watch_coverage;
    state->watch_coverage = coverage;
    state->range_count = range_count;
    state->last_mapping_count = count;
    state->watch_plan_valid = true;
    return true;
}

static bool xs_sparse_watch_plan_is_current(struct xs_sparse_state *state, bool allow_full_replacements)
{
    struct gameos_physical_mapping_query query = {0};
    struct gameos_physical_mappings result;
    UINT64 generation;
    LONG status;

    if (!state->watch_plan_valid) return false;
    state->watch_index.generation = state->watch_query->generation;
    if (allow_full_replacements && state->watch_coverage_complete && !state->watch_validation_unavailable)
    {
        status = state->gameos(GAMEOS_VALIDATE_PHYSICAL_WATCHES, &state->watch_index, sizeof(state->watch_index),
                &generation, sizeof(generation));
        if (!status)
        {
            state->watch_query->generation = generation;
            return true;
        }
        if (status != STATUS_NOT_SUPPORTED) return false;
        state->watch_validation_unavailable = true;
    }
    if (!state->mapping_validation_unavailable)
    {
        status = state->gameos(GAMEOS_VALIDATE_PHYSICAL_MAPPINGS, &state->watch_index, sizeof(state->watch_index),
                &generation, sizeof(generation));
        if (!status)
        {
            state->watch_query->generation = generation;
            return true;
        }
        if (status != STATUS_NOT_SUPPORTED) return false;
        state->mapping_validation_unavailable = true;
    }
    return !state->gameos(GAMEOS_QUERY_PHYSICAL_MAPPINGS,
            &query, XS_SPARSE_QUERY_HEADER, &result, sizeof(result))
            && result.generation == state->watch_query->generation;
}

static bool xs_sparse_refresh_watch_plan(struct xs_sparse_state *state, ULONG query_bytes)
{
    struct gameos_physical_mappings *maps = state->watch_mappings;
    ULONG bytes = XS_SPARSE_MAPPINGS_HEADER + state->mapping_capacity * sizeof(*maps->mappings);
    LONG status;

    if (!maps && !(state->watch_mappings = maps = malloc(bytes))) return false;
    while ((status = state->gameos(GAMEOS_QUERY_PHYSICAL_MAPPINGS, state->watch_query, query_bytes, maps, bytes))
            == STATUS_BUFFER_TOO_SMALL)
    {
        UINT32 capacity = maps->mapping_count;
        bytes = XS_SPARSE_MAPPINGS_HEADER + capacity * sizeof(*maps->mappings);
        if (!(maps = realloc(maps, bytes))) return false;
        state->watch_mappings = maps;
        state->mapping_capacity = capacity;
    }
    if (status || maps->page_size != XS_SPARSE_CPU_PAGE) return false;
    if (state->watch_query->generation == maps->generation) return true;
    if (!xs_sparse_build_watch_plan(state, maps)) return false;
    state->watch_query->generation = maps->generation;
    return true;
}

static bool xs_sparse_query_writes(struct xs_sparse_state *state, ULONG bytes)
{
    UINT32 i;
    LONG status;

    if (!state->write_history_unavailable && state->writes->epoch && state->frame_count >= 256)
    {
        status = state->gameos(GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY, state->watch_index.frames,
                sizeof(state->watch_index.frames), state->writes, bytes);
        if (!status) return true;
        if (status == STATUS_NOT_SUPPORTED) state->write_history_unavailable = true;
    }
    if (!state->write_delta_unavailable)
    {
        status = state->gameos(GAMEOS_QUERY_PHYSICAL_WRITE_DELTA, state->watch_query->frames,
                state->frame_count * sizeof(*state->watch_query->frames), state->writes, bytes);
        if (status != STATUS_NOT_SUPPORTED) return !status;
        state->write_delta_unavailable = true;
        for (i = 0; i < state->frame_count; ++i) state->writes->frames[i].frame = state->watch_query->frames[i];
    }
    state->writes->frame_count = state->frame_count;
    return !state->gameos(GAMEOS_QUERY_PHYSICAL_WRITES, state->writes, bytes, NULL, 0);
}

static bool xs_sparse_select_dirty(struct xs_sparse_state *state, UINT32 *dirty_pages)
{
    struct xs_sparse_bank *bank;
    ULONG query_bytes, write_bytes;
    UINT32 i, index;

    if (!xs_sparse_refresh_frame_list(state)) return false;
    query_bytes = XS_SPARSE_QUERY_HEADER + state->frame_count * sizeof(*state->watch_query->frames);
    write_bytes = XS_SPARSE_WRITES_HEADER + state->frame_count * sizeof(*state->writes->frames);
    if (!state->upload_epoch)
    {
        state->writes->epoch = 0;
        if (!xs_sparse_query_writes(state, write_bytes)) return false;
    }
    if (!xs_sparse_watch_plan_is_current(state, true) && !xs_sparse_refresh_watch_plan(state, query_bytes)) return false;
    if (!xs_collect_physical_watches(state->watch_coverage->ranges, state->range_count))
    {
        state->watch_query->generation = 0;
        state->watch_plan_valid = false;
        state->range_count = 0;
        return false;
    }
    /* A replacement during collection can put a new writer behind the
     * scan cursor even if the addresses covered by the plan stay fixed. */
    if (!xs_sparse_watch_plan_is_current(state, false)) return false;
    state->writes->epoch = state->upload_epoch;
    if (!xs_sparse_query_writes(state, write_bytes)) return false;

    for (bank = state->banks; bank; bank = bank->next) memset(bank->dirty, 0, sizeof(bank->dirty));
    for (i = 0; i < state->writes->frame_count; ++i)
    {
        const struct gameos_physical_write *write = &state->writes->frames[i];
        struct xs_sparse_slot *slot = state->frames[write->frame];
        if (!write->pages || !slot->active_refs) continue;
        slot->dirty = write->pages;
        index = slot->offset / XS_SPARSE_TILE;
        slot->bank->dirty[index / 64] |= 1ull << (index % 64);
        if (slot->initialized) *dirty_pages += __builtin_popcount(write->pages);
    }
    return true;
}

static void xs_sparse_barrier(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after)
{
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING};

    barrier.Aliasing.pResourceBefore = before;
    barrier.Aliasing.pResourceAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

static const BYTE xs_sparse_zero_tile[XS_SPARSE_TILE];

struct xs_sparse_upload_batch
{
    UINT64 uploaded, zeroed;
    struct xs_upload_address_span scatter_span;
    ID3D12Resource *scatter_buffer;
    UINT32 scatter_count;
    UINT32 zero_count;
    struct vkd3d_buffer_zero_range zeros[64];
};

static bool xs_sparse_flush_zero_ranges(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        struct xs_sparse_upload_batch *batch)
{
    UINT32 i;

    if (!batch->zero_count) return true;
    xs_flush_sparse_uploads();
    if (xs_record_zero_buffer_ranges(dev, list, batch->zero_count, batch->zeros))
    {
        for (i = 0; i < batch->zero_count; ++i) batch->zeroed += batch->zeros[i].size;
    }
    else
    {
        for (i = 0; i < batch->zero_count; ++i)
        {
            const struct vkd3d_buffer_zero_range *range = &batch->zeros[i];
            UINT64 offset;

            for (offset = 0; offset < range->size; )
            {
                SIZE_T size = min(range->size - offset, sizeof(xs_sparse_zero_tile));

                if (!xs_stage_sparse_upload(dev, list, range->resource, range->offset + offset,
                        xs_sparse_zero_tile, size)) return false;
                batch->uploaded += size;
                offset += size;
            }
        }
    }
    batch->zero_count = 0;
    return true;
}

static bool xs_sparse_zero_range(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        struct xs_sparse_upload_batch *batch, ID3D12Resource *buffer, UINT64 offset, UINT32 size)
{
    if (batch->zero_count)
    {
        struct vkd3d_buffer_zero_range *last = &batch->zeros[batch->zero_count - 1];

        if (last->resource == buffer && last->offset + last->size == offset)
        {
            last->size += size;
            return true;
        }
    }
    if (batch->zero_count == ARRAY_SIZE(batch->zeros) && !xs_sparse_flush_zero_ranges(dev, list, batch)) return false;
    batch->zeros[batch->zero_count++] = (struct vkd3d_buffer_zero_range){buffer, offset, size};
    return true;
}

#if defined(__x86_64__) && !defined(__arm64ec__)
static inline __m128i xs_sparse_compare_bytes(const BYTE *snapshot, const BYTE *shadow)
{
    return _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)snapshot), _mm_loadu_si128((const __m128i *)shadow));
}
#endif

/* End a run at the first differing or matching byte. Bytes that still
 * match the CPU shadow may have newer device-side writes. */
static inline SIZE_T xs_sparse_run_end(const BYTE *snapshot, const BYTE *shadow, SIZE_T start, SIZE_T size, bool equal)
{
#if defined(__x86_64__) && !defined(__arm64ec__)
    UINT32 expected = equal ? 0xffffu : 0;

    for (; size - start >= 64; start += 64)
    {
        UINT32 mask = _mm_movemask_epi8(xs_sparse_compare_bytes(snapshot + start, shadow + start)) ^ expected;
        __m128i a, b, c;

        /* Look at the first vector before skipping the rest. Short runs
         * can end immediately, including a patch surrounded by clean bytes. */
        if (mask) return start + __builtin_ctz(mask);
        a = xs_sparse_compare_bytes(snapshot + start + 16, shadow + start + 16);
        b = xs_sparse_compare_bytes(snapshot + start + 32, shadow + start + 32);
        c = xs_sparse_compare_bytes(snapshot + start + 48, shadow + start + 48);
        mask = _mm_movemask_epi8(equal ? _mm_and_si128(a, _mm_and_si128(b, c))
                : _mm_or_si128(a, _mm_or_si128(b, c)));
        if (mask != expected)
        {
            start += 16;
            break;
        }
    }
    for (; size - start >= 16; start += 16)
    {
        UINT32 mask = _mm_movemask_epi8(xs_sparse_compare_bytes(snapshot + start, shadow + start)) ^ expected;

        if (mask) return start + __builtin_ctz(mask);
    }
#endif
    while (start < size && (snapshot[start] == shadow[start]) == equal) ++start;
    return start;
}

static bool xs_sparse_upload_range(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        struct xs_sparse_slot *slot, ID3D12Resource *view, const BYTE *source,
        UINT32 offset, UINT32 size, struct xs_sparse_upload_batch *batch)
{
    struct xs_sparse_state *state = dev->sparse;
    BYTE *shadow = slot->bank->shadow + slot->offset + offset, *snapshot = state->snapshot;
    SIZE_T start, end = 0;

    if (slot->initialized && !memcmp(shadow, source + offset, size)) return true;
    memcpy(snapshot, source + offset, size);
    if (!batch->uploaded && !batch->zeroed && !batch->zero_count) xs_sparse_barrier(list, slot->bank->buffer, view);
    if (!slot->initialized && !memcmp(snapshot, xs_sparse_zero_tile, size))
    {
        if (!xs_sparse_zero_range(dev, list, batch, slot->bank->buffer, slot->offset + offset, size)) return false;
        /* A fresh bank's shadow is already zero. A reused slot may still
         * contain the previous allocation's CPU snapshot. */
        if (slot->shadow_has_data) memset(shadow, 0, size);
        slot->shadow_has_data = false;
        slot->initialized = true;
        return true;
    }
    do
    {
        if (slot->initialized)
        {
            start = xs_sparse_run_end(snapshot, shadow, end, size, true);
            if (start == size) break;
            end = xs_sparse_run_end(snapshot, shadow, start + 1, size, false);
        }
        else
        {
            start = 0;
            end = size;
        }

        if (!xs_stage_sparse_upload(dev, list, slot->bank->buffer, slot->offset + offset + start,
                snapshot + start, end - start))
            return false;
        memcpy(shadow + start, snapshot + start, end - start);
        slot->shadow_has_data = true;
        batch->uploaded += end - start;
    } while (end < size);
    slot->initialized = true;
    return true;
}

static UINT32 xs_sparse_next_page_run(UINT32 *pages, UINT32 *offset)
{
    UINT32 first = __builtin_ctz(*pages), count = __builtin_ctz(~(*pages >> first));

    *offset = first * XS_SPARSE_CPU_PAGE;
    *pages &= ~(((1u << count) - 1) << first);
    return count * XS_SPARSE_CPU_PAGE;
}

static UINT32 xs_sparse_slot_pages(const struct xs_sparse_slot *slot, bool selected, bool dirty)
{
    if (!selected || !slot->initialized || slot->needs_scan) return XS_SPARSE_ALL_PAGES;
    return slot->unwatched | (dirty ? slot->dirty : 0);
}

/* A guest store can dirty a PTE without changing the CPU snapshot. A
 * leased frame stays readable across alias changes, so comparison can
 * finish without waiting for a GPU allocator when the bytes match. */
static bool xs_sparse_tiles_unchanged(const BYTE *frame_view, struct xs_sparse_bank *bank, UINT32 word,
        UINT64 tiles, UINT64 dirty, bool selected, UINT32 *scanned, UINT64 *compared)
{
    if (!frame_view) return false;
    while (tiles)
    {
        UINT32 bit = __builtin_ctzll(tiles), pages;
        struct xs_sparse_slot *slot = &bank->slots[word * 64 + bit];
        const BYTE *source = frame_view + (SIZE_T)slot->frame * XS_SPARSE_TILE;
        const BYTE *shadow = bank->shadow + slot->offset;

        if (!slot->initialized) return false;
        pages = xs_sparse_slot_pages(slot, selected, dirty & (1ull << bit));
        while (pages)
        {
            UINT32 offset, size = xs_sparse_next_page_run(&pages, &offset);

            if (memcmp(shadow + offset, source + offset, size)) return false;
            *compared += size;
        }
        ++*scanned;
        slot->needs_scan = false;
        xs_sparse_update_scan_mask(slot);
        tiles &= tiles - 1;
    }
    return true;
}

static bool xs_sparse_upload_pages(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        struct xs_sparse_slot *slot, ID3D12Resource *view, UINT32 pages,
        struct xs_sparse_upload_batch *batch, UINT64 *compared)
{
    const BYTE *frame_view = dev->sparse->frame_view;
    const BYTE *source = frame_view ? frame_view + (SIZE_T)slot->frame * XS_SPARSE_TILE : slot->legacy_source;

    while (pages)
    {
        UINT32 offset, size = xs_sparse_next_page_run(&pages, &offset);

        *compared += size;
        if (!xs_sparse_upload_range(dev, list, slot, view, source, offset, size, batch)) return false;
    }
    slot->needs_scan = false;
    xs_sparse_update_scan_mask(slot);
    return true;
}

struct xs_sparse_upload_diff
{
    UINT32 run_count, changed_size, run_capacity;
    struct xs_sparse_upload_run *runs;
    struct xs_sparse_upload_run inline_runs[128];
    BYTE snapshot[XS_SPARSE_TILE];
};

struct xs_sparse_patch
{
    UINT32 word_and_mask, value;
};
C_ASSERT(sizeof(struct xs_sparse_patch) == 2 * sizeof(UINT32));
C_ASSERT(XS_SPARSE_BANK_SIZE / sizeof(UINT32) <= (1u << XS_SPARSE_PATCH_WORD_BITS));

struct xs_sparse_upload_jobs
{
    struct xs_sparse_state *state;
    struct { struct xs_sparse_slot *slot; UINT32 pages; } inputs[XS_SPARSE_UPLOAD_TILES];
    PTP_WORK work;
    LONG next;
    UINT32 count, bytes;
    bool parallel;
};

static bool xs_sparse_grow_upload_runs(struct xs_sparse_upload_diff *diff)
{
    struct xs_sparse_upload_run *runs;
    UINT32 capacity = min(diff->run_capacity * 2, XS_SPARSE_TILE / 2);
    SIZE_T size = (SIZE_T)capacity * sizeof(*runs);

    /* A tile has at most one run per pair of changed and clean bytes. */
    if (capacity == diff->run_capacity) return false;
    if (diff->runs == diff->inline_runs)
    {
        if (!(runs = HeapAlloc(GetProcessHeap(), 0, size))) return false;
        memcpy(runs, diff->inline_runs, sizeof(diff->inline_runs));
    }
    else if (!(runs = HeapReAlloc(GetProcessHeap(), 0, diff->runs, size))) return false;
    diff->runs = runs;
    diff->run_capacity = capacity;
    return true;
}

static void CALLBACK xs_sparse_compare_uploads(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_sparse_upload_jobs *jobs = context;
    UINT32 i;

    while ((i = InterlockedExchangeAdd(&jobs->next, 1)) < jobs->count)
    {
        const struct xs_sparse_slot *slot = jobs->inputs[i].slot;
        struct xs_sparse_upload_diff *diff = &jobs->state->upload_diffs[i];
        UINT32 pages = jobs->inputs[i].pages;
        const BYTE *source = jobs->state->frame_view + (SIZE_T)slot->frame * XS_SPARSE_TILE;
        const BYTE *shadow = slot->bank->shadow + slot->offset;

        if (!slot->initialized)
        {
            diff->run_count = ~0u;
            continue;
        }
        diff->run_count = 0;
        diff->changed_size = 0;
        if (!diff->runs)
        {
            diff->runs = diff->inline_runs;
            diff->run_capacity = ARRAY_SIZE(diff->inline_runs);
        }
        while (pages)
        {
            UINT32 offset, size = xs_sparse_next_page_run(&pages, &offset);
            BYTE *snapshot = diff->snapshot + offset;
            SIZE_T start, end = 0;

            if (!memcmp(source + offset, shadow + offset, size)) continue;
            memcpy(snapshot, source + offset, size);
            while ((start = xs_sparse_run_end(snapshot, shadow + offset, end, size, true)) < size)
            {
                if (diff->run_count == diff->run_capacity && !xs_sparse_grow_upload_runs(diff))
                {
                    diff->run_count = ~0u;
                    pages = 0;
                    break;
                }
                end = xs_sparse_run_end(snapshot, shadow + offset, start + 1, size, false);
                diff->runs[diff->run_count++] = (struct xs_sparse_upload_run){offset + start, end - start};
                diff->changed_size += end - start;
            }
        }
    }
}

static inline struct xs_sparse_patch xs_sparse_patch_word(const BYTE *snapshot,
        UINT32 tile_word, UINT32 word, UINT32 mask)
{
    struct xs_sparse_patch patch;

    patch.word_and_mask = (tile_word + word) | (mask << XS_SPARSE_PATCH_WORD_BITS);
    memcpy(&patch.value, snapshot + word * sizeof(UINT32), sizeof(patch.value));
    return patch;
}

static UINT32 xs_sparse_pack_patches(const struct xs_sparse_upload_diff *diff,
        UINT32 tile_offset, struct xs_sparse_patch *patches)
{
    UINT32 i, count = 0, word = ~0u, mask = 0;
    UINT32 tile_word = tile_offset / sizeof(UINT32);

    /* Runs are ordered and disjoint. Merge changes to the same dword
     * before writing the record to write-combined upload memory. */
    for (i = 0; i < diff->run_count; ++i)
    {
        UINT32 offset = diff->runs[i].offset, remaining = diff->runs[i].size;

        while (remaining)
        {
            UINT32 next = offset / 4, byte = offset % 4;
            UINT32 size = min(remaining, 4 - byte);

            if (word != next)
            {
                if (mask)
                    patches[count++] = xs_sparse_patch_word(diff->snapshot, tile_word, word, mask);
                word = next;
                mask = 0;
            }
            mask |= ((1u << size) - 1) << byte;
            offset += size;
            remaining -= size;
        }
    }
    if (mask)
        patches[count++] = xs_sparse_patch_word(diff->snapshot, tile_word, word, mask);
    return count;
}

static void xs_sparse_update_shadow(BYTE *shadow, const struct xs_sparse_upload_diff *diff)
{
    UINT32 start = diff->runs[0].offset, end = start + diff->runs[0].size;
    UINT32 i;

    /* A short gap between runs lies in captured pages and still matches
     * the shadow. Merge the CPU copies without including it in GPU writes. */
    for (i = 1; i < diff->run_count; ++i)
    {
        const struct xs_sparse_upload_run *run = &diff->runs[i];

        if (run->offset - end > 32)
        {
            memcpy(shadow + start, diff->snapshot + start, end - start);
            start = run->offset;
        }
        end = run->offset + run->size;
    }
    memcpy(shadow + start, diff->snapshot + start, end - start);
}

static void xs_sparse_dispatch_patches(struct xs_sparse_state *state, ID3D12GraphicsCommandList *list,
        ID3D12Resource *view, ID3D12Resource *buffer, D3D12_GPU_VIRTUAL_ADDRESS patches, UINT32 count)
{
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS}};

    /* Bank and guest buffers name the same physical memory. Order the
     * read/modify/write against copies and all previously submitted aliases. */
    xs_flush_sparse_uploads();
    xs_sparse_barrier(list, view, buffer);
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, state->scatter_root);
    ID3D12GraphicsCommandList_SetPipelineState(list, state->scatter_pipeline);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(list, 0, count, 0);
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 1, patches);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 2, ID3D12Resource_GetGPUVirtualAddress(buffer));
    ID3D12GraphicsCommandList_Dispatch(list, (count + 63) / 64, 1, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    xs_sparse_barrier(list, buffer, view);
}

static void xs_sparse_flush_scatter(struct xs_sparse_state *state, ID3D12GraphicsCommandList *list,
        ID3D12Resource *view, struct xs_sparse_upload_batch *batch)
{
    if (!batch->scatter_count) return;
    xs_sparse_dispatch_patches(state, list, view, batch->scatter_buffer, batch->scatter_span.address, batch->scatter_count);
    TRACE("Dispatched %u sparse patches.\n", batch->scatter_count);
    batch->scatter_count = 0;
    batch->scatter_buffer = NULL;
}

static bool xs_sparse_scatter_uploads(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        ID3D12Resource *view, const struct xs_sparse_upload_jobs *jobs,
        struct xs_sparse_upload_batch *batch, UINT64 *scattered)
{
    UINT32 first, end, i;

    /* Each tile occurs once in bank order. Patching these tiles can
     * precede the remaining transfers, which touch disjoint tiles. */
    for (first = 0; first < jobs->count; first = end)
    {
        struct xs_sparse_bank *bank = jobs->inputs[first].slot->bank;
        UINT32 runs = 0, bytes = 0, count = 0, capacity;
        struct xs_sparse_patch *patches = NULL;
        UINT64 tiles = 0;

        for (end = first; end < jobs->count && jobs->inputs[end].slot->bank == bank; ++end)
        {
            const struct xs_sparse_upload_diff *diff = &jobs->state->upload_diffs[end];

            if (bank->scatter && diff->run_count >= 2 && diff->run_count != ~0u
                    && diff->changed_size <= sizeof(UINT32) * diff->run_count)
            {
                tiles |= 1ull << end;
                runs += diff->run_count;
                bytes += diff->changed_size;
            }
        }
        if (runs < XS_SPARSE_SCATTER_MIN_RUNS) continue;
        if (!xs_sparse_flush_zero_ranges(dev, list, batch)) return false;

        /* Disjoint tiles in the same bank can share a dispatch while the
         * patch array remains at the tail of the fenced upload chunk. */
        capacity = min(bytes, __builtin_popcountll(tiles) * (XS_SPARSE_TILE / sizeof(UINT32)));
        if (batch->scatter_buffer == bank->buffer && batch->scatter_count + capacity <= XS_SPARSE_SCATTER_MAX_PATCHES)
            patches = xs_resize_upload_address(dev, &batch->scatter_span, (batch->scatter_count + capacity) * sizeof(*patches));
        if (!patches)
        {
            xs_sparse_flush_scatter(jobs->state, list, view, batch);
            if (!(patches = xs_reserve_upload_address(dev, capacity * sizeof(*patches),
                    XS_SPARSE_SCATTER_ALIGNMENT, &batch->scatter_span))) continue;
            batch->scatter_buffer = bank->buffer;
        }
        for (i = first; i < end; ++i)
            if (tiles & (1ull << i))
                count += xs_sparse_pack_patches(&jobs->state->upload_diffs[i],
                        jobs->inputs[i].slot->offset, patches + batch->scatter_count + count);
        batch->scatter_count += count;
        xs_resize_upload_address(dev, &batch->scatter_span, batch->scatter_count * sizeof(*patches));
        *scattered |= tiles;
        TRACE("Prepared %u bytes in %u sparse patches from %u upload runs.\n", bytes, count, runs);
    }
    return true;
}

static bool xs_sparse_upload_tiles(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        ID3D12Resource *view, struct xs_sparse_upload_jobs *jobs,
        struct xs_sparse_upload_batch *batch, UINT64 *compared)
{
    struct xs_sparse_state *state = jobs->state;
    bool parallel = jobs->parallel && jobs->count > 1 && jobs->bytes >= XS_SPARSE_PARALLEL_MIN_BYTES;
    bool prepared = false;
    UINT64 scattered = 0;
    UINT32 i;

    if (parallel || (state->scatter_pipeline && jobs->bytes))
    {
        PTP_WORK work = NULL;

        if (!state->upload_diffs)
            state->upload_diffs = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    sizeof(*state->upload_diffs) * ARRAY_SIZE(jobs->inputs));
        if (state->upload_diffs && parallel)
        {
            if (!jobs->work) jobs->work = CreateThreadpoolWork(xs_sparse_compare_uploads, jobs, NULL);
            work = jobs->work;
        }
        if (state->upload_diffs && (work || state->scatter_pipeline))
        {
            /* The frame view stays mapped independently of guest VA aliases.
             * The caller holds the sparse lock until both readers are done.
             * Only the submit thread records and advances the upload shadow. */
            jobs->next = 0;
            if (work) SubmitThreadpoolWork(work);
            xs_sparse_compare_uploads(NULL, jobs, NULL);
            if (work) WaitForThreadpoolWorkCallbacks(work, TRUE);
            prepared = true;
            TRACE("Batched sparse upload planning for %u tiles (%s).\n", jobs->count, work ? "parallel" : "inline");
        }
    }
    if (prepared && state->scatter_pipeline && !xs_sparse_scatter_uploads(dev, list, view, jobs, batch, &scattered))
        return false;
    for (i = 0; i < jobs->count; ++i)
    {
        struct xs_sparse_slot *slot = jobs->inputs[i].slot;
        UINT32 pages = jobs->inputs[i].pages;
        const struct xs_sparse_upload_diff *diff = prepared ? &state->upload_diffs[i] : NULL;

        if (!diff || diff->run_count == ~0u)
        {
            xs_sparse_flush_scatter(state, list, view, batch);
            if (!xs_sparse_upload_pages(dev, list, slot, view, pages, batch, compared)) return false;
            continue;
        }
        if (diff->run_count)
        {
            if (!(scattered & (1ull << i)))
            {
                xs_sparse_flush_scatter(state, list, view, batch);
                if (!batch->uploaded && !batch->zeroed && !batch->zero_count)
                    xs_sparse_barrier(list, slot->bank->buffer, view);
                if (!xs_stage_sparse_upload_runs(dev, list, slot->bank->buffer, slot->offset,
                        diff->snapshot, diff->changed_size, diff->runs, diff->run_count))
                {
                    if (!xs_sparse_upload_pages(dev, list, slot, view, pages, batch, compared)) return false;
                    continue;
                }
            }
            xs_sparse_update_shadow(slot->bank->shadow + slot->offset, diff);
            slot->shadow_has_data = true;
            batch->uploaded += diff->changed_size;
        }
        *compared += __builtin_popcount(pages) * XS_SPARSE_CPU_PAGE;
        slot->needs_scan = false;
        xs_sparse_update_scan_mask(slot);
    }
    jobs->count = jobs->bytes = 0;
    return true;
}

bool xs_sparse_prepare(struct xs_upload_recording *upload, bool *recorded)
{
    struct xs_cmd_queue *q = upload->queue;
    ID3D12GraphicsCommandList *list = upload->list;
    struct xs_device *dev = q->dev;
    struct xs_sparse_state *state = dev->sparse;
    struct xs_sparse_mapping **entry, *map;
    struct xs_sparse_bank *bank;
    struct xs_sparse_upload_batch batch = {0};
    struct xs_sparse_upload_jobs jobs;
    bool success = false, rebuild = false, selected, plan;
    UINT32 i, scanned = 0, dirty_pages;
    UINT64 safe_epoch, compared = 0;

    if (!state) return true;
    if (xs_sparse_failed(dev) || !q->epoch_fence) return false;
    jobs.state = state;
    jobs.count = jobs.bytes = 0;
    jobs.work = NULL;
    safe_epoch = xs_device_gpu_safe_epoch(dev);
    EnterCriticalSection(&state->lock);
    for (entry = &state->retired; (map = *entry); )
    {
        if (map->retire_epoch > safe_epoch)
            entry = &map->next;
        else
        {
            *entry = map->next;
            xs_sparse_drop_mapping(state, map);
        }
    }
refresh:
    if (!xs_sparse_update_bindings(q)) goto done;

    if (state->sources_changed)
    {
        xs_sparse_refresh_legacy_sources(state);
        rebuild = true;
    }
    dirty_pages = 0;
    selected = state->views && xs_sparse_select_dirty(state, &dirty_pages);
    jobs.parallel = selected && dirty_pages >= XS_SPARSE_PARALLEL_MIN_BYTES / XS_SPARSE_CPU_PAGE
            && xs_watch_parallel_enabled();
    /* A few dirty pages can contain enough short runs for scatter even
     * when there is too little data to justify starting a worker. */
    plan = selected && state->frame_view && (jobs.parallel || (state->scatter_pipeline && dirty_pages));

    /* Visit only selected tiles, in bank offset order to batch copies. */
    for (bank = state->banks; bank; bank = bank->next)
        for (i = 0; i < XS_SPARSE_BANK_WORDS; ++i)
        {
            UINT64 dirty = bank->dirty[i], tiles = selected ? bank->scan[i] | dirty : bank->active[i];

            if (tiles && !list && !(list = xs_try_get_upload_list(upload)))
            {
                if (upload->attempted) goto done;
                if (xs_sparse_tiles_unchanged(state->frame_view, bank, i, tiles, dirty, selected, &scanned, &compared))
                    continue;
                /* Writers and remaps can proceed during the wait.
                 * Collect again from the same upload epoch. */
                LeaveCriticalSection(&state->lock);
                if (!(list = xs_get_upload_list(upload))) return false;
                EnterCriticalSection(&state->lock);
                compared = scanned = 0;
                goto refresh;
            }
            while (tiles)
            {
                UINT32 bit = __builtin_ctzll(tiles);
                struct xs_sparse_slot *slot = &bank->slots[i * 64 + bit];
                UINT32 pages = xs_sparse_slot_pages(slot, selected, dirty & (1ull << bit));

                if (plan)
                {
                    jobs.inputs[jobs.count].slot = slot;
                    jobs.inputs[jobs.count++].pages = pages;
                    if (slot->initialized) jobs.bytes += __builtin_popcount(pages) * XS_SPARSE_CPU_PAGE;
                    if (jobs.count == ARRAY_SIZE(jobs.inputs)
                            && !xs_sparse_upload_tiles(dev, list, state->views->host, &jobs, &batch, &compared))
                        goto done;
                }
                else if (!xs_sparse_upload_pages(dev, list, slot, state->views->host, pages, &batch, &compared))
                    goto done;
                ++scanned;
                tiles &= tiles - 1;
            }
        }
    if (jobs.count && !xs_sparse_upload_tiles(dev, list, state->views->host, &jobs, &batch, &compared)) goto done;
    if (batch.scatter_count) xs_sparse_flush_scatter(state, list, state->views->host, &batch);
    if (!xs_sparse_flush_zero_ranges(dev, list, &batch)) goto done;
    if (batch.uploaded || batch.zeroed)
    {
        xs_flush_sparse_uploads();
        xs_sparse_barrier(list, state->banks->buffer, state->views->host);
        *recorded = true;
    }
    if (selected) state->upload_epoch = state->writes->epoch;
    TRACE("Sparse upload compared %I64u bytes and transferred %I64u, zeroed %I64u on device"
            " (journal %u, %u tiles, rebuilt sources %u).\n",
            compared, batch.uploaded, batch.zeroed, selected, scanned, rebuild);
    success = true;
done:
    if (jobs.work) CloseThreadpoolWork(jobs.work);
    LeaveCriticalSection(&state->lock);
    return success;
}

void xs_sparse_accept_readback(struct xs_resource *res, UINT64 offset, const void *data, SIZE_T size)
{
    struct xs_sparse_state *state = res->dev->sparse;
    const BYTE *src = data;
    struct xs_sparse_mapping *map;

    if (!res->sparse || offset > res->desc.Width || size > res->desc.Width - offset) return;
    EnterCriticalSection(&state->lock);
    memcpy((BYTE *)res->cpu_ptr + offset, data, size);
    map = res->sparse->mapping;
    if (res->sparse->bound && !state->gameos(GAMEOS_CHECK_PHYSICAL_ALIAS, &map->lease, sizeof(map->lease), NULL, 0))
    {
        offset += map->lease.offset;
        while (size)
        {
            struct xs_sparse_slot *slot = map->slots[offset / XS_SPARSE_TILE];
            UINT32 in_tile = offset % XS_SPARSE_TILE;
            SIZE_T length = min(size, XS_SPARSE_TILE - in_tile);
            if (slot && slot->initialized)
            {
                memcpy(slot->bank->shadow + slot->offset + in_tile, src, length);
                slot->shadow_has_data = true;
            }
            offset += length;
            size -= length;
            src += length;
        }
    }
    LeaveCriticalSection(&state->lock);
}

void xs_sparse_destroy(struct xs_device *dev)
{
    struct xs_sparse_state *state = dev->sparse;
    struct xs_sparse_mapping *map;
    struct xs_sparse_bank *bank;

    if (!state) return;
    while (state->detached)
    {
        struct xs_sparse_view *view = state->detached;
        ID3D12Resource_Release(view->host);
        xs_sparse_release(dev, view);
    }
    while ((map = state->retired))
    {
        state->retired = map->next;
        xs_sparse_drop_mapping(state, map);
    }
    while ((bank = state->banks))
    {
        state->banks = bank->next;
        ID3D12Resource_Release(bank->buffer);
        ID3D12Heap_Release(bank->heap);
        VirtualFree(bank->shadow, 0, MEM_RELEASE);
        HeapFree(GetProcessHeap(), 0, bank);
    }
    DeleteCriticalSection(&state->lock);
    free(state->alias_batch);
    free(state->watch_query);
    free(state->watch_mappings);
    free(state->last_mappings);
    free(state->watch_coverage);
    free(state->watch_coverage_scratch);
    free(state->writes);
    if (state->upload_diffs)
    {
        UINT32 i;

        for (i = 0; i < XS_SPARSE_UPLOAD_TILES; ++i)
        {
            struct xs_sparse_upload_diff *diff = &state->upload_diffs[i];

            if (diff->runs && diff->runs != diff->inline_runs) HeapFree(GetProcessHeap(), 0, diff->runs);
        }
        HeapFree(GetProcessHeap(), 0, state->upload_diffs);
    }
    if (state->scatter_pipeline) ID3D12PipelineState_Release(state->scatter_pipeline);
    if (state->scatter_root) ID3D12RootSignature_Release(state->scatter_root);
    HeapFree(GetProcessHeap(), 0, state->frames);
    HeapFree(GetProcessHeap(), 0, state);
    dev->sparse = NULL;
    ID3D12CommandQueue_Release(dev->shared_host_queue);
    dev->shared_host_queue = NULL;
}

bool xs_sparse_finish(struct xs_device *dev)
{
    ID3D12Fence *fence;
    HANDLE event;
    bool complete = false, registered;

    if (!dev->sparse || !dev->sparse->banks) return true;
    if (SUCCEEDED(ID3D12Device2_CreateFence(dev->host_dev, 0, 0, &IID_ID3D12Fence, (void **)&fence)))
    {
        if ((event = CreateEventW(NULL, FALSE, FALSE, NULL)))
        {
            registered = SUCCEEDED(ID3D12CommandQueue_Signal(dev->shared_host_queue, fence, 1))
                    && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
            complete = registered && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
            if (!registered || complete) CloseHandle(event);
        }
        ID3D12Fence_Release(fence);
    }
    if (!complete) WARN("Retaining sparse backing after the queue failed to retire.\n");
    return complete;
}
