/*
 * Copyright 2016 Józef Kucia for CodeWeavers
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

#ifndef __VKD3D_H
#define __VKD3D_H

#include <vkd3d_types.h>

#ifndef VKD3D_NO_WIN32_TYPES
# include <windows.h>
# include <d3d12.h>
#endif  /* VKD3D_NO_WIN32_TYPES */

#ifndef VKD3D_NO_VULKAN_H
# include <wine/vulkan.h>
#endif  /* VKD3D_NO_VULKAN_H */

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * \file vkd3d.h
 *
 * This file contains definitions for the vkd3d library.
 *
 * The vkd3d library is a 3D graphics library built on top of
 * Vulkan. It has an API very similar, but not identical, to
 * Direct3D 12.
 *
 * \since 1.0
 */

/** The type of a chained structure. */
enum vkd3d_structure_type
{
    /** The structure is a vkd3d_instance_create_info structure. */
    VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
    /** The structure is a vkd3d_device_create_info structure. */
    VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
    /** The structure is a vkd3d_image_resource_create_info structure. */
    VKD3D_STRUCTURE_TYPE_IMAGE_RESOURCE_CREATE_INFO,

    /**
     * The structure is a vkd3d_optional_instance_extensions_info structure.
     * \since 1.1
     */
    VKD3D_STRUCTURE_TYPE_OPTIONAL_INSTANCE_EXTENSIONS_INFO,

    /**
     * The structure is a vkd3d_optional_device_extensions_info structure.
     * \since 1.2
     */
    VKD3D_STRUCTURE_TYPE_OPTIONAL_DEVICE_EXTENSIONS_INFO,
    /**
     * The structure is a vkd3d_application_info structure.
     * \since 1.2
     */
    VKD3D_STRUCTURE_TYPE_APPLICATION_INFO,

    /**
     * The structure is a vkd3d_host_time_domain_info structure.
     * \since 1.3
     */
    VKD3D_STRUCTURE_TYPE_HOST_TIME_DOMAIN_INFO,

    VKD3D_FORCE_32_BIT_ENUM(VKD3D_STRUCTURE_TYPE),
};

enum vkd3d_api_version
{
    VKD3D_API_VERSION_1_0,
    VKD3D_API_VERSION_1_1,
    VKD3D_API_VERSION_1_2,
    VKD3D_API_VERSION_1_3,
    VKD3D_API_VERSION_1_4,
    VKD3D_API_VERSION_1_5,
    VKD3D_API_VERSION_1_6,
    VKD3D_API_VERSION_1_7,
    VKD3D_API_VERSION_1_8,
    VKD3D_API_VERSION_1_9,
    VKD3D_API_VERSION_1_10,
    VKD3D_API_VERSION_1_11,
    VKD3D_API_VERSION_1_12,
    VKD3D_API_VERSION_1_13,
    VKD3D_API_VERSION_1_14,
    VKD3D_API_VERSION_1_15,
    VKD3D_API_VERSION_1_16,
    VKD3D_API_VERSION_1_17,
    VKD3D_API_VERSION_1_18,
    VKD3D_API_VERSION_1_19,
    VKD3D_API_VERSION_2_0,
    VKD3D_API_VERSION_2_1,
    VKD3D_API_VERSION_2_2,

    VKD3D_FORCE_32_BIT_ENUM(VKD3D_API_VERSION),
};

typedef HRESULT (*PFN_vkd3d_signal_event)(HANDLE event);

typedef void * (*PFN_vkd3d_thread)(void *data);

typedef void * (*PFN_vkd3d_create_thread)(PFN_vkd3d_thread thread_main, void *data);
typedef HRESULT (*PFN_vkd3d_join_thread)(void *thread);

struct vkd3d_instance;

/**
 * A chained structure containing instance creation parameters.
 */
struct vkd3d_instance_create_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /** An pointer to a function to signal events. */
    PFN_vkd3d_signal_event pfn_signal_event;
    /**
     * An optional pointer to a function to create threads. If this is NULL vkd3d will use a
     * function of its choice, depending on the platform. It must be NULL if and only if
     * pfn_join_thread is NULL.
     */
    PFN_vkd3d_create_thread pfn_create_thread;
    /**
     * An optional pointer to a function to join threads. If this is NULL vkd3d will use a
     * function of its choice, depending on the platform. It must be NULL if and only if
     * pfn_create_thread is NULL.
     */
    PFN_vkd3d_join_thread pfn_join_thread;
    /** The size of type WCHAR. It must be 2 or 4 and should normally be set to sizeof(WCHAR). */
    size_t wchar_size;

    /**
     * A pointer to the vkGetInstanceProcAddr Vulkan function, which will be used to load all the
     * other Vulkan functions. If set to NULL, vkd3d will search and use the Vulkan loader.
     */
    PFN_vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr;

    /**
     * A list of Vulkan instance extensions to request. They are intended as required, so instance
     * creation will fail if any of them is not available.
     */
    const char * const *instance_extensions;
    /** The number of elements in the instance_extensions array. */
    uint32_t instance_extension_count;
};

/**
 * A chained structure to specify optional instance extensions.
 *
 * This structure extends vkd3d_instance_create_info.
 *
 * \since 1.1
 */
struct vkd3d_optional_instance_extensions_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_OPTIONAL_INSTANCE_EXTENSIONS_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /**
     * A list of optional Vulkan instance extensions to request. Instance creation does not fail if
     * they are not available.
     */
    const char * const *extensions;
    /** The number of elements in the extensions array. */
    uint32_t extension_count;
};

/**
 * A chained structure to specify application information.
 *
 * This structure extends vkd3d_instance_create_info.
 *
 * \since 1.2
 */
struct vkd3d_application_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_APPLICATION_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /**
     * The application's name, to be passed to the Vulkan implementation. If it is NULL, a name is
     * computed from the process executable filename. If that cannot be done, the empty string is
     * used.
     */
    const char *application_name;
    /** The application's version, to be passed to the Vulkan implementation. */
    uint32_t application_version;

    /**
     * The engine name, to be passed to the Vulkan implementation. If it is NULL, "vkd3d" is used.
     */
    const char *engine_name;
    /**
     * The engine version, to be passed to the Vulkan implementation. If it is 0, the version is
     * computed from the vkd3d library version.
     */
    uint32_t engine_version;

    /**
     * The vkd3d API version to use, to guarantee backward compatibility of the shared library. If
     * this chained structure is not used then VKD3D_API_VERSION_1_0 is used.
     */
    enum vkd3d_api_version api_version;
};

/**
 * A chained structure to specify the host time domain.
 *
 * This structure extends vkd3d_instance_create_info.
 *
 * \since 1.3
 */
struct vkd3d_host_time_domain_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_HOST_TIME_DOMAIN_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /**
     * The number of clock ticks per second, used for GetClockCalibration(). It should normally
     * match the expected result of QueryPerformanceFrequency(). If this chained structure is not
     * used then 10 millions is used, which means that each tick is a tenth of microsecond, or
     * equivalently 100 nanoseconds.
     */
    uint64_t ticks_per_second;
};

/**
 * A chained structure containing device creation parameters.
 */
struct vkd3d_device_create_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /** The minimum feature level to request. Device creation will fail with E_INVALIDARG if the
     * Vulkan device doesn't have the features needed to fulfill the request. */
    D3D_FEATURE_LEVEL minimum_feature_level;

    /**
     * The vkd3d instance to use to create a device. Either this or instance_create_info must be
     * set.
     */
    struct vkd3d_instance *instance;
    /**
     * The parameters used to create an instance, which is then used to create a device. Either
     * this or instance must be set.
     */
    const struct vkd3d_instance_create_info *instance_create_info;

    /**
     * The Vulkan physical device to use. If it is NULL, the first physical device found is used,
     * prioritizing discrete GPUs over integrated GPUs and integrated GPUs over all the others.
     *
     * This parameter can be overridden by setting environment variable VKD3D_VULKAN_DEVICE.
     */
    VkPhysicalDevice vk_physical_device;

    /**
     * A list of Vulkan device extensions to request. They are intended as required, so device
     * creation will fail if any of them is not available.
     */
    const char * const *device_extensions;
    /** The number of elements in the device_extensions array. */
    uint32_t device_extension_count;

    /**
     * An object to be set as the device parent. This is not used by vkd3d except for being
     * returned by vkd3d_get_device_parent.
     */
    IUnknown *parent;
    /**
     * The adapter LUID to be set for the device. This is not used by vkd3d except for being
     * returned by GetAdapterLuid.
     */
    LUID adapter_luid;
};

/**
 * A chained structure to specify optional device extensions.
 *
 * This structure extends vkd3d_device_create_info.
 *
 * \since 1.2
 */
struct vkd3d_optional_device_extensions_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_OPTIONAL_DEVICE_EXTENSIONS_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /**
     * A list of optional Vulkan device extensions to request. Device creation does not fail if
     * they are not available.
     */
    const char * const *extensions;
    /** The number of elements in the extensions array. */
    uint32_t extension_count;
};

/**
 * When specified as a flag of vkd3d_image_resource_create_info, it means that vkd3d will do the
 * initial transition operation on the image from VK_IMAGE_LAYOUT_UNDEFINED to its appropriate
 * Vulkan layout (depending on its D3D12 resource state). If this flag is not specified the caller
 * is responsible for transitioning the Vulkan image to the appropriate layout.
 */
#define VKD3D_RESOURCE_INITIAL_STATE_TRANSITION 0x00000001
/**
 * When specified as a flag of vkd3d_image_resource_create_info, it means that field present_state
 * is honored.
 */
#define VKD3D_RESOURCE_PRESENT_STATE_TRANSITION 0x00000002

/**
 * A chained structure containing the parameters to create a D3D12 resource backed by a Vulkan
 * image.
 */
struct vkd3d_image_resource_create_info
{
    /** Must be set to VKD3D_STRUCTURE_TYPE_IMAGE_RESOURCE_CREATE_INFO. */
    enum vkd3d_structure_type type;
    /** Optional pointer to a structure containing further parameters. */
    const void *next;

    /** The Vulkan image that backs the resource. */
    VkImage vk_image;
    /** The resource description. */
    D3D12_RESOURCE_DESC desc;
    /**
     * A combination of zero or more flags. The valid flags are
     * VKD3D_RESOURCE_INITIAL_STATE_TRANSITION and VKD3D_RESOURCE_PRESENT_STATE_TRANSITION.
     */
    unsigned int flags;
    /**
     * This field specifies how to handle resource state D3D12_RESOURCE_STATE_PRESENT for
     * the resource. Notice that on D3D12 there is no difference between
     * D3D12_RESOURCE_STATE_COMMON and D3D12_RESOURCE_STATE_PRESENT (they have the same value),
     * while on Vulkan two different layouts are used (VK_IMAGE_LAYOUT_GENERAL and
     * VK_IMAGE_LAYOUT_PRESENT_SRC_KHR).
     *
     * * When flag VKD3D_RESOURCE_PRESENT_STATE_TRANSITION is not specified, field
     *   present_state is ignored and resource state D3D12_RESOURCE_STATE_COMMON/_PRESENT is
     *   mapped to VK_IMAGE_LAYOUT_GENERAL; this is useful for non-swapchain resources.
     * * Otherwise, when present_state is D3D12_RESOURCE_STATE_PRESENT/_COMMON, resource state
     *   D3D12_RESOURCE_STATE_COMMON/_PRESENT is mapped to VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
     *   this is useful for swapchain resources that are directly backed by a Vulkan swapchain
     *   image.
     * * Otherwise, resource state D3D12_RESOURCE_STATE_COMMON/_PRESENT is treated as resource
     *   state present_state; this is useful for swapchain resources that backed by a Vulkan
     *   non-swapchain image, which the client will likely consume with a copy or drawing
     *   operation at presentation time.
     */
    D3D12_RESOURCE_STATES present_state;
};

#ifdef LIBVKD3D_SOURCE
# define VKD3D_API VKD3D_EXPORT
#else
# define VKD3D_API VKD3D_IMPORT
#endif

#define VKD3D_MAX_EXECUTE_SIGNALS 8
#define VKD3D_MAX_EXECUTE_WAITS   4
struct vkd3d_queue_fence_signal
{
    ID3D12Fence *fence;
    uint64_t value;
};

#ifndef VKD3D_NO_PROTOTYPES

VKD3D_API HRESULT vkd3d_create_instance(const struct vkd3d_instance_create_info *create_info,
        struct vkd3d_instance **instance);
VKD3D_API ULONG vkd3d_instance_decref(struct vkd3d_instance *instance);
VKD3D_API VkInstance vkd3d_instance_get_vk_instance(struct vkd3d_instance *instance);
VKD3D_API ULONG vkd3d_instance_incref(struct vkd3d_instance *instance);

VKD3D_API HRESULT vkd3d_create_device(const struct vkd3d_device_create_info *create_info,
        REFIID iid, void **device);
VKD3D_API IUnknown *vkd3d_get_device_parent(ID3D12Device *device);
VKD3D_API VkDevice vkd3d_get_vk_device(ID3D12Device *device);
VKD3D_API BOOL vkd3d_latency_swapchain(ID3D12Device *device, VkSwapchainKHR old_chain, VkSwapchainKHR new_chain);
VKD3D_API uint64_t vkd3d_latency_present_id(ID3D12Device *device);
VKD3D_API VkPhysicalDevice vkd3d_get_vk_physical_device(ID3D12Device *device);
VKD3D_API struct vkd3d_instance *vkd3d_instance_from_device(ID3D12Device *device);

VKD3D_API uint32_t vkd3d_get_vk_queue_family_index(ID3D12CommandQueue *queue);

/**
 * Acquire the Vulkan queue backing a command queue.
 *
 * While a queue is acquired by the client, it is locked so that
 * neither the vkd3d library nor other threads can submit work to
 * it. For that reason it should be released as soon as possible with
 * vkd3d_release_vk_queue(). The lock is not reentrant, so the same
 * queue must not be acquired more than once by the same thread.
 * If acquisition fails, the return value is VK_NULL_HANDLE and the
 * queue is left unlocked.
 *
 * Work submitted through the Direct3D 12 API exposed by vkd3d is not
 * always immediately submitted to the Vulkan queue; sometimes it is
 * kept in another internal queue, which might not necessarily be
 * empty at the time vkd3d_acquire_vk_queue() is called. For this
 * reason, work submitted directly to the Vulkan queue might appear to
 * the Vulkan driver as being submitted before other work submitted
 * though the Direct3D 12 API. If this is not desired, it is
 * recommended to synchronize work submission using an ID3D12Fence
 * object:
 *  1. submit work through the Direct3D 12 API;
 *  2. call vkd3d_queue_signal_on_cpu();
 *  3. wait for the fence to be signalled;
 *  4. call vkd3d_acquire_vk_queue(); it is guaranteed that all work submitted
 *     at point 1 has already been submitted to Vulkan (though not necessarily
 *     executed).
 *
 * \since 1.0
 */
VKD3D_API VkQueue vkd3d_acquire_vk_queue(ID3D12CommandQueue *queue);

/**
 * Release the Vulkan queue backing a command queue.
 *
 * This must be paired to an earlier corresponding
 * vkd3d_acquire_vk_queue(). After this function is called, the Vulkan
 * queue returned by vkd3d_acquire_vk_queue() must not be used any
 * more.
 *
 * \since 1.0
 */
VKD3D_API void vkd3d_release_vk_queue(ID3D12CommandQueue *queue);

VKD3D_API HRESULT vkd3d_create_image_resource(ID3D12Device *device,
        const struct vkd3d_image_resource_create_info *create_info, ID3D12Resource **resource);
/* The caller owns the host allocation and keeps its mapping stable until GPU work
 * completes and the resource is released. Size covers the full allocation. */
VKD3D_API HRESULT vkd3d_create_host_buffer(ID3D12Device *device, void *address, uint64_t size,
        ID3D12Resource **resource);
/* A buffer owned by the returned resource. The caller supplies and retains
 * the tile memory and orders each bind before use of the affected bytes. */
struct vkd3d_sparse_buffer
{
    VkBuffer buffer;
    VkMemoryRequirements requirements;
};
VKD3D_API HRESULT vkd3d_create_sparse_buffer(ID3D12Device *device, uint64_t size,
        struct vkd3d_sparse_buffer *sparse, ID3D12Resource **resource);
/* The resource exposes size bytes starting at offset in the sparse buffer.
 * Bind offsets are relative to the sparse buffer, including the prefix. */
VKD3D_API HRESULT vkd3d_create_sparse_buffer_window(ID3D12Device *device, uint64_t size,
        uint64_t offset, struct vkd3d_sparse_buffer *sparse, ID3D12Resource **resource);
/* Query the actual backing of one heap or bound resource. Unknown when
 * there is no distinct local memory pool or no allocation to inspect. */
VKD3D_API D3D12_MEMORY_POOL CDECL vkd3d_get_memory_pool(ID3D12Heap *heap, ID3D12Resource *resource);
/* Internal placement path for callers that own the heap suballocator.
 * Bind the returned buffer before exposing it to any command list. */
VKD3D_API HRESULT vkd3d_prepare_compact_buffer(ID3D12Device *device, const D3D12_RESOURCE_DESC *desc,
        D3D12_RESOURCE_STATES state, D3D12_RESOURCE_ALLOCATION_INFO *info, ID3D12Resource **resource);
VKD3D_API HRESULT vkd3d_bind_compact_buffer(ID3D12Resource *resource, ID3D12Heap *heap,
        uint64_t offset, uint64_t reserved_size);
VKD3D_API BOOL vkd3d_supports_raw_buffer_srv_range(ID3D12Device *device, uint64_t offset, uint64_t size);
/* A null resource queries support for a window size and alignment. */
VKD3D_API BOOL CDECL vkd3d_scarlett_raw_window_srv(ID3D12Device *device, ID3D12Resource *resource,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination);
VKD3D_API BOOL CDECL vkd3d_scarlett_create_ssbo_srv(ID3D12Device *device, ID3D12Resource *resource,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination);
VKD3D_API BOOL CDECL vkd3d_scarlett_create_ssbo_uav(ID3D12Device *device, ID3D12Resource *resource,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination);
VKD3D_API HRESULT CDECL vkd3d_scarlett_create_biased_ssbo_root_signature(ID3D12Device *device,
        const void *bytecode, SIZE_T bytecode_length, REFIID iid, void **out);
VKD3D_API HRESULT CDECL vkd3d_scarlett_create_quad_root_signature(ID3D12RootSignature *base,
        const void *bytecode, SIZE_T bytecode_length, UINT offset, ID3D12RootSignature **out);
VKD3D_API void CDECL vkd3d_scarlett_set_quad_mask(ID3D12GraphicsCommandList *list,
        ID3D12RootSignature *signature, UINT mask);
/* Query the actual backing of a placed buffer at the start of a device-local
 * heap. The caller retains the placed buffer while aliases use that memory. */
VKD3D_API HRESULT vkd3d_get_sparse_buffer_memory(ID3D12Resource *buffer, uint32_t memory_type_bits,
        VkDeviceMemory *memory);
VKD3D_API BOOL vkd3d_queue_supports_sparse_buffers(ID3D12CommandQueue *queue);
/* Queue an ordered batch of non-overlapping sparse binds. The arrays can be
 * reused on return. The caller retains every buffer and backing allocation
 * through the bind and its last GPU use, as for a recorded command list.
 * A submission error after enqueue marks the device removed. */
VKD3D_API HRESULT vkd3d_queue_bind_sparse_buffers(ID3D12CommandQueue *queue, unsigned int count,
        const VkSparseBufferMemoryBindInfo *buffers);
/* Record a dependency from every earlier command and memory write in submission order on the list's queue to
 * every later command: the work before a guest GPU wait may still run when the waiting work is released. */
VKD3D_API HRESULT vkd3d_full_memory_barrier(ID3D12GraphicsCommandList *list);
VKD3D_API HRESULT vkd3d_upload_pre_barrier(ID3D12GraphicsCommandList *list);
VKD3D_API HRESULT vkd3d_wait_memory_barrier(ID3D12GraphicsCommandList *list);
#define VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY 0x20000000u
struct vkd3d_enhanced_image_barrier
{
    ID3D12Resource *resource;
    UINT subresource;
    D3D12_RESOURCE_STATES layout_state_before;
    D3D12_RESOURCE_STATES layout_state_after;
    UINT32 sync_before;
    UINT32 sync_after;
    UINT32 access_before;
    UINT32 access_after;
};
VKD3D_API HRESULT vkd3d_enhanced_barrier(ID3D12GraphicsCommandList *list,
        UINT32 mem_sync_before, UINT32 mem_sync_after,
        UINT32 mem_access_before, UINT32 mem_access_after,
        UINT32 image_count, const struct vkd3d_enhanced_image_barrier *images);
VKD3D_API HRESULT vkd3d_create_async_direct_queue(ID3D12Device *device,
        const D3D12_COMMAND_QUEUE_DESC *desc, REFIID iid, void **queue);
/* Record a batch from separate backing allocations with disjoint destinations. */
VKD3D_API HRESULT vkd3d_copy_buffer_regions(ID3D12GraphicsCommandList *list, ID3D12Resource *dst,
        ID3D12Resource *src, unsigned int count, const VkBufferCopy *regions);
#define VKD3D_TEXTURE_UPLOAD_BATCH_SIZE 64
struct vkd3d_texture_upload_region
{
    ID3D12Resource *dst, *src;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    D3D12_RESOURCE_STATES dst_state;
    unsigned int subresource;
};
/* Copy complete color subresources from an upload buffer. Destinations must
 * have disjoint backing and be grouped by image, then ascending subresource.
 * The caller supplies GetCopyableFootprints layouts and each image's state. */
VKD3D_API HRESULT vkd3d_copy_texture_uploads(ID3D12GraphicsCommandList *list, unsigned int count,
        const struct vkd3d_texture_upload_region *regions);
/* On a direct list, accepts compact source footprints and a destination Y in texels for each region. */
VKD3D_API HRESULT vkd3d_copy_texture_upload_rows(ID3D12GraphicsCommandList *list, unsigned int count,
        const struct vkd3d_texture_upload_region *regions, const unsigned int *destination_rows);
/* Publish a batch of buffer uploads after all of its copies are recorded. */
#define VKD3D_BUFFER_UPLOAD_BATCH_SIZE 128
VKD3D_API HRESULT vkd3d_publish_buffer_uploads(ID3D12GraphicsCommandList *list, unsigned int count,
        ID3D12Resource *const *buffers);
VKD3D_API HRESULT vkd3d_sync_compute_shader_writes(ID3D12GraphicsCommandList *list);
struct vkd3d_raw_buffer_range
{
    ID3D12Resource *resource;
    uint64_t offset, size;
};
/* Two bounded R32_UINT views, source then destination. The source begins with
 * the late-bound destination dword offset and length in dwords. */
VKD3D_API HRESULT vkd3d_dispatch_linear_buffer_upload(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int words, const struct vkd3d_raw_buffer_range *ranges);
/* Root parameters are a block count, source SRV, destination UAV and index SRV.
 * The caller supplies disjoint destination blocks. All views are prepared
 * before any dispatch is recorded so failures can fall back to buffer copies. */
VKD3D_API HRESULT vkd3d_dispatch_buffer_upload(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges);
VKD3D_API HRESULT vkd3d_dispatch_vector_buffer_upload(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges);
/* The index SRV exposes one unsigned two-component texel per block. */
VKD3D_API HRESULT vkd3d_dispatch_vector_buffer_upload_pairs(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges);
struct vkd3d_buffer_zero_range
{
    ID3D12Resource *resource;
    uint64_t offset;
    uint64_t size;
};
/* Zero disjoint buffer ranges and make the writes visible to later commands.
 * If a range ends with a partial dword, zero_source supplies its last bytes. */
VKD3D_API HRESULT vkd3d_zero_buffer_ranges(ID3D12GraphicsCommandList *list, unsigned int count,
        const struct vkd3d_buffer_zero_range *ranges, ID3D12Resource *zero_source, uint64_t source_offset);
#define VKD3D_INDIRECT_ZERO_MAX_RANGES 64
/* Reserve header plus payload in a coherent, allocator-owned upload page.
 * The recorder initializes a private four-byte copy. Before submission the
 * caller can fill the payload and change dst and size to a checked range in
 * the retained destination. Both the header and payload stay immutable until
 * allocator reset, including across command-list replay. */
#define VKD3D_DEFERRED_COPY_HEADER_SIZE 64u
struct vkd3d_deferred_copy_args { uint64_t src, dst, size; };
VKD3D_API HRESULT vkd3d_record_deferred_buffer_copy(ID3D12GraphicsCommandList *list, ID3D12Resource *upload,
        uint64_t offset, unsigned int capacity, ID3D12Resource *dst, uint64_t *dst_address);
/* Scratch holds the copy records followed by one reusable zero range.
 * The caller reserves this upload range until the command list finishes executing. */
VKD3D_API unsigned int vkd3d_indirect_zero_buffer_arguments_size(ID3D12GraphicsCommandList *list,
        unsigned int count);
VKD3D_API HRESULT vkd3d_indirect_zero_buffer_ranges(ID3D12GraphicsCommandList *list, unsigned int count,
        const struct vkd3d_buffer_zero_range *ranges, ID3D12Resource *scratch,
        uint64_t scratch_offset, unsigned int zero_size);

struct vkd3d_buffer_clear_span
{
    unsigned int offset, size;
};

#define VKD3D_VOLATILE_CLEAR_MAX_SPAN (64u * 1024u)
#define VKD3D_VOLATILE_CLEAR_MAX_RANGES 128u

struct vkd3d_volatile_buffer_clear
{
    ID3D12Resource *scratch;
    uint64_t scratch_offset;
    unsigned int count, fallback_groups;
};

/* The caller owns a distinct upload range per recorded clear. Preparation
 * writes that range from a preceding command list on the same queue. Without
 * preparation, the recording dispatches the bound compute pipeline. */
VKD3D_API unsigned int vkd3d_volatile_buffer_clear_scratch_size(ID3D12GraphicsCommandList *list,
        unsigned int count);
VKD3D_API HRESULT vkd3d_record_volatile_buffer_clear(ID3D12GraphicsCommandList *list,
        const struct vkd3d_volatile_buffer_clear *clear);
VKD3D_API HRESULT vkd3d_prepare_volatile_buffer_clear(ID3D12GraphicsCommandList *list,
        const struct vkd3d_volatile_buffer_clear *clear, ID3D12DescriptorHeap *heap, unsigned int index,
        ID3D12Resource *target, const struct vkd3d_buffer_clear_span *spans);
VKD3D_API ULONG vkd3d_resource_decref(ID3D12Resource *resource);
VKD3D_API ULONG vkd3d_resource_incref(ID3D12Resource *resource);
/* Prepare an SRV without a destination. Publish consumes the prepared
 * reference. A zero destination releases it without writing a descriptor. */
VKD3D_API void *vkd3d_prepare_cached_texture_srv(ID3D12Device *device, ID3D12Resource *resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc);
VKD3D_API void vkd3d_publish_texture_srv(ID3D12Device *device, void *view, uintptr_t destination);
struct vkd3d_descriptor_write_batch
{
    ID3D12Device *device;
    struct vkd3d_descriptor_write_batch *previous;
    BOOL pending;
};
/* Coalesce worker notifications from descriptor writes on the calling thread.
 * The caller owns the batch and ends it on the same thread in nesting order.
 * Queue submission can still flush any of these writes before the batch ends. */
VKD3D_API void vkd3d_begin_descriptor_write_batch(ID3D12Device *device, struct vkd3d_descriptor_write_batch *batch);
VKD3D_API void vkd3d_end_descriptor_write_batch(struct vkd3d_descriptor_write_batch *batch);
/* Coalesce Vulkan dirty masks on a private heap during pre-submit conversion.
 * Pass NULL to publish the final mask before the caller can submit this heap. */
VKD3D_API void vkd3d_set_descriptor_group_batch(ID3D12DescriptorHeap *heap);
VKD3D_API void vkd3d_enable_transient_buffer_srv_cache(ID3D12Resource *resource);
VKD3D_API void vkd3d_mark_descriptor_immortal(uintptr_t destination);

VKD3D_API HRESULT vkd3d_serialize_root_signature(const D3D12_ROOT_SIGNATURE_DESC *desc,
        D3D_ROOT_SIGNATURE_VERSION version, ID3DBlob **blob, ID3DBlob **error_blob);
VKD3D_API HRESULT vkd3d_create_root_signature_deserializer(const void *data, SIZE_T data_size,
        REFIID iid, void **deserializer);
/* Internal compute layout with compute-stage constants and no global
 * descriptor heaps. Only root arguments can be used by the shader. */
VKD3D_API HRESULT vkd3d_create_compute_root_signature(ID3D12Device *device,
        const D3D12_ROOT_SIGNATURE_DESC *desc, ID3D12RootSignature **signature);

/* Appends a private graphics set with an array of raw SRVs at binding 0
 * and a raw draw-record buffer at binding 1. The allocator owns each set
 * and its views until it can be reset. Fill slots during recording only.
 * The next successful bind or Close publishes the final view for each slot.
 * Restoring the ordinary graphics signature leaves the token valid. */
VKD3D_API HRESULT vkd3d_create_mesh_batch_root_signature(ID3D12Device *device,
        const D3D12_ROOT_SIGNATURE_DESC *desc, ID3D12RootSignature **signature, UINT *set_index);
VKD3D_API HRESULT vkd3d_bind_mesh_batch(ID3D12GraphicsCommandList *list, UINT64 records_va, UINT64 *batch);
VKD3D_API HRESULT vkd3d_set_mesh_batch_view(ID3D12GraphicsCommandList *list, UINT64 batch, UINT index, UINT64 va);
/* The record packs the view slot in the low bits and its dword offset in the rest. */
VKD3D_API HRESULT vkd3d_add_mesh_batch_view(ID3D12GraphicsCommandList *list, UINT64 batch, UINT64 va, UINT *record);
VKD3D_API UINT vkd3d_get_mesh_batch_draw_limit(ID3D12Device *device);
/* Counted mesh records and bounded raw root SRVs backed by device addresses. */
VKD3D_API HRESULT vkd3d_create_mesh_address_batch_root_signature(ID3D12Device *device,
        const D3D12_ROOT_SIGNATURE_DESC *desc, ID3D12RootSignature **signature, UINT *address_offset);
VKD3D_API HRESULT vkd3d_bind_mesh_address_batch(ID3D12GraphicsCommandList *list, UINT64 records_va, UINT record_size);
VKD3D_API HRESULT vkd3d_get_mesh_batch_address(ID3D12GraphicsCommandList *list, UINT64 va, UINT *record);
VKD3D_API HRESULT vkd3d_get_mesh_batch_ssbo_address(ID3D12GraphicsCommandList *list, UINT64 va, UINT *record);

VKD3D_API VkFormat vkd3d_get_vk_format(DXGI_FORMAT format);

/* 1.1 */
VKD3D_API DXGI_FORMAT vkd3d_get_dxgi_format(VkFormat format);

/* 1.2 */
VKD3D_API HRESULT vkd3d_serialize_versioned_root_signature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
        ID3DBlob **blob, ID3DBlob **error_blob);
VKD3D_API HRESULT vkd3d_create_versioned_root_signature_deserializer(const void *data, SIZE_T data_size,
        REFIID iid, void **deserializer);

/**
 * Set a callback to be called when vkd3d outputs debug logging.
 *
 * If NULL, or if this function has not been called, libvkd3d will print all
 * enabled log output to stderr.
 *
 * Calling this function will also set the log callback for libvkd3d-shader.
 *
 * \param callback Callback function to set.
 *
 * \since 1.4
 */
VKD3D_API void vkd3d_set_log_callback(PFN_vkd3d_log callback);

/**
 * Signal a fence on the CPU once all the currently outstanding queue work is
 * submitted to Vulkan.
 *
 * The fence will be signalled on the CPU (as if ID3D12Fence_Signal() was
 * called) once all the work submitted through the Direct3D 12 API before
 * vkd3d_queue_signal_on_cpu() is called has left the internal queue and has
 * been submitted to the underlying Vulkan queue. Read the documentation for
 * vkd3d_acquire_vk_queue() for more details.
 *
 * \since 1.15
 */
VKD3D_API HRESULT vkd3d_queue_signal_on_cpu(ID3D12CommandQueue *queue,
        ID3D12Fence *fence, uint64_t value);

/* Wine's command submission with GPU timeline signals. Failure leaves the queue unchanged. */
VKD3D_API HRESULT vkd3d_queue_execute_and_signal(ID3D12CommandQueue *queue, unsigned int list_count,
        ID3D12CommandList *const *lists, unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals);
/* Wine's command submission with optional GPU timeline waits and signals in one vkQueueSubmit. */
VKD3D_API HRESULT vkd3d_queue_execute_sync(ID3D12CommandQueue *queue, unsigned int wait_count,
        const struct vkd3d_queue_fence_signal *waits, unsigned int list_count,
        ID3D12CommandList *const *lists, unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals);

/* Private fence notification. S_FALSE means the threshold was already reached.
 * Removing a notification waits for its callback, which must not call back into the fence. */
VKD3D_API HRESULT vkd3d_fence_set_completion_callback(ID3D12Fence *fence, uint64_t value,
        HANDLE data, PFN_vkd3d_signal_event callback, BOOL enable);

/* Wine's DXGI presentation handoff. Both fences are CPU-signaled. */
VKD3D_API HRESULT vkd3d_queue_present_source(ID3D12CommandQueue *queue, ID3D12Resource *source,
        D3D12_RESOURCE_STATES state, ID3D12Fence *ready, ID3D12Fence *submitted,
        uint64_t value, VkImage *image, VkImageLayout *layout);
VKD3D_API VkQueue vkd3d_acquire_vk_queue_after_handoff(ID3D12CommandQueue *queue);

#endif  /* VKD3D_NO_PROTOTYPES */

/*
 * Function pointer typedefs for vkd3d functions.
 */
typedef HRESULT (*PFN_vkd3d_create_instance)(const struct vkd3d_instance_create_info *create_info,
        struct vkd3d_instance **instance);
typedef ULONG (*PFN_vkd3d_instance_decref)(struct vkd3d_instance *instance);
typedef VkInstance (*PFN_vkd3d_instance_get_vk_instance)(struct vkd3d_instance *instance);
typedef ULONG (*PFN_vkd3d_instance_incref)(struct vkd3d_instance *instance);

typedef HRESULT (*PFN_vkd3d_create_device)(const struct vkd3d_device_create_info *create_info,
        REFIID iid, void **device);
typedef IUnknown * (*PFN_vkd3d_get_device_parent)(ID3D12Device *device);
typedef VkDevice (*PFN_vkd3d_get_vk_device)(ID3D12Device *device);
typedef VkPhysicalDevice (*PFN_vkd3d_get_vk_physical_device)(ID3D12Device *device);
typedef struct vkd3d_instance * (*PFN_vkd3d_instance_from_device)(ID3D12Device *device);

typedef uint32_t (*PFN_vkd3d_get_vk_queue_family_index)(ID3D12CommandQueue *queue);
typedef VkQueue (*PFN_vkd3d_acquire_vk_queue)(ID3D12CommandQueue *queue);
typedef void (*PFN_vkd3d_release_vk_queue)(ID3D12CommandQueue *queue);

typedef HRESULT (*PFN_vkd3d_create_image_resource)(ID3D12Device *device,
        const struct vkd3d_image_resource_create_info *create_info, ID3D12Resource **resource);
typedef ULONG (*PFN_vkd3d_resource_decref)(ID3D12Resource *resource);
typedef ULONG (*PFN_vkd3d_resource_incref)(ID3D12Resource *resource);

typedef HRESULT (*PFN_vkd3d_serialize_root_signature)(const D3D12_ROOT_SIGNATURE_DESC *desc,
        D3D_ROOT_SIGNATURE_VERSION version, ID3DBlob **blob, ID3DBlob **error_blob);
typedef HRESULT (*PFN_vkd3d_create_root_signature_deserializer)(const void *data, SIZE_T data_size,
        REFIID iid, void **deserializer);

typedef VkFormat (*PFN_vkd3d_get_vk_format)(DXGI_FORMAT format);

/* 1.1 */
typedef DXGI_FORMAT (*PFN_vkd3d_get_dxgi_format)(VkFormat format);

/* 1.2 */
typedef HRESULT (*PFN_vkd3d_serialize_versioned_root_signature)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
        ID3DBlob **blob, ID3DBlob **error_blob);
typedef HRESULT (*PFN_vkd3d_create_versioned_root_signature_deserializer)(const void *data, SIZE_T data_size,
        REFIID iid, void **deserializer);

/** Type of vkd3d_set_log_callback(). \since 1.4 */
typedef void (*PFN_vkd3d_set_log_callback)(PFN_vkd3d_log callback);

/** Type of vkd3d_queue_signal_on_cpu(). \since 1.15 */
typedef HRESULT (*PFN_vkd3d_queue_signal_on_cpu)(ID3D12CommandQueue *queue,
        ID3D12Fence *fence, uint64_t value);
typedef HRESULT (*PFN_vkd3d_queue_execute_and_signal)(ID3D12CommandQueue *queue, unsigned int list_count,
        ID3D12CommandList *const *lists, unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals);
typedef HRESULT (*PFN_vkd3d_queue_execute_sync)(ID3D12CommandQueue *queue, unsigned int wait_count,
        const struct vkd3d_queue_fence_signal *waits, unsigned int list_count,
        ID3D12CommandList *const *lists, unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals);
typedef HRESULT (*PFN_vkd3d_fence_set_completion_callback)(ID3D12Fence *fence, uint64_t value,
        HANDLE data, PFN_vkd3d_signal_event callback, BOOL enable);
typedef HRESULT (*PFN_vkd3d_queue_present_source)(ID3D12CommandQueue *queue, ID3D12Resource *source,
        D3D12_RESOURCE_STATES state, ID3D12Fence *ready, ID3D12Fence *submitted,
        uint64_t value, VkImage *image, VkImageLayout *layout);

#ifdef __cplusplus
}
#endif  /* __cplusplus */

#endif  /* __VKD3D_H */
