/*
 * Copyright 2016 Józef Kucia for CodeWeavers
 * Copyright 2019 Conor McCarthy for CodeWeavers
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

#include "vkd3d_private.h"
#include "wine/d3d12_private.h"

#define VKD3D_NULL_BUFFER_SIZE 16
#define VKD3D_NULL_VIEW_FORMAT DXGI_FORMAT_R8G8B8A8_UNORM
#define VKD3D_NULL_SRV_BUFFER_SERIAL UINT64_MAX
#define VKD3D_NULL_UAV_BUFFER_SERIAL (UINT64_MAX - 1)

uint64_t object_global_serial_id;

/* A descriptor can outlive the resource whose bytes it described. Retain
 * both the cache identity and the underlying VkBuffer + d3d12_heap backing
 * until the resource and all referencing buffer views/descriptors retire. */
struct vkd3d_buffer_view_owner
{
    unsigned int refcount;
    unsigned int cached_head;
    bool retired;
    VkBuffer vk_buffer;
    struct d3d12_heap *heap;
};

/* A descriptor heap or pending descriptor update batch can hold a VkImageView
 * past ID3D12Resource::Release. Retain the underlying VkImage and d3d12_heap
 * backing until the resource and every VkImageView created on it are destroyed
 * so Vulkan never destroys an image or frees memory behind a live TIC view. */
struct vkd3d_image_view_owner
{
    unsigned int refcount;
    VkImage vk_image;
    struct d3d12_heap *heap;
};

static void d3d12_heap_decref(struct d3d12_heap *heap);
static void d3d12_heap_decref_ready(struct d3d12_heap *heap);
static void d3d12_device_retire_gpu_backing_heap(struct d3d12_device *device,
        VkImage vk_image, VkBuffer vk_buffer, struct d3d12_heap *heap);
static void vkd3d_flush_buffer_view_owner_cache(struct d3d12_device *device, struct vkd3d_buffer_view_owner *owner);

static bool vkd3d_buffer_view_owner_try_incref(struct vkd3d_buffer_view_owner *owner)
{
    unsigned int count;

    if (!owner)
        return false;
    for (count = __atomic_load_n(&owner->refcount, __ATOMIC_RELAXED); count; )
    {
        if (__atomic_compare_exchange_n(&owner->refcount, &count, count + 1,
                true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

static void vkd3d_buffer_view_owner_decref(struct vkd3d_buffer_view_owner *owner, struct d3d12_device *device)
{
    if (vkd3d_atomic_decrement_u32(&owner->refcount))
        return;

    d3d12_device_retire_gpu_backing_heap(device, VK_NULL_HANDLE, owner->vk_buffer, owner->heap);
    vkd3d_free(owner);
}

static void vkd3d_image_view_owner_decref(struct vkd3d_image_view_owner *owner, struct d3d12_device *device)
{
    if (vkd3d_atomic_decrement_u32(&owner->refcount))
        return;

    d3d12_device_retire_gpu_backing_heap(device, owner->vk_image, VK_NULL_HANDLE, owner->heap);
    vkd3d_free(owner);
}

static inline bool is_cpu_accessible_heap(const D3D12_HEAP_PROPERTIES *properties)
{
    if (properties->Type == D3D12_HEAP_TYPE_DEFAULT)
        return false;
    if (properties->Type == D3D12_HEAP_TYPE_CUSTOM)
    {
        return properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE
                || properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    }
    return true;
}

static inline bool is_gpu_upload_heap(const D3D12_HEAP_PROPERTIES *properties)
{
    return properties->Type == D3D12_HEAP_TYPE_CUSTOM
            && properties->MemoryPoolPreference == D3D12_MEMORY_POOL_L1
            && properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
}

static HRESULT vkd3d_select_memory_type(struct d3d12_device *device, uint32_t memory_type_mask,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags, unsigned int *type_index)
{
    const VkPhysicalDeviceMemoryProperties *memory_info = &device->memory_properties;
    VkMemoryPropertyFlags flags[3];
    unsigned int i, j, count = 0;

    /* CUSTOM heap, MEMORY_POOL_L0 without CPU access on a discrete GPU: system memory that only the GPU uses.
     * Pick a memory type outside device-local memory (NVIDIA exposes one usable for optimal images). */
    if (heap_properties->Type == D3D12_HEAP_TYPE_CUSTOM
            && heap_properties->MemoryPoolPreference == D3D12_MEMORY_POOL_L0
            && heap_properties->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE
            && !d3d12_device_is_uma(device, NULL))
    {
        for (i = 0; i < memory_info->memoryTypeCount; ++i)
        {
            if (!(memory_type_mask & (1u << i)))
                continue;
            if (memory_info->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                continue;
            *type_index = i;
            return S_OK;
        }
    }

    switch (heap_properties->Type)
    {
        case D3D12_HEAP_TYPE_DEFAULT:
            flags[count++] = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            break;

        case D3D12_HEAP_TYPE_UPLOAD:
            flags[count++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            break;

        case D3D12_HEAP_TYPE_READBACK:
            flags[count++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                    | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            flags[count++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            break;

        case D3D12_HEAP_TYPE_CUSTOM:
            if (is_gpu_upload_heap(heap_properties) && !d3d12_device_is_uma(device, NULL))
            {
                flags[count++] = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                        | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                break;
            }
            if (heap_properties->MemoryPoolPreference == D3D12_MEMORY_POOL_UNKNOWN
                    || (heap_properties->MemoryPoolPreference == D3D12_MEMORY_POOL_L1
                    && (is_cpu_accessible_heap(heap_properties) || d3d12_device_is_uma(device, NULL))))
            {
                WARN("Invalid memory pool preference.\n");
                return E_INVALIDARG;
            }

            switch (heap_properties->CPUPageProperty)
            {
                case D3D12_CPU_PAGE_PROPERTY_WRITE_BACK:
                    flags[count++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                            | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                    /* Fall through. */
                case D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE:
                    flags[count++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                    /* Fall through. */
                case D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE:
                    flags[count++] = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
                    break;
                case D3D12_CPU_PAGE_PROPERTY_UNKNOWN:
                default:
                    WARN("Invalid CPU page property.\n");
                    return E_INVALIDARG;
            }
            break;

        default:
            WARN("Invalid heap type %#x.\n", heap_properties->Type);
            return E_INVALIDARG;
    }

    for (j = 0; j < count; ++j)
    {
        VkMemoryPropertyFlags preferred_flags = flags[j];

        for (i = 0; i < memory_info->memoryTypeCount; ++i)
        {
            if (!(memory_type_mask & (1u << i)))
                continue;
            if ((memory_info->memoryTypes[i].propertyFlags & preferred_flags) == preferred_flags)
            {
                *type_index = i;
                return S_OK;
            }
        }
    }

    return E_FAIL;
}

static HRESULT vkd3d_allocate_device_memory(struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const VkMemoryRequirements *memory_requirements,
        const VkMemoryDedicatedAllocateInfo *dedicated_allocate_info, bool buffer_address,
        VkDeviceMemory *vk_memory, uint32_t *vk_memory_type)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkMemoryAllocateFlagsInfo flags_info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    VkMemoryAllocateInfo allocate_info;
    VkResult vr;
    HRESULT hr;

    TRACE("Memory requirements: size %#"PRIx64", alignment %#"PRIx64".\n",
            memory_requirements->size, memory_requirements->alignment);

    allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate_info.pNext = dedicated_allocate_info;
    if ((buffer_address = buffer_address && device->vk_info.KHR_buffer_device_address))
    {
        flags_info.pNext = allocate_info.pNext;
        flags_info.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        allocate_info.pNext = &flags_info;
    }
    allocate_info.allocationSize = memory_requirements->size;
    if (FAILED(hr = vkd3d_select_memory_type(device, memory_requirements->memoryTypeBits,
            heap_properties, heap_flags, &allocate_info.memoryTypeIndex)))
    {
        if (hr != E_INVALIDARG)
            FIXME("Failed to find suitable memory type (allowed types %#x).\n", memory_requirements->memoryTypeBits);
        *vk_memory = VK_NULL_HANDLE;
        return hr;
    }

    TRACE("Allocating memory type %u.\n", allocate_info.memoryTypeIndex);

    if (device->memory_properties.memoryTypes[allocate_info.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
    {
        /* Diagnostic: cumulative device-local allocation volume, logged per GiB with the triggering request. */
        static uint64_t total;
        uint64_t before = total;
        total += allocate_info.allocationSize;
        if ((before >> 30) != (total >> 30) || allocate_info.allocationSize >= (256u << 20))
            ERR("VKD3D_VRAM cumulative %"PRIu64" MiB (+%"PRIu64" MiB type %u heap_type %u flags %#x dedicated %u)\n",
                    total >> 20, allocate_info.allocationSize >> 20, allocate_info.memoryTypeIndex,
                    heap_properties ? heap_properties->Type : 0, heap_flags, dedicated_allocate_info != NULL);
    }

    if ((vr = VK_CALL(vkAllocateMemory(device->vk_device, &allocate_info, NULL, vk_memory))) < 0
            && d3d12_device_has_pending_retirements(device))
    {
        d3d12_device_drain_retired_views(device, false);
        vr = VK_CALL(vkAllocateMemory(device->vk_device, &allocate_info, NULL, vk_memory));
    }
    if (vr < 0)
    {
        const VkPhysicalDeviceMemoryProperties *mem_info = &device->memory_properties;
        uint32_t orig_type = allocate_info.memoryTypeIndex;
        VkMemoryPropertyFlags orig_flags = mem_info->memoryTypes[orig_type].propertyFlags;

        /* WDDM-equivalent VRAM spill fallback: if DEVICE_LOCAL allocation fails under VRAM
         * pressure, retry on a compatible non-DEVICE_LOCAL (system RAM) memory type. */
        if ((orig_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !is_gpu_upload_heap(heap_properties))
        {
            VkMemoryPropertyFlags req_flags = orig_flags & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            uint32_t fi;
            for (fi = 0; fi < mem_info->memoryTypeCount; ++fi)
            {
                VkMemoryPropertyFlags f = mem_info->memoryTypes[fi].propertyFlags;
                if (fi == orig_type || !(memory_requirements->memoryTypeBits & (1u << fi)))
                    continue;
                if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) || (f & req_flags) != req_flags)
                    continue;
                allocate_info.memoryTypeIndex = fi;
                vr = VK_CALL(vkAllocateMemory(device->vk_device, &allocate_info, NULL, vk_memory));
                if (vr < 0 && (buffer_address ? flags_info.pNext : allocate_info.pNext))
                {
                    if (buffer_address)
                        flags_info.pNext = NULL;
                    else
                        allocate_info.pNext = NULL;
                    vr = VK_CALL(vkAllocateMemory(device->vk_device, &allocate_info, NULL, vk_memory));
                }
                if (vr >= 0)
                {
                    static bool s_warned_spill = false;
                    if (!s_warned_spill)
                    {
                        s_warned_spill = true;
                        WARN("VRAM full; spilling DEVICE_LOCAL allocations to system memory type %u (size %#"PRIx64").\n",
                                fi, allocate_info.allocationSize);
                    }
                    break;
                }
            }
        }
        if (vr < 0)
        {
            WARN("Failed to allocate device memory (size %#"PRIx64", type %u), vr %d.\n",
                    allocate_info.allocationSize, orig_type, vr);
            *vk_memory = VK_NULL_HANDLE;
            return hresult_from_vk_result(vr);
        }
    }

    if (vk_memory_type)
        *vk_memory_type = allocate_info.memoryTypeIndex;

    return S_OK;
}

HRESULT vkd3d_allocate_buffer_memory(struct d3d12_device *device, VkBuffer vk_buffer,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        VkDeviceMemory *vk_memory, uint32_t *vk_memory_type, VkDeviceSize *vk_memory_size)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkMemoryDedicatedAllocateInfo *dedicated_allocation = NULL;
    VkMemoryDedicatedRequirements dedicated_requirements;
    VkMemoryDedicatedAllocateInfo dedicated_info;
    VkMemoryRequirements2 memory_requirements2;
    VkMemoryRequirements *memory_requirements;
    VkBufferMemoryRequirementsInfo2 info;
    VkResult vr;
    HRESULT hr;

    memory_requirements = &memory_requirements2.memoryRequirements;

    if (device->vk_info.KHR_dedicated_allocation)
    {
        info.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
        info.pNext = NULL;
        info.buffer = vk_buffer;

        dedicated_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        dedicated_requirements.pNext = NULL;

        memory_requirements2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        memory_requirements2.pNext = &dedicated_requirements;

        VK_CALL(vkGetBufferMemoryRequirements2KHR(device->vk_device, &info, &memory_requirements2));

        if (dedicated_requirements.prefersDedicatedAllocation)
        {
            dedicated_allocation = &dedicated_info;

            dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            dedicated_info.pNext = NULL;
            dedicated_info.image = VK_NULL_HANDLE;
            dedicated_info.buffer = vk_buffer;
        }
    }
    else
    {
        VK_CALL(vkGetBufferMemoryRequirements(device->vk_device, vk_buffer, memory_requirements));
    }

    if (FAILED(hr = vkd3d_allocate_device_memory(device, heap_properties, heap_flags,
            memory_requirements, dedicated_allocation, true, vk_memory, vk_memory_type)))
        return hr;

    if ((vr = VK_CALL(vkBindBufferMemory(device->vk_device, vk_buffer, *vk_memory, 0))) < 0)
    {
        WARN("Failed to bind memory, vr %d.\n", vr);
        VK_CALL(vkFreeMemory(device->vk_device, *vk_memory, NULL));
        *vk_memory = VK_NULL_HANDLE;
    }

    if (vk_memory_size)
        *vk_memory_size = memory_requirements->size;

    return hresult_from_vk_result(vr);
}

static HRESULT vkd3d_allocate_image_memory(struct d3d12_device *device, VkImage vk_image,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        VkDeviceMemory *vk_memory, uint32_t *vk_memory_type, VkDeviceSize *vk_memory_size)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkMemoryDedicatedAllocateInfo *dedicated_allocation = NULL;
    VkMemoryDedicatedRequirements dedicated_requirements;
    VkMemoryDedicatedAllocateInfo dedicated_info;
    VkMemoryRequirements2 memory_requirements2;
    VkMemoryRequirements *memory_requirements;
    VkImageMemoryRequirementsInfo2 info;
    VkResult vr;
    HRESULT hr;

    memory_requirements = &memory_requirements2.memoryRequirements;

    if (device->vk_info.KHR_dedicated_allocation)
    {
        info.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
        info.pNext = NULL;
        info.image = vk_image;

        dedicated_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        dedicated_requirements.pNext = NULL;

        memory_requirements2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        memory_requirements2.pNext = &dedicated_requirements;

        VK_CALL(vkGetImageMemoryRequirements2KHR(device->vk_device, &info, &memory_requirements2));

        if (dedicated_requirements.prefersDedicatedAllocation)
        {
            dedicated_allocation = &dedicated_info;

            dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            dedicated_info.pNext = NULL;
            dedicated_info.image = vk_image;
            dedicated_info.buffer = VK_NULL_HANDLE;
        }
    }
    else
    {
        VK_CALL(vkGetImageMemoryRequirements(device->vk_device, vk_image, memory_requirements));
    }

    if (FAILED(hr = vkd3d_allocate_device_memory(device, heap_properties, heap_flags,
            memory_requirements, dedicated_allocation, false, vk_memory, vk_memory_type)))
        return hr;

    if ((vr = VK_CALL(vkBindImageMemory(device->vk_device, vk_image, *vk_memory, 0))) < 0)
    {
        WARN("Failed to bind memory, vr %d.\n", vr);
        VK_CALL(vkFreeMemory(device->vk_device, *vk_memory, NULL));
        *vk_memory = VK_NULL_HANDLE;
        return hresult_from_vk_result(vr);
    }

    if (vk_memory_size)
        *vk_memory_size = memory_requirements->size;

    return S_OK;
}

/* ID3D12Heap */
static inline struct d3d12_heap *impl_from_ID3D12Heap(ID3D12Heap *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_heap, ID3D12Heap_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_heap_QueryInterface(ID3D12Heap *iface,
        REFIID iid, void **object)
{
    TRACE("iface %p, iid %s, object %p.\n", iface, debugstr_guid(iid), object);

    if (IsEqualGUID(iid, &IID_ID3D12Heap)
            || IsEqualGUID(iid, &IID_ID3D12Pageable)
            || IsEqualGUID(iid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(iid, &IID_ID3D12Object)
            || IsEqualGUID(iid, &IID_IUnknown))
    {
        ID3D12Heap_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_heap_AddRef(ID3D12Heap *iface)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&heap->refcount);

    if (refcount == 1)
        vkd3d_atomic_increment_u32(&heap->internal_refcount);

    TRACE("%p increasing refcount to %u.\n", heap, refcount);

    VKD3D_ASSERT(!heap->is_private);

    return refcount;
}

static void d3d12_heap_destroy(struct d3d12_heap *heap, bool fence_ready)
{
    struct d3d12_device *device = heap->device, *release_device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    bool unmap = heap->map_ptr != NULL;
    VkDeviceMemory vk_memory = heap->vk_memory;

    TRACE("Destroying heap %p.\n", heap);

    vkd3d_private_store_destroy(&heap->private_store);
    vkd3d_mutex_destroy(&heap->mutex);

    release_device = heap->is_private ? NULL : device;
    vkd3d_free(heap);

    if (fence_ready)
    {
        if (unmap)
            VK_CALL(vkUnmapMemory(device->vk_device, vk_memory));
        VK_CALL(vkFreeMemory(device->vk_device, vk_memory, NULL));
    }
    else
    {
        d3d12_device_retire_gpu_backing(device, VK_NULL_HANDLE, VK_NULL_HANDLE, vk_memory, unmap);
    }

    if (release_device)
        d3d12_device_release(release_device);
}

static void d3d12_heap_decref(struct d3d12_heap *heap)
{
    if (!vkd3d_atomic_decrement_u32(&heap->internal_refcount))
        d3d12_heap_destroy(heap, false);
}

static void d3d12_heap_decref_ready(struct d3d12_heap *heap)
{
    if (!vkd3d_atomic_decrement_u32(&heap->internal_refcount))
        d3d12_heap_destroy(heap, true);
}

static ULONG STDMETHODCALLTYPE d3d12_heap_Release(ID3D12Heap *iface)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&heap->refcount);

    TRACE("%p decreasing refcount to %u.\n", heap, refcount);

    /* A heap must not be destroyed until all contained resources are destroyed. */
    if (!refcount)
        d3d12_heap_decref(heap);

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_heap_GetPrivateData(ID3D12Heap *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&heap->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_heap_SetPrivateData(ID3D12Heap *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&heap->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_heap_SetPrivateDataInterface(ID3D12Heap *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&heap->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_heap_SetName(ID3D12Heap *iface, const WCHAR *name)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, heap->device->wchar_size));

    return vkd3d_set_vk_object_name(heap->device, (uint64_t)heap->vk_memory,
            VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_MEMORY_EXT, name);
}

static HRESULT STDMETHODCALLTYPE d3d12_heap_GetDevice(ID3D12Heap *iface, REFIID iid, void **device)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(heap->device, iid, device);
}

static D3D12_HEAP_DESC * STDMETHODCALLTYPE d3d12_heap_GetDesc(ID3D12Heap *iface,
        D3D12_HEAP_DESC *desc)
{
    struct d3d12_heap *heap = impl_from_ID3D12Heap(iface);

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = heap->desc;
    return desc;
}

static const struct ID3D12HeapVtbl d3d12_heap_vtbl =
{
    /* IUnknown methods */
    d3d12_heap_QueryInterface,
    d3d12_heap_AddRef,
    d3d12_heap_Release,
    /* ID3D12Object methods */
    d3d12_heap_GetPrivateData,
    d3d12_heap_SetPrivateData,
    d3d12_heap_SetPrivateDataInterface,
    d3d12_heap_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_heap_GetDevice,
    /* ID3D12Heap methods */
    d3d12_heap_GetDesc,
};

struct d3d12_heap *unsafe_impl_from_ID3D12Heap(ID3D12Heap *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == &d3d12_heap_vtbl);
    return impl_from_ID3D12Heap(iface);
}

static HRESULT validate_heap_desc(const D3D12_HEAP_DESC *desc, const struct d3d12_resource *resource)
{
    if (!resource && !desc->SizeInBytes)
    {
        WARN("Invalid size %"PRIu64".\n", desc->SizeInBytes);
        return E_INVALIDARG;
    }

    if (desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
            && desc->Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT)
    {
        WARN("Invalid alignment %"PRIu64".\n", desc->Alignment);
        return E_INVALIDARG;
    }

    if (!resource && desc->Flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY)
    {
        WARN("D3D12_HEAP_FLAG_ALLOW_DISPLAY is only for committed resources.\n");
        return E_INVALIDARG;
    }

    if (is_gpu_upload_heap(&desc->Properties) && (desc->Flags & (D3D12_HEAP_FLAG_SHARED
            | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_ALLOW_DISPLAY)))
    {
        WARN("Unsupported flags %#x for a write-combined L1 heap.\n", desc->Flags);
        return E_INVALIDARG;
    }

    return S_OK;
}

static VkMemoryPropertyFlags d3d12_heap_get_memory_property_flags(const struct d3d12_heap *heap)
{
    return heap->device->memory_properties.memoryTypes[heap->vk_memory_type].propertyFlags;
}

static HRESULT vkd3d_import_host_buffer(struct d3d12_device *device,
        const struct d3d12_resource *resource, struct d3d12_heap *heap)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkMemoryHostPointerPropertiesEXT properties = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkImportMemoryHostPointerInfoEXT import = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryRequirements requirements;
    uint32_t i;
    VkResult vr;

    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    import.pHostPointer = resource->host_allocation;
    if ((vr = VK_CALL(vkGetMemoryHostPointerPropertiesEXT(device->vk_device,
            import.handleType, import.pHostPointer, &properties))) < 0)
        return hresult_from_vk_result(vr);
    VK_CALL(vkGetBufferMemoryRequirements(device->vk_device, resource->u.vk_buffer, &requirements));
    if (requirements.size > resource->desc.Width) return E_INVALIDARG;
    for (i = 0; i < device->memory_properties.memoryTypeCount; ++i)
        if ((requirements.memoryTypeBits & properties.memoryTypeBits & (1u << i))
                && (device->memory_properties.memoryTypes[i].propertyFlags & coherent) == coherent)
            break;
    if (i == device->memory_properties.memoryTypeCount) return DXGI_ERROR_UNSUPPORTED;
    alloc.allocationSize = resource->desc.Width;
    alloc.memoryTypeIndex = i;
    if ((vr = VK_CALL(vkAllocateMemory(device->vk_device, &alloc, NULL, &heap->vk_memory))) < 0)
        return hresult_from_vk_result(vr);
    if ((vr = VK_CALL(vkBindBufferMemory(device->vk_device, resource->u.vk_buffer, heap->vk_memory, 0))) < 0)
    {
        VK_CALL(vkFreeMemory(device->vk_device, heap->vk_memory, NULL));
        return hresult_from_vk_result(vr);
    }
    heap->vk_memory_type = i;
    return S_OK;
}

static HRESULT d3d12_heap_init(struct d3d12_heap *heap,
        struct d3d12_device *device, const D3D12_HEAP_DESC *desc, const struct d3d12_resource *resource)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkMemoryRequirements memory_requirements;
    VkDeviceSize vk_memory_size;
    VkResult vr;
    HRESULT hr;

    heap->ID3D12Heap_iface.lpVtbl = &d3d12_heap_vtbl;
    heap->refcount = 1;
    heap->internal_refcount = 1;

    heap->is_private = !!resource;

    heap->desc = *desc;

    heap->map_ptr = NULL;
    heap->map_count = 0;

    if (!heap->desc.Properties.CreationNodeMask)
        heap->desc.Properties.CreationNodeMask = 1;
    if (!heap->desc.Properties.VisibleNodeMask)
        heap->desc.Properties.VisibleNodeMask = 1;

    debug_ignored_node_mask(heap->desc.Properties.CreationNodeMask);
    debug_ignored_node_mask(heap->desc.Properties.VisibleNodeMask);

    if (!heap->desc.Alignment)
        heap->desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

    if (FAILED(hr = validate_heap_desc(&heap->desc, resource)))
        return hr;

    vkd3d_mutex_init(&heap->mutex);

    if (FAILED(hr = vkd3d_private_store_init(&heap->private_store)))
    {
        vkd3d_mutex_destroy(&heap->mutex);
        return hr;
    }

    if (resource && resource->host_allocation)
    {
        hr = vkd3d_import_host_buffer(device, resource, heap);
        heap->desc.SizeInBytes = resource->desc.Width;
    }
    else if (resource)
    {
        if (d3d12_resource_is_buffer(resource))
        {
            hr = vkd3d_allocate_buffer_memory(device, resource->u.vk_buffer,
                    &heap->desc.Properties, heap->desc.Flags,
                    &heap->vk_memory, &heap->vk_memory_type, &vk_memory_size);
        }
        else
        {
            hr = vkd3d_allocate_image_memory(device, resource->u.vk_image,
                    &heap->desc.Properties, heap->desc.Flags,
                    &heap->vk_memory, &heap->vk_memory_type, &vk_memory_size);
        }

        heap->desc.SizeInBytes = vk_memory_size;
    }
    else
    {
        memory_requirements.size = heap->desc.SizeInBytes;
        memory_requirements.alignment = heap->desc.Alignment;
        memory_requirements.memoryTypeBits = ~(uint32_t)0;

        hr = vkd3d_allocate_device_memory(device, &heap->desc.Properties,
                heap->desc.Flags, &memory_requirements, NULL,
                !(heap->desc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS),
                &heap->vk_memory, &heap->vk_memory_type);
    }
    if (FAILED(hr))
    {
        vkd3d_private_store_destroy(&heap->private_store);
        vkd3d_mutex_destroy(&heap->mutex);
        return hr;
    }

    heap->device = device;
    if (!heap->is_private)
        d3d12_device_add_ref(heap->device);

    if (d3d12_heap_get_memory_property_flags(heap) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
    {
        if ((vr = VK_CALL(vkMapMemory(device->vk_device,
                heap->vk_memory, 0, VK_WHOLE_SIZE, 0, &heap->map_ptr))) < 0)
        {
            heap->map_ptr = NULL;
            ERR("Failed to map memory, vr %d.\n", vr);
            VK_CALL(vkFreeMemory(device->vk_device, heap->vk_memory, NULL));
            vkd3d_private_store_destroy(&heap->private_store);
            vkd3d_mutex_destroy(&heap->mutex);
            if (!heap->is_private) d3d12_device_release(device);
            return hresult_from_vk_result(vr);
        }
    }

    return S_OK;
}

HRESULT d3d12_heap_create(struct d3d12_device *device, const D3D12_HEAP_DESC *desc,
        const struct d3d12_resource *resource, ID3D12ProtectedResourceSession *protected_session,
        struct d3d12_heap **heap)
{
    struct d3d12_heap *object;
    HRESULT hr;

    if (protected_session)
        FIXME("Protected session is not supported.\n");

    if (!(object = vkd3d_malloc(sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = d3d12_heap_init(object, device, desc, resource)))
    {
        vkd3d_free(object);
        return hr;
    }

    TRACE("Created %s %p.\n", object->is_private ? "private heap" : "heap", object);

    *heap = object;

    return S_OK;
}

static VkImageType vk_image_type_from_d3d12_resource_dimension(D3D12_RESOURCE_DIMENSION dimension)
{
    switch (dimension)
    {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            return VK_IMAGE_TYPE_1D;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            return VK_IMAGE_TYPE_2D;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            return VK_IMAGE_TYPE_3D;
        default:
            ERR("Invalid resource dimension %#x.\n", dimension);
            return VK_IMAGE_TYPE_2D;
    }
}

VkSampleCountFlagBits vk_samples_from_sample_count(unsigned int sample_count)
{
    switch (sample_count)
    {
        case 1:
            return VK_SAMPLE_COUNT_1_BIT;
        case 2:
            return VK_SAMPLE_COUNT_2_BIT;
        case 4:
            return VK_SAMPLE_COUNT_4_BIT;
        case 8:
            return VK_SAMPLE_COUNT_8_BIT;
        case 16:
            return VK_SAMPLE_COUNT_16_BIT;
        case 32:
            return VK_SAMPLE_COUNT_32_BIT;
        case 64:
            return VK_SAMPLE_COUNT_64_BIT;
        default:
            return 0;
    }
}

VkSampleCountFlagBits vk_samples_from_dxgi_sample_desc(const DXGI_SAMPLE_DESC *desc)
{
    VkSampleCountFlagBits vk_samples;

    if ((vk_samples = vk_samples_from_sample_count(desc->Count)))
        return vk_samples;

    FIXME("Unhandled sample count %u.\n", desc->Count);
    return VK_SAMPLE_COUNT_1_BIT;
}

static HRESULT vkd3d_create_buffer_ex(struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC1 *desc, bool import_host, VkBufferCreateFlags extra_flags, VkBuffer *vk_buffer)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    const bool sparse_resource = !heap_properties;
    VkBufferCreateInfo buffer_info;
    VkExternalMemoryBufferCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    D3D12_HEAP_TYPE heap_type;
    VkResult vr;

    heap_type = heap_properties ? heap_properties->Type : D3D12_HEAP_TYPE_DEFAULT;

    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.pNext = NULL;
    buffer_info.flags = extra_flags;
    buffer_info.size = desc->Width;

    if (sparse_resource)
    {
        buffer_info.flags |= VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
        if (device->vk_info.sparse_properties.residencyNonResidentStrict)
            buffer_info.flags |= VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    }

    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT
            | VK_BUFFER_USAGE_TRANSFER_DST_BIT
            | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
            | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
            | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
            | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

    if (device->vk_info.KHR_buffer_device_address
            && !import_host && !(buffer_info.flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT))
        buffer_info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (device->vk_info.KHR_ray_query && (buffer_info.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT))
        buffer_info.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR
                | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

    if (device->vk_info.EXT_conditional_rendering)
        buffer_info.usage |= VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;

    if (heap_type == D3D12_HEAP_TYPE_DEFAULT && device->vk_info.EXT_transform_feedback)
    {
        buffer_info.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT
                | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
    }

    /* Scarlett memory is unified: any buffer may be a copy destination or written by shaders (root UAVs into
     * upload memory, GPU copies into CPU-visible placed buffers). Keep every usage on every buffer so such views
     * and copies stay valid (VUID-VkWriteDescriptorSet-descriptorType-08766, VUID-vkCmdCopyBuffer-dstBuffer-00120). */
    buffer_info.usage |= VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT
            | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
            | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    /* Buffers always have properties of D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS. */
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)
    {
        WARN("D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS cannot be set for buffers.\n");
        return E_INVALIDARG;
    }

    if (device->queue_family_count > 1)
    {
        buffer_info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        buffer_info.queueFamilyIndexCount = device->queue_family_count;
        buffer_info.pQueueFamilyIndices = device->queue_family_indices;
    }
    else
    {
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        buffer_info.queueFamilyIndexCount = 0;
        buffer_info.pQueueFamilyIndices = NULL;
    }

    if (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        FIXME("Unsupported resource flags %#x.\n", desc->Flags);

    if (import_host)
    {
        VkPhysicalDeviceExternalBufferInfo info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        VkExternalBufferProperties properties = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        VkExternalMemoryFeatureFlags features;
        info.handleType = external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        info.flags = buffer_info.flags;
        info.usage = buffer_info.usage;
        device->vkd3d_instance->vk_procs.vkGetPhysicalDeviceExternalBufferProperties(
                device->vk_physical_device, &info, &properties);
        features = properties.externalMemoryProperties.externalMemoryFeatures;
        if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                || (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT))
            return DXGI_ERROR_UNSUPPORTED;
        buffer_info.pNext = &external;
    }
    if ((vr = VK_CALL(vkCreateBuffer(device->vk_device, &buffer_info, NULL, vk_buffer))) < 0)
    {
        WARN("Failed to create Vulkan buffer, vr %d.\n", vr);
        *vk_buffer = VK_NULL_HANDLE;
    }

    return hresult_from_vk_result(vr);
}

HRESULT vkd3d_create_buffer(struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC1 *desc, VkBuffer *buffer)
{
    return vkd3d_create_buffer_ex(device, heap_properties, heap_flags, desc, false, 0, buffer);
}

static unsigned int max_miplevel_count(const D3D12_RESOURCE_DESC1 *desc)
{
    unsigned int size = max(desc->Width, desc->Height);
    size = max(size, d3d12_resource_desc_get_depth(desc, 0));
    return vkd3d_log2i(size) + 1;
}

static const struct vkd3d_format_compatibility_list *vkd3d_get_format_compatibility_list(
        const struct d3d12_device *device, DXGI_FORMAT dxgi_format)
{
    unsigned int i;

    for (i = 0; i < device->format_compatibility_list_count; ++i)
    {
        if (device->format_compatibility_lists[i].typeless_format == dxgi_format)
            return &device->format_compatibility_lists[i];
    }

    return NULL;
}

static bool vkd3d_is_linear_tiling_supported(const struct d3d12_device *device, VkImageCreateInfo *image_info)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkImageFormatProperties properties;
    VkResult vr;

    if ((vr = VK_CALL(vkGetPhysicalDeviceImageFormatProperties(device->vk_physical_device, image_info->format,
            image_info->imageType, VK_IMAGE_TILING_LINEAR, image_info->usage, image_info->flags, &properties))) < 0)
    {
        if (vr != VK_ERROR_FORMAT_NOT_SUPPORTED)
            WARN("Failed to get device image format properties, vr %d.\n", vr);

        return false;
    }

    return image_info->extent.depth <= properties.maxExtent.depth
            && image_info->mipLevels <= properties.maxMipLevels
            && image_info->arrayLayers <= properties.maxArrayLayers
            && (image_info->samples & properties.sampleCounts);
}

static bool vkd3d_vk_format_needs_extended_uav_usage(VkFormat vk_format)
{
    switch (vk_format)
    {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        return true;
    default:
        return false;
    }
}

static void vkd3d_append_unique_vk_format(VkFormat *formats, uint32_t *count, uint32_t cap, VkFormat fmt)
{
    uint32_t i;

    if (fmt == VK_FORMAT_UNDEFINED || *count >= cap)
        return;
    for (i = 0; i < *count; ++i)
    {
        if (formats[i] == fmt)
            return;
    }
    formats[(*count)++] = fmt;
}

static HRESULT vkd3d_create_image(struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC1 *desc, struct d3d12_resource *resource, VkImage *vk_image)
{
    static int uav_format_list_enabled = -1;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    const struct vkd3d_format_compatibility_list *compat_list;
    const bool sparse_resource = !heap_properties;
    VkImageFormatListCreateInfoKHR format_list;
    VkFormat uav_formats[VKD3D_MAX_COMPATIBLE_FORMAT_COUNT + 2];
    const struct vkd3d_format *format;
    VkImageCreateInfo image_info;
    uint32_t count;
    VkResult vr;

    if (uav_format_list_enabled == -1)
    {
        const char *e = getenv("VKD3D_UAV_FORMAT_LIST");
        uav_format_list_enabled = !e || strcmp(e, "0");
    }

    if (resource)
    {
        format = resource->format;
    }
    else if (!(format = vkd3d_format_from_d3d12_resource_desc(device, desc, 0)))
    {
        WARN("Invalid DXGI format %#x.\n", desc->Format);
        return E_INVALIDARG;
    }

    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_info.pNext = NULL;
    image_info.flags = 0;
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
    {
        if (uav_format_list_enabled && device->vk_info.KHR_image_format_list
                && !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        {
            DXGI_FORMAT typeless = format->type == VKD3D_FORMAT_TYPE_TYPELESS
                    ? desc->Format : vkd3d_get_typeless_format(desc->Format);
            uint32_t n = 0, i;
            bool ext_usage = false;

            if (typeless && (compat_list = vkd3d_get_format_compatibility_list(device, typeless)))
            {
                for (i = 0; i < compat_list->format_count; ++i)
                    vkd3d_append_unique_vk_format(uav_formats, &n, ARRAY_SIZE(uav_formats), compat_list->vk_formats[i]);
            }
            vkd3d_append_unique_vk_format(uav_formats, &n, ARRAY_SIZE(uav_formats), format->vk_format);
            if (typeless == DXGI_FORMAT_R32_TYPELESS || desc->Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
                vkd3d_append_unique_vk_format(uav_formats, &n, ARRAY_SIZE(uav_formats), VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);
            if (typeless == DXGI_FORMAT_R32G32_TYPELESS && device->vk_info.EXT_shader_image_atomic_int64)
                vkd3d_append_unique_vk_format(uav_formats, &n, ARRAY_SIZE(uav_formats), VK_FORMAT_R64_UINT);
            if (device->vk_info.packed_b5_uav && format->vk_format == VK_FORMAT_A1R5G5B5_UNORM_PACK16)
                vkd3d_append_unique_vk_format(uav_formats, &n, ARRAY_SIZE(uav_formats), VK_FORMAT_R16_UINT);

            for (i = 0; i < n; ++i)
            {
                if (vkd3d_vk_format_needs_extended_uav_usage(uav_formats[i]))
                {
                    ext_usage = true;
                    break;
                }
            }
            if (n > 1)
            {
                image_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                if (ext_usage)
                    image_info.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
                format_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR;
                format_list.pNext = NULL;
                format_list.viewFormatCount = n;
                format_list.pViewFormats = uav_formats;
                image_info.pNext = &format_list;
            }
            else if (ext_usage)
            {
                image_info.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            }
        }
        else
        {
            /* Format compatibility rules are more relaxed for UAVs (including R32_UINT <-> R9G9B9E5_SHAREDEXP). */
            image_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            if (device->vk_info.packed_b5_uav && format->vk_format == VK_FORMAT_A1R5G5B5_UNORM_PACK16)
                image_info.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        }
    }
    else if (!(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && format->type == VKD3D_FORMAT_TYPE_TYPELESS)
    {
        image_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

        if ((compat_list = vkd3d_get_format_compatibility_list(device, desc->Format)))
        {
            format_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR;
            format_list.pNext = NULL;
            format_list.viewFormatCount = compat_list->format_count;
            format_list.pViewFormats = compat_list->vk_formats;

            image_info.pNext = &format_list;
        }
    }
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && desc->Width == desc->Height && desc->DepthOrArraySize >= 6
            && desc->SampleDesc.Count == 1)
        image_info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        image_info.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT_KHR;

    if (sparse_resource)
    {
        image_info.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
        if (device->vk_info.sparse_properties.residencyNonResidentStrict)
            image_info.flags |= VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
    }

    image_info.imageType = vk_image_type_from_d3d12_resource_dimension(desc->Dimension);
    image_info.format = format->vk_format;
    image_info.extent.width = desc->Width;
    image_info.extent.height = desc->Height;

    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        image_info.extent.depth = desc->DepthOrArraySize;
        image_info.arrayLayers = 1;
    }
    else
    {
        image_info.extent.depth = 1;
        image_info.arrayLayers = desc->DepthOrArraySize;
    }

    image_info.mipLevels = min(desc->MipLevels, max_miplevel_count(desc));
    image_info.samples = vk_samples_from_dxgi_sample_desc(&desc->SampleDesc);

    if (sparse_resource)
    {
        if (desc->Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
        {
            WARN("D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE must be used for reserved texture.\n");
            return E_INVALIDARG;
        }

        image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    }
    else if (desc->Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN)
    {
        image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    }
    else if (desc->Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR)
    {
        image_info.tiling = VK_IMAGE_TILING_LINEAR;
    }
    else
    {
        FIXME("Unsupported layout %#x.\n", desc->Layout);
        return E_NOTIMPL;
    }

    image_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        image_info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
            || (image_info.tiling == VK_IMAGE_TILING_OPTIMAL
                && (format->vk_format == VK_FORMAT_D32_SFLOAT
                    || format->vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT)))
        image_info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            && !(format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)))
        image_info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (!(desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
        image_info.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;

    if ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) && device->queue_family_count > 1)
    {
        TRACE("Creating image with VK_SHARING_MODE_CONCURRENT.\n");
        image_info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        image_info.queueFamilyIndexCount = device->queue_family_count;
        image_info.pQueueFamilyIndices = device->queue_family_indices;
    }
    else
    {
        image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        image_info.queueFamilyIndexCount = 0;
        image_info.pQueueFamilyIndices = NULL;
    }

    if (heap_properties && is_cpu_accessible_heap(heap_properties))
    {
        image_info.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

        if (vkd3d_is_linear_tiling_supported(device, &image_info))
        {
            /* Required for ReadFromSubresource(). */
            WARN("Forcing VK_IMAGE_TILING_LINEAR for CPU readable texture.\n");
            image_info.tiling = VK_IMAGE_TILING_LINEAR;
        }
    }
    else
    {
        image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    if (resource && image_info.tiling == VK_IMAGE_TILING_LINEAR)
        resource->flags |= VKD3D_RESOURCE_LINEAR_TILING;

    if (sparse_resource)
    {
        count = 0;
        VK_CALL(vkGetPhysicalDeviceSparseImageFormatProperties(device->vk_physical_device, image_info.format,
                image_info.imageType, image_info.samples, image_info.usage, image_info.tiling, &count, NULL));

        if (!count)
        {
            FIXME("Sparse images are not supported with format %u, type %u, samples %u, usage %#x.\n",
                    image_info.format, image_info.imageType, image_info.samples, image_info.usage);
            return E_INVALIDARG;
        }
    }

    if ((vr = VK_CALL(vkCreateImage(device->vk_device, &image_info, NULL, vk_image))) < 0)
        WARN("Failed to create Vulkan image, vr %d.\n", vr);

    return hresult_from_vk_result(vr);
}

struct vkd3d_image_allocation_cache_entry
{
    uint32_t key[13];
    uint64_t size, alignment;
};

struct vkd3d_image_allocation_cache
{
    struct vkd3d_mutex mutex;
    struct vkd3d_image_allocation_cache_entry entries[1024];
};

void vkd3d_image_allocation_cache_init(struct d3d12_device *device)
{
    struct vkd3d_image_allocation_cache *cache;

    /* maintenance4 guarantees identical alignments for identical image
     * descriptions. The size is fixed by the creation parameters too. */
    if (device->vk_info.KHR_maintenance4 && (cache = vkd3d_calloc(1, sizeof(*cache))))
    {
        vkd3d_mutex_init(&cache->mutex);
        device->image_allocation_cache = cache;
    }
}

void vkd3d_image_allocation_cache_cleanup(struct d3d12_device *device)
{
    struct vkd3d_image_allocation_cache *cache = device->image_allocation_cache;

    if (!cache)
        return;
    vkd3d_mutex_destroy(&cache->mutex);
    vkd3d_free(cache);
}

HRESULT vkd3d_get_image_allocation_info(struct d3d12_device *device,
        const D3D12_RESOURCE_DESC1 *desc, struct vkd3d_resource_allocation_info *allocation_info)
{
    static const D3D12_HEAP_PROPERTIES heap_properties = {D3D12_HEAP_TYPE_DEFAULT};
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_image_allocation_cache *cache = device->image_allocation_cache;
    struct vkd3d_image_allocation_cache_entry *entry = NULL;
    D3D12_RESOURCE_DESC1 validated_desc;
    uint32_t key[ARRAY_SIZE(entry->key)];
    VkMemoryRequirements requirements;
    VkImage vk_image;
    bool tiled;
    HRESULT hr;

    VKD3D_ASSERT(desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
    VKD3D_ASSERT(d3d12_resource_validate_desc(desc, device, 0) == S_OK);

    if (!desc->MipLevels)
    {
        validated_desc = *desc;
        validated_desc.MipLevels = max_miplevel_count(desc);
        desc = &validated_desc;
    }

    tiled = desc->Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    if (cache && !tiled)
    {
        uint32_t hash = 2166136261u;
        unsigned int i;

        /* These fields determine vkd3d_create_image() for this device and
         * the default heap. The caller applies D3D12 placement alignment
         * separately to the returned Vulkan size and alignment. */
        key[0] = (uint32_t)desc->Width;
        key[1] = desc->Width >> 32;
        key[2] = desc->Height;
        key[3] = desc->DepthOrArraySize | (uint32_t)desc->MipLevels << 16;
        key[4] = desc->Dimension;
        key[5] = desc->Format;
        key[6] = desc->SampleDesc.Count;
        key[7] = desc->SampleDesc.Quality;
        key[8] = desc->Layout;
        key[9] = desc->Flags;
        key[10] = desc->SamplerFeedbackMipRegion.Width;
        key[11] = desc->SamplerFeedbackMipRegion.Height;
        key[12] = desc->SamplerFeedbackMipRegion.Depth;
        for (i = 0; i < ARRAY_SIZE(key); ++i)
            hash = (hash ^ key[i]) * 16777619u;
        entry = &cache->entries[(hash ^ (hash >> 16)) % ARRAY_SIZE(cache->entries)];

        vkd3d_mutex_lock(&cache->mutex);
        if (entry->alignment && !memcmp(entry->key, key, sizeof(key)))
        {
            allocation_info->size_in_bytes = entry->size;
            allocation_info->alignment = entry->alignment;
            vkd3d_mutex_unlock(&cache->mutex);
            return S_OK;
        }
        vkd3d_mutex_unlock(&cache->mutex);
    }

    /* XXX: We have to create an image to get its memory requirements. */
    if (SUCCEEDED(hr = vkd3d_create_image(device, tiled ? NULL : &heap_properties, 0, desc, NULL, &vk_image)))
    {
        VK_CALL(vkGetImageMemoryRequirements(device->vk_device, vk_image, &requirements));
        VK_CALL(vkDestroyImage(device->vk_device, vk_image, NULL));

        allocation_info->size_in_bytes = requirements.size;
        allocation_info->alignment = requirements.alignment;
        if (entry)
        {
            vkd3d_mutex_lock(&cache->mutex);
            memcpy(entry->key, key, sizeof(key));
            entry->size = requirements.size;
            entry->alignment = requirements.alignment;
            vkd3d_mutex_unlock(&cache->mutex);
        }
    }

    return hr;
}

static void d3d12_resource_tile_info_cleanup(struct d3d12_resource *resource)
{
    vkd3d_free(resource->tiles.subresources);
}

struct vkd3d_texture_view_cache
{
    struct vkd3d_mutex mutex;
    size_t count, capacity;
    struct
    {
        struct vkd3d_texture_view_desc desc;
        struct vkd3d_view *view;
    } *entries;
};

#define VKD3D_TRANSIENT_SRV_CACHE_STRIPES 64u

struct vkd3d_transient_srv_cache
{
    struct vkd3d_mutex mutex[VKD3D_TRANSIENT_SRV_CACHE_STRIPES];
    struct vkd3d_view *views[262144];
    uint32_t offset_keys[262144];
};

#define VKD3D_RETAINED_VIEW_CACHE_LIMIT 32
#define VKD3D_RETAINED_VIEW_CACHE_MISSES 256
#define VKD3D_RETAINED_VIEW_CACHE_MIN_SIZE (4u << 20)
#define VKD3D_RETAINED_VIEW_CACHE_PROBES 4

struct vkd3d_retained_buffer_views
{
    struct vkd3d_view *views[32768];
    uint32_t offset_keys[32768];
};

static void d3d12_resource_destroy(struct d3d12_resource *resource, struct d3d12_device *device)
{
    if (resource->flags & VKD3D_RESOURCE_EXTERNAL)
        return;

    while (resource->as_views)
    {
        struct vkd3d_as_view *view = resource->as_views;
        resource->as_views = view->next;
        device->vk_procs.vkDestroyAccelerationStructureKHR(device->vk_device, view->handle, NULL);
        vkd3d_free(view);
    }

    if (resource->buffer_view_owner)
        vkd3d_flush_buffer_view_owner_cache(device, resource->buffer_view_owner);

    if (resource->retained_buffer_views)
    {
        struct vkd3d_retained_buffer_views *cache = resource->retained_buffer_views;
        unsigned int i;

        for (i = 0; i < ARRAY_SIZE(cache->views); ++i)
            if (cache->views[i])
                vkd3d_view_decref(cache->views[i], device);
        vkd3d_free(cache);
        __atomic_sub_fetch(&device->retained_buffer_view_caches, 1, __ATOMIC_RELAXED);
    }

    if (resource->texture_view_cache)
    {
        struct vkd3d_texture_view_cache *cache = resource->texture_view_cache;
        size_t i;

        for (i = 0; i < cache->count; ++i)
            vkd3d_view_decref(cache->entries[i].view, device);
        vkd3d_free(cache->entries);
        vkd3d_mutex_destroy(&cache->mutex);
        vkd3d_free(cache);
    }

    if (resource->transient_srv_cache)
    {
        struct vkd3d_transient_srv_cache *cache = resource->transient_srv_cache;
        unsigned int i;

        for (i = 0; i < ARRAY_SIZE(cache->views); ++i)
            if (cache->views[i]) vkd3d_view_decref(cache->views[i], device);
        for (i = 0; i < VKD3D_TRANSIENT_SRV_CACHE_STRIPES; ++i)
            vkd3d_mutex_destroy(&cache->mutex[i]);
        vkd3d_free(cache);
    }

    if (resource->gpu_address)
    {
        if (resource->flags & VKD3D_RESOURCE_NATIVE_GPU_VA)
            vkd3d_gpu_va_allocator_unregister_native(&device->gpu_va_allocator, resource->gpu_address);
        else
            vkd3d_gpu_va_allocator_free(&device->gpu_va_allocator, resource->gpu_address);
    }

    d3d12_resource_tile_info_cleanup(resource);

    if (d3d12_resource_is_buffer(resource))
    {
        if (resource->buffer_view_owner)
            vkd3d_buffer_view_owner_decref(resource->buffer_view_owner, device);
        else
            d3d12_device_retire_gpu_backing_heap(device, VK_NULL_HANDLE, resource->u.vk_buffer, resource->heap);
    }
    else if (resource->image_view_owner)
    {
        vkd3d_image_view_owner_decref(resource->image_view_owner, device);
    }
    else
    {
        d3d12_device_retire_gpu_backing_heap(device, resource->u.vk_image, VK_NULL_HANDLE, resource->heap);
    }
}

static ULONG d3d12_resource_incref(struct d3d12_resource *resource)
{
    unsigned int refcount = vkd3d_atomic_increment_u32(&resource->internal_refcount);

    TRACE("%p increasing refcount to %u.\n", resource, refcount);

    return refcount;
}

static ULONG d3d12_resource_decref(struct d3d12_resource *resource)
{
    unsigned int refcount = vkd3d_atomic_decrement_u32(&resource->internal_refcount);

    TRACE("%p decreasing refcount to %u.\n", resource, refcount);

    if (!refcount)
    {
        vkd3d_private_store_destroy(&resource->private_store);
        d3d12_resource_destroy(resource, resource->device);
        vkd3d_free(resource);
    }

    return refcount;
}

bool d3d12_resource_is_cpu_accessible(const struct d3d12_resource *resource)
{
    return resource->heap && is_cpu_accessible_heap(&resource->heap->desc.Properties);
}

static bool d3d12_resource_validate_box(const struct d3d12_resource *resource,
        unsigned int sub_resource_idx, const D3D12_BOX *box)
{
    unsigned int mip_level = sub_resource_idx % resource->desc.MipLevels;
    const struct vkd3d_format *vkd3d_format;
    uint32_t width_mask, height_mask;
    uint64_t width, height, depth;

    width = d3d12_resource_desc_get_width(&resource->desc, mip_level);
    height = d3d12_resource_desc_get_height(&resource->desc, mip_level);
    depth = d3d12_resource_desc_get_depth(&resource->desc, mip_level);

    vkd3d_format = resource->format;
    VKD3D_ASSERT(vkd3d_format);
    width_mask = vkd3d_format->block_width - 1;
    height_mask = vkd3d_format->block_height - 1;

    return box->left <= width && box->right <= width
            && box->top <= height && box->bottom <= height
            && box->front <= depth && box->back <= depth
            && !(box->left & width_mask)
            && !(box->right & width_mask)
            && !(box->top & height_mask)
            && !(box->bottom & height_mask);
}

static void d3d12_resource_get_level_box(const struct d3d12_resource *resource,
        unsigned int level, D3D12_BOX *box)
{
    box->left = 0;
    box->top = 0;
    box->front = 0;
    box->right = d3d12_resource_desc_get_width(&resource->desc, level);
    box->bottom = d3d12_resource_desc_get_height(&resource->desc, level);
    box->back = d3d12_resource_desc_get_depth(&resource->desc, level);
}

static void compute_image_subresource_size_in_tiles(const VkExtent3D *tile_extent,
        const struct D3D12_RESOURCE_DESC1 *desc, unsigned int miplevel_idx,
        struct vkd3d_tiled_region_extent *size)
{
    unsigned int width, height, depth;

    width = d3d12_resource_desc_get_width(desc, miplevel_idx);
    height = d3d12_resource_desc_get_height(desc, miplevel_idx);
    depth = d3d12_resource_desc_get_depth(desc, miplevel_idx);
    size->width = (width + tile_extent->width - 1) / tile_extent->width;
    size->height = (height + tile_extent->height - 1) / tile_extent->height;
    size->depth = (depth + tile_extent->depth - 1) / tile_extent->depth;
}

void d3d12_resource_get_tiling(struct d3d12_device *device, const struct d3d12_resource *resource,
        UINT *total_tile_count, D3D12_PACKED_MIP_INFO *packed_mip_info, D3D12_TILE_SHAPE *standard_tile_shape,
        UINT *subresource_tiling_count, UINT first_subresource_tiling,
        D3D12_SUBRESOURCE_TILING *subresource_tilings)
{
    unsigned int i, subresource, subresource_count, miplevel_idx, count;
    const struct vkd3d_subresource_tile_info *tile_info;
    const VkExtent3D *tile_extent;

    tile_extent = &resource->tiles.tile_extent;

    if (packed_mip_info)
    {
        packed_mip_info->NumStandardMips = resource->tiles.standard_mip_count;
        packed_mip_info->NumPackedMips = resource->desc.MipLevels - packed_mip_info->NumStandardMips;
        packed_mip_info->NumTilesForPackedMips = !!resource->tiles.packed_mip_tile_count; /* non-zero dummy value */
        packed_mip_info->StartTileIndexInOverallResource = packed_mip_info->NumPackedMips
                ? resource->tiles.subresources[resource->tiles.standard_mip_count].offset : 0;
    }

    if (standard_tile_shape)
    {
        /* D3D12 docs say tile shape is cleared to zero if there is no standard mip, but drivers don't to do this. */
        standard_tile_shape->WidthInTexels = tile_extent->width;
        standard_tile_shape->HeightInTexels = tile_extent->height;
        standard_tile_shape->DepthInTexels = tile_extent->depth;
    }

    if (total_tile_count)
        *total_tile_count = resource->tiles.total_count;

    if (!subresource_tiling_count)
        return;

    subresource_count = resource->tiles.subresource_count;

    count = subresource_count - min(first_subresource_tiling, subresource_count);
    count = min(count, *subresource_tiling_count);

    for (i = 0; i < count; ++i)
    {
        subresource = i + first_subresource_tiling;
        miplevel_idx = subresource % resource->desc.MipLevels;
        if (miplevel_idx >= resource->tiles.standard_mip_count)
        {
            memset(&subresource_tilings[i], 0, sizeof(subresource_tilings[i]));
            subresource_tilings[i].StartTileIndexInOverallResource = D3D12_PACKED_TILE;
            continue;
        }

        tile_info = &resource->tiles.subresources[subresource];
        subresource_tilings[i].StartTileIndexInOverallResource = tile_info->offset;
        subresource_tilings[i].WidthInTiles = tile_info->extent.width;
        subresource_tilings[i].HeightInTiles = tile_info->extent.height;
        subresource_tilings[i].DepthInTiles = tile_info->extent.depth;
    }
    *subresource_tiling_count = i;
}

static bool d3d12_resource_init_tiles(struct d3d12_resource *resource, struct d3d12_device *device)
{
    unsigned int i, start_idx, subresource_count, tile_count, miplevel_idx;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkSparseImageMemoryRequirements *sparse_requirements_array;
    VkSparseImageMemoryRequirements sparse_requirements = {0};
    struct vkd3d_subresource_tile_info *tile_info;
    VkMemoryRequirements requirements;
    const VkExtent3D *tile_extent;
    uint32_t requirement_count;

    subresource_count = d3d12_resource_desc_get_sub_resource_count(&resource->desc);

    if (!(resource->tiles.subresources = vkd3d_calloc(subresource_count, sizeof(*resource->tiles.subresources))))
    {
        ERR("Failed to allocate subresource info array.\n");
        return false;
    }

    if (d3d12_resource_is_buffer(resource))
    {
        VKD3D_ASSERT(subresource_count == 1);

        VK_CALL(vkGetBufferMemoryRequirements(device->vk_device, resource->u.vk_buffer, &requirements));
        if (requirements.alignment > D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES)
            FIXME("Vulkan device tile size is greater than the standard D3D12 tile size.\n");

        tile_info = &resource->tiles.subresources[0];
        tile_info->offset = 0;
        tile_info->extent.width = align(resource->desc.Width, D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES)
                / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        tile_info->extent.height = 1;
        tile_info->extent.depth = 1;
        tile_info->count = tile_info->extent.width;

        resource->tiles.tile_extent.width = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        resource->tiles.tile_extent.height = 1;
        resource->tiles.tile_extent.depth = 1;
        resource->tiles.total_count = tile_info->extent.width;
        resource->tiles.subresource_count = 1;
        resource->tiles.standard_mip_count = 1;
        resource->tiles.packed_mip_tile_count = 0;
    }
    else
    {
        VK_CALL(vkGetImageMemoryRequirements(device->vk_device, resource->u.vk_image, &requirements));
        if (requirements.alignment > D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES)
            FIXME("Vulkan device tile size is greater than the standard D3D12 tile size.\n");

        requirement_count = 0;
        VK_CALL(vkGetImageSparseMemoryRequirements(device->vk_device, resource->u.vk_image, &requirement_count, NULL));
        if (!(sparse_requirements_array = vkd3d_calloc(requirement_count, sizeof(*sparse_requirements_array))))
        {
            ERR("Failed to allocate sparse requirements array.\n");
            return false;
        }
        VK_CALL(vkGetImageSparseMemoryRequirements(device->vk_device, resource->u.vk_image,
                &requirement_count, sparse_requirements_array));

        for (i = 0; i < requirement_count; ++i)
        {
            if (sparse_requirements_array[i].formatProperties.aspectMask & resource->format->vk_aspect_mask)
            {
                if (sparse_requirements.formatProperties.aspectMask)
                {
                    WARN("Ignoring properties for aspect mask %#x.\n",
                            sparse_requirements_array[i].formatProperties.aspectMask);
                }
                else
                {
                    sparse_requirements = sparse_requirements_array[i];
                }
            }
        }
        vkd3d_free(sparse_requirements_array);
        if (!sparse_requirements.formatProperties.aspectMask)
        {
            WARN("Failed to get sparse requirements.\n");
            return false;
        }

        resource->tiles.tile_extent = sparse_requirements.formatProperties.imageGranularity;
        resource->tiles.subresource_count = subresource_count;
        resource->tiles.standard_mip_count = sparse_requirements.imageMipTailSize
                ? sparse_requirements.imageMipTailFirstLod : resource->desc.MipLevels;
        resource->tiles.packed_mip_tile_count = (resource->tiles.standard_mip_count < resource->desc.MipLevels)
                ? sparse_requirements.imageMipTailSize / requirements.alignment : 0;

        for (i = 0, start_idx = 0; i < subresource_count; ++i)
        {
            miplevel_idx = i % resource->desc.MipLevels;

            tile_extent = &sparse_requirements.formatProperties.imageGranularity;
            tile_info = &resource->tiles.subresources[i];
            compute_image_subresource_size_in_tiles(tile_extent, &resource->desc, miplevel_idx, &tile_info->extent);
            tile_info->offset = start_idx;
            tile_info->count = 0;

            if (miplevel_idx < resource->tiles.standard_mip_count)
            {
                tile_count = tile_info->extent.width * tile_info->extent.height * tile_info->extent.depth;
                start_idx += tile_count;
                tile_info->count = tile_count;
            }
            else if (miplevel_idx == resource->tiles.standard_mip_count)
            {
                tile_info->count = 1; /* Non-zero dummy value */
                start_idx += 1;
            }
        }
        resource->tiles.total_count = start_idx;
    }

    return true;
}

/* ID3D12Resource */
static HRESULT STDMETHODCALLTYPE d3d12_resource_QueryInterface(ID3D12Resource2 *iface,
        REFIID riid, void **object)
{
    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D12Resource2)
            || IsEqualGUID(riid, &IID_ID3D12Resource1)
            || IsEqualGUID(riid, &IID_ID3D12Resource)
            || IsEqualGUID(riid, &IID_ID3D12Pageable)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        ID3D12Resource2_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_resource_AddRef(ID3D12Resource2 *iface)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&resource->refcount);

    TRACE("%p increasing refcount to %u.\n", resource, refcount);

    if (refcount == 1)
    {
        struct d3d12_device *device = resource->device;

        d3d12_device_add_ref(device);
        d3d12_resource_incref(resource);
    }

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d12_resource_Release(ID3D12Resource2 *iface)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&resource->refcount);

    TRACE("%p decreasing refcount to %u.\n", resource, refcount);

    if (!refcount)
    {
        struct d3d12_device *device = resource->device;

        d3d12_resource_decref(resource);

        d3d12_device_release(device);
    }

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_GetPrivateData(ID3D12Resource2 *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&resource->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_SetPrivateData(ID3D12Resource2 *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&resource->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_SetPrivateDataInterface(ID3D12Resource2 *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&resource->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_SetName(ID3D12Resource2 *iface, const WCHAR *name)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    HRESULT hr;

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, resource->device->wchar_size));

    if (resource->flags & VKD3D_RESOURCE_DEDICATED_HEAP)
    {
        if (FAILED(hr = d3d12_heap_SetName(&resource->heap->ID3D12Heap_iface, name)))
            return hr;
    }

    if (d3d12_resource_is_buffer(resource))
        return vkd3d_set_vk_object_name(resource->device, (uint64_t)resource->u.vk_buffer,
                VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT, name);
    else
        return vkd3d_set_vk_object_name(resource->device, (uint64_t)resource->u.vk_image,
                VK_DEBUG_REPORT_OBJECT_TYPE_IMAGE_EXT, name);
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_GetDevice(ID3D12Resource2 *iface, REFIID iid, void **device)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(resource->device, iid, device);
}

static void *d3d12_resource_get_map_ptr(struct d3d12_resource *resource)
{
    VKD3D_ASSERT(resource->heap->map_ptr);
    return (uint8_t *)resource->heap->map_ptr + resource->heap_offset;
}

static void d3d12_resource_get_vk_range(struct d3d12_resource *resource,
        uint64_t offset, uint64_t size, VkMappedMemoryRange *vk_range)
{
    vk_range->sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    vk_range->pNext = NULL;
    vk_range->memory = resource->heap->vk_memory;
    vk_range->offset = resource->heap_offset + offset;
    vk_range->size = size;
}

static void d3d12_resource_invalidate(struct d3d12_resource *resource, uint64_t offset, uint64_t size)
{
    const struct vkd3d_vk_device_procs *vk_procs = &resource->device->vk_procs;
    VkMappedMemoryRange vk_range;
    VkResult vr;

    if (d3d12_heap_get_memory_property_flags(resource->heap) & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
        return;

    d3d12_resource_get_vk_range(resource, offset, size, &vk_range);
    if ((vr = VK_CALL(vkInvalidateMappedMemoryRanges(resource->device->vk_device, 1, &vk_range))) < 0)
        ERR("Failed to invalidate memory, vr %d.\n", vr);
}

static void d3d12_resource_flush(struct d3d12_resource *resource, uint64_t offset, uint64_t size)
{
    const struct vkd3d_vk_device_procs *vk_procs = &resource->device->vk_procs;
    VkMappedMemoryRange vk_range;
    VkResult vr;

    if (d3d12_heap_get_memory_property_flags(resource->heap) & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
        return;

    d3d12_resource_get_vk_range(resource, offset, size, &vk_range);
    if ((vr = VK_CALL(vkFlushMappedMemoryRanges(resource->device->vk_device, 1, &vk_range))) < 0)
        ERR("Failed to flush memory, vr %d.\n", vr);
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_Map(ID3D12Resource2 *iface, UINT sub_resource,
        const D3D12_RANGE *read_range, void **data)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    unsigned int sub_resource_count;

    TRACE("iface %p, sub_resource %u, read_range %p, data %p.\n",
            iface, sub_resource, read_range, data);

    if (!d3d12_resource_is_cpu_accessible(resource))
    {
        WARN("Resource is not CPU accessible.\n");
        return E_INVALIDARG;
    }

    sub_resource_count = d3d12_resource_desc_get_sub_resource_count(&resource->desc);
    if (sub_resource >= sub_resource_count)
    {
        WARN("Sub-resource index %u is out of range (%u sub-resources).\n", sub_resource, sub_resource_count);
        return E_INVALIDARG;
    }

    if (d3d12_resource_is_texture(resource))
    {
        /* Textures seem to be mappable only on UMA adapters. */
        FIXME("Not implemented for textures.\n");
        return E_INVALIDARG;
    }

    if (!resource->heap)
    {
        FIXME("Not implemented for this resource type.\n");
        return E_NOTIMPL;
    }

    if (data)
    {
        *data = d3d12_resource_get_map_ptr(resource);
        TRACE("Returning pointer %p.\n", *data);
    }

    if (!read_range)
        d3d12_resource_invalidate(resource, 0, resource->desc.Width);
    else if (read_range->End > read_range->Begin)
        d3d12_resource_invalidate(resource, read_range->Begin, read_range->End - read_range->Begin);

    return S_OK;
}

static void STDMETHODCALLTYPE d3d12_resource_Unmap(ID3D12Resource2 *iface, UINT sub_resource,
        const D3D12_RANGE *written_range)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    unsigned int sub_resource_count;

    TRACE("iface %p, sub_resource %u, written_range %p.\n",
            iface, sub_resource, written_range);

    sub_resource_count = d3d12_resource_desc_get_sub_resource_count(&resource->desc);
    if (sub_resource >= sub_resource_count)
    {
        WARN("Sub-resource index %u is out of range (%u sub-resources).\n", sub_resource, sub_resource_count);
        return;
    }

    if (!written_range)
        d3d12_resource_flush(resource, 0, resource->desc.Width);
    else if (written_range->End > written_range->Begin)
        d3d12_resource_flush(resource, written_range->Begin, written_range->End - written_range->Begin);
}

static D3D12_RESOURCE_DESC * STDMETHODCALLTYPE d3d12_resource_GetDesc(ID3D12Resource2 *iface,
        D3D12_RESOURCE_DESC *resource_desc)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p, resource_desc %p.\n", iface, resource_desc);

    memcpy(resource_desc, &resource->desc, sizeof(*resource_desc));
    return resource_desc;
}

static D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE d3d12_resource_GetGPUVirtualAddress(ID3D12Resource2 *iface)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p.\n", iface);

    return resource->gpu_address;
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_WriteToSubresource(ID3D12Resource2 *iface,
        UINT dst_sub_resource, const D3D12_BOX *dst_box, const void *src_data,
        UINT src_row_pitch, UINT src_slice_pitch)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    const struct vkd3d_vk_device_procs *vk_procs;
    VkImageSubresource vk_sub_resource;
    const struct vkd3d_format *format;
    VkSubresourceLayout vk_layout;
    uint64_t dst_offset, dst_size;
    struct d3d12_device *device;
    uint8_t *dst_data;
    D3D12_BOX box;

    TRACE("iface %p, src_data %p, src_row_pitch %u, src_slice_pitch %u, "
            "dst_sub_resource %u, dst_box %s.\n",
            iface, src_data, src_row_pitch, src_slice_pitch, dst_sub_resource, debug_d3d12_box(dst_box));

    if (d3d12_resource_is_buffer(resource))
    {
        WARN("Buffers are not supported.\n");
        return E_INVALIDARG;
    }

    device = resource->device;
    vk_procs = &device->vk_procs;

    format = resource->format;
    if (format->vk_aspect_mask != VK_IMAGE_ASPECT_COLOR_BIT)
    {
        FIXME("Not supported for format %#x.\n", format->dxgi_format);
        return E_NOTIMPL;
    }

    vk_sub_resource.arrayLayer = dst_sub_resource / resource->desc.MipLevels;
    vk_sub_resource.mipLevel = dst_sub_resource % resource->desc.MipLevels;
    vk_sub_resource.aspectMask = format->vk_aspect_mask;

    if (!dst_box)
    {
        d3d12_resource_get_level_box(resource, vk_sub_resource.mipLevel, &box);
        dst_box = &box;
    }
    else if (!d3d12_resource_validate_box(resource, dst_sub_resource, dst_box))
    {
        WARN("Invalid box %s.\n", debug_d3d12_box(dst_box));
        return E_INVALIDARG;
    }

    if (d3d12_box_is_empty(dst_box))
    {
        WARN("Empty box %s.\n", debug_d3d12_box(dst_box));
        return S_OK;
    }

    if (!d3d12_resource_is_cpu_accessible(resource))
    {
        FIXME_ONCE("Not implemented for this resource type.\n");
        return E_NOTIMPL;
    }
    if (!(resource->flags & VKD3D_RESOURCE_LINEAR_TILING))
    {
        FIXME_ONCE("Not implemented for image tiling other than VK_IMAGE_TILING_LINEAR.\n");
        return E_NOTIMPL;
    }

    VK_CALL(vkGetImageSubresourceLayout(device->vk_device, resource->u.vk_image, &vk_sub_resource, &vk_layout));
    TRACE("Offset %#"PRIx64", size %#"PRIx64", row pitch %#"PRIx64", depth pitch %#"PRIx64".\n",
            vk_layout.offset, vk_layout.size, vk_layout.rowPitch, vk_layout.depthPitch);

    dst_data = d3d12_resource_get_map_ptr(resource);
    dst_offset = vk_layout.offset + vkd3d_format_get_data_offset(format, vk_layout.rowPitch,
            vk_layout.depthPitch, dst_box->left, dst_box->top, dst_box->front);
    dst_size = vk_layout.offset + vkd3d_format_get_data_offset(format, vk_layout.rowPitch,
            vk_layout.depthPitch, dst_box->right, dst_box->bottom - 1, dst_box->back - 1) - dst_offset;

    vkd3d_format_copy_data(format, src_data, src_row_pitch, src_slice_pitch,
            dst_data + dst_offset, vk_layout.rowPitch, vk_layout.depthPitch, dst_box->right - dst_box->left,
            dst_box->bottom - dst_box->top, dst_box->back - dst_box->front);

    d3d12_resource_flush(resource, dst_offset, dst_size);

    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_ReadFromSubresource(ID3D12Resource2 *iface,
        void *dst_data, UINT dst_row_pitch, UINT dst_slice_pitch,
        UINT src_sub_resource, const D3D12_BOX *src_box)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    const struct vkd3d_vk_device_procs *vk_procs;
    VkImageSubresource vk_sub_resource;
    const struct vkd3d_format *format;
    VkSubresourceLayout vk_layout;
    uint64_t src_offset, src_size;
    struct d3d12_device *device;
    uint8_t *src_data;
    D3D12_BOX box;

    TRACE("iface %p, dst_data %p, dst_row_pitch %u, dst_slice_pitch %u, "
            "src_sub_resource %u, src_box %s.\n",
            iface, dst_data, dst_row_pitch, dst_slice_pitch, src_sub_resource, debug_d3d12_box(src_box));

    if (d3d12_resource_is_buffer(resource))
    {
        WARN("Buffers are not supported.\n");
        return E_INVALIDARG;
    }

    device = resource->device;
    vk_procs = &device->vk_procs;

    format = resource->format;
    if (format->vk_aspect_mask != VK_IMAGE_ASPECT_COLOR_BIT)
    {
        FIXME("Not supported for format %#x.\n", format->dxgi_format);
        return E_NOTIMPL;
    }

    vk_sub_resource.arrayLayer = src_sub_resource / resource->desc.MipLevels;
    vk_sub_resource.mipLevel = src_sub_resource % resource->desc.MipLevels;
    vk_sub_resource.aspectMask = format->vk_aspect_mask;

    if (!src_box)
    {
        d3d12_resource_get_level_box(resource, vk_sub_resource.mipLevel, &box);
        src_box = &box;
    }
    else if (!d3d12_resource_validate_box(resource, src_sub_resource, src_box))
    {
        WARN("Invalid box %s.\n", debug_d3d12_box(src_box));
        return E_INVALIDARG;
    }

    if (d3d12_box_is_empty(src_box))
    {
        WARN("Empty box %s.\n", debug_d3d12_box(src_box));
        return S_OK;
    }

    if (!d3d12_resource_is_cpu_accessible(resource))
    {
        FIXME_ONCE("Not implemented for this resource type.\n");
        return E_NOTIMPL;
    }
    if (!(resource->flags & VKD3D_RESOURCE_LINEAR_TILING))
    {
        FIXME_ONCE("Not implemented for image tiling other than VK_IMAGE_TILING_LINEAR.\n");
        return E_NOTIMPL;
    }

    VK_CALL(vkGetImageSubresourceLayout(device->vk_device, resource->u.vk_image, &vk_sub_resource, &vk_layout));
    TRACE("Offset %#"PRIx64", size %#"PRIx64", row pitch %#"PRIx64", depth pitch %#"PRIx64".\n",
            vk_layout.offset, vk_layout.size, vk_layout.rowPitch, vk_layout.depthPitch);

    src_data = d3d12_resource_get_map_ptr(resource);
    src_offset = vk_layout.offset + vkd3d_format_get_data_offset(format, vk_layout.rowPitch,
            vk_layout.depthPitch, src_box->left, src_box->top, src_box->front);
    src_size = vk_layout.offset + vkd3d_format_get_data_offset(format, vk_layout.rowPitch,
            vk_layout.depthPitch, src_box->right, src_box->bottom - 1, src_box->back - 1) - src_offset;

    d3d12_resource_invalidate(resource, src_offset, src_size);

    vkd3d_format_copy_data(format, src_data + src_offset, vk_layout.rowPitch, vk_layout.depthPitch,
            dst_data, dst_row_pitch, dst_slice_pitch, src_box->right - src_box->left,
            src_box->bottom - src_box->top, src_box->back - src_box->front);

    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_GetHeapProperties(ID3D12Resource2 *iface,
        D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS *flags)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);
    struct d3d12_heap *heap;

    TRACE("iface %p, heap_properties %p, flags %p.\n",
            iface, heap_properties, flags);

    if (resource->flags & VKD3D_RESOURCE_EXTERNAL)
    {
        if (heap_properties)
        {
            memset(heap_properties, 0, sizeof(*heap_properties));
            heap_properties->Type = D3D12_HEAP_TYPE_DEFAULT;
            heap_properties->CreationNodeMask = 1;
            heap_properties->VisibleNodeMask = 1;
        }
        if (flags)
            *flags = D3D12_HEAP_FLAG_NONE;
        return S_OK;
    }

    if (!(heap = resource->heap))
    {
        WARN("Cannot get heap properties for reserved resources.\n");
        return E_INVALIDARG;
    }

    if (heap_properties)
        *heap_properties = heap->desc.Properties;
    if (flags)
        *flags = heap->desc.Flags;

    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_resource_GetProtectedResourceSession(ID3D12Resource2 *iface,
        REFIID iid, void **session)
{
    FIXME("iface %p, iid %s, session %p stub!\n", iface, debugstr_guid(iid), session);

    return DXGI_ERROR_NOT_FOUND;
}

static D3D12_RESOURCE_DESC1 * STDMETHODCALLTYPE d3d12_resource_GetDesc1(ID3D12Resource2 *iface,
        D3D12_RESOURCE_DESC1 *resource_desc)
{
    struct d3d12_resource *resource = impl_from_ID3D12Resource2(iface);

    TRACE("iface %p, resource_desc %p.\n", iface, resource_desc);

    *resource_desc = resource->desc;
    return resource_desc;
}

static const struct ID3D12Resource2Vtbl d3d12_resource_vtbl =
{
    /* IUnknown methods */
    d3d12_resource_QueryInterface,
    d3d12_resource_AddRef,
    d3d12_resource_Release,
    /* ID3D12Object methods */
    d3d12_resource_GetPrivateData,
    d3d12_resource_SetPrivateData,
    d3d12_resource_SetPrivateDataInterface,
    d3d12_resource_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_resource_GetDevice,
    /* ID3D12Resource methods */
    d3d12_resource_Map,
    d3d12_resource_Unmap,
    d3d12_resource_GetDesc,
    d3d12_resource_GetGPUVirtualAddress,
    d3d12_resource_WriteToSubresource,
    d3d12_resource_ReadFromSubresource,
    d3d12_resource_GetHeapProperties,
    /* ID3D12Resource1 methods */
    d3d12_resource_GetProtectedResourceSession,
    /* ID3D12Resource2 methods */
    d3d12_resource_GetDesc1,
};

struct d3d12_resource *unsafe_impl_from_ID3D12Resource(ID3D12Resource *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == (ID3D12ResourceVtbl *)&d3d12_resource_vtbl);
    return impl_from_ID3D12Resource(iface);
}

static void d3d12_validate_resource_flags(D3D12_RESOURCE_FLAGS flags)
{
    unsigned int unknown_flags = flags & ~(D3D12_RESOURCE_FLAG_NONE
            | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
            | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
            | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
            | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE
            | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER
            | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);

    if (unknown_flags)
        FIXME("Unknown resource flags %#x.\n", unknown_flags);
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER)
        FIXME("Ignoring D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER.\n");
}

static bool d3d12_resource_validate_texture_format(const D3D12_RESOURCE_DESC1 *desc,
        const struct vkd3d_format *format)
{
    if (desc->Format == DXGI_FORMAT_UNKNOWN)
    {
        WARN("DXGI_FORMAT_UNKNOWN is invalid for textures.\n");
        return false;
    }

    if (!vkd3d_format_is_compressed(format))
        return true;

    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && format->block_height > 1)
    {
        WARN("1D texture with a format block height > 1.\n");
        return false;
    }

    return true;
}

static bool d3d12_resource_validate_texture_alignment(const D3D12_RESOURCE_DESC1 *desc,
        const struct vkd3d_format *format)
{
    uint64_t estimated_size;

    if (!desc->Alignment)
        return true;

    if (desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
            && desc->Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT
            && (desc->SampleDesc.Count == 1 || desc->Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT))
    {
        WARN("Invalid resource alignment %#"PRIx64".\n", desc->Alignment);
        return false;
    }

    if (desc->Alignment < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
    {
        /* Windows uses the slice size to determine small alignment eligibility. DepthOrArraySize is ignored. */
        estimated_size = desc->Width * desc->Height * format->byte_count * format->block_byte_count
                / (format->block_width * format->block_height);
        if (estimated_size > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        {
            WARN("Invalid resource alignment %#"PRIx64" (required %#x).\n",
                    desc->Alignment, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
            return false;
        }
    }

    /* The size check for MSAA textures with D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT is probably
     * not important. The 4MB requirement is no longer universal and Vulkan has no such requirement. */

    return true;
}

HRESULT d3d12_resource_validate_desc(const D3D12_RESOURCE_DESC1 *desc, struct d3d12_device *device, uint32_t flags)
{
    const D3D12_MIP_REGION *mip_region = &desc->SamplerFeedbackMipRegion;
    const struct vkd3d_format *format;

    switch (desc->Dimension)
    {
        case D3D12_RESOURCE_DIMENSION_BUFFER:
            if (desc->MipLevels != 1)
            {
                WARN("Invalid miplevel count %u for buffer.\n", desc->MipLevels);
                return E_INVALIDARG;
            }

            if (desc->Format != DXGI_FORMAT_UNKNOWN || desc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                    || desc->Height != 1 || desc->DepthOrArraySize != 1
                    || desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality != 0
                    || (desc->Alignment != 0 && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT))
            {
                WARN("Invalid parameters for a buffer resource.\n");
                return E_INVALIDARG;
            }
            break;

        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            if (desc->Height != 1)
            {
                WARN("1D texture with a height of %u.\n", desc->Height);
                return E_INVALIDARG;
            }
            /* Fall through. */
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            if (!desc->SampleDesc.Count)
            {
                WARN("Invalid sample count 0.\n");
                return E_INVALIDARG;
            }
            if (desc->SampleDesc.Count > 1
                    && !(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
            {
                WARN("Sample count %u invalid without ALLOW_RENDER_TARGET or ALLOW_DEPTH_STENCIL.\n",
                        desc->SampleDesc.Count);
                return E_INVALIDARG;
            }

            if (!(format = vkd3d_get_format(device, desc->Format,
                    desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL || flags & VKD3D_VALIDATE_FORCE_ALLOW_DS)))
            {
                WARN("Invalid format %#x.\n", desc->Format);
                return E_INVALIDARG;
            }

            if (desc->Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
            {
                if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && !device->vk_info.sparse_residency_3d)
                {
                    WARN("The device does not support tiled 3D images.\n");
                    return E_INVALIDARG;
                }
                if (format->plane_count > 1)
                {
                    WARN("Invalid format %#x. D3D12 does not support multiplanar formats for tiled resources.\n",
                            format->dxgi_format);
                    return E_INVALIDARG;
                }
            }

            if (!d3d12_resource_validate_texture_format(desc, format)
                    || !d3d12_resource_validate_texture_alignment(desc, format))
                return E_INVALIDARG;
            break;

        default:
            WARN("Invalid resource dimension %#x.\n", desc->Dimension);
            return E_INVALIDARG;
    }

    d3d12_validate_resource_flags(desc->Flags);

    if (mip_region->Width && mip_region->Height && mip_region->Depth)
    {
        FIXME("Unhandled sampler feedback mip region size (%u, %u, %u).\n", mip_region->Width, mip_region->Height,
                mip_region->Depth);
    }

    return S_OK;
}

static bool d3d12_resource_validate_heap_properties(const struct d3d12_resource *resource,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_RESOURCE_STATES initial_state)
{
    bool upload = heap_properties->Type == D3D12_HEAP_TYPE_UPLOAD || is_gpu_upload_heap(heap_properties);

    if (upload || heap_properties->Type == D3D12_HEAP_TYPE_READBACK)
    {
        if (d3d12_resource_is_texture(resource))
        {
            WARN("Textures cannot be created on upload/readback heaps.\n");
            return false;
        }

        if (resource->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        {
            WARN("Render target and unordered access buffers cannot be created on upload/readback heaps.\n");
            return false;
        }
    }

    if (upload && initial_state != D3D12_RESOURCE_STATE_GENERIC_READ)
    {
        WARN("Upload buffers must start in D3D12_RESOURCE_STATE_GENERIC_READ.\n");
        return false;
    }
    if (heap_properties->Type == D3D12_HEAP_TYPE_READBACK && initial_state != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        WARN("For D3D12_HEAP_TYPE_READBACK the state must be D3D12_RESOURCE_STATE_COPY_DEST.\n");
        return false;
    }

    return true;
}

static HRESULT d3d12_resource_init(struct d3d12_resource *resource, struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, VkBufferCreateFlags buffer_flags)
{
    D3D12_RESOURCE_DESC1 buffer_desc;
    HRESULT hr;

    resource->ID3D12Resource2_iface.lpVtbl = &d3d12_resource_vtbl;
    resource->refcount = 1;
    resource->internal_refcount = 1;

    resource->desc = *desc;

    if (!heap_properties && !device->vk_info.sparse_binding)
    {
        WARN("The device does not support tiled images.\n");
        return E_INVALIDARG;
    }

    if (heap_properties && !d3d12_resource_validate_heap_properties(resource, heap_properties, initial_state))
        return E_INVALIDARG;

    /* AS state is valid only at creation. It cannot participate in transitions. */
    if (!is_valid_resource_state(initial_state) && !(device->vk_info.KHR_ray_query
            && initial_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
            && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER))
    {
        WARN("Invalid initial resource state %#x.\n", initial_state);
        return E_INVALIDARG;
    }
    if (initial_state == D3D12_RESOURCE_STATE_RENDER_TARGET && !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
    {
        WARN("Invalid initial resource state %#x for non-render-target.\n", initial_state);
        return E_INVALIDARG;
    }

    if (optimized_clear_value && d3d12_resource_is_buffer(resource))
    {
        WARN("Optimized clear value must be NULL for buffers.\n");
        return E_INVALIDARG;
    }

    if (optimized_clear_value)
        WARN("Ignoring optimized clear value.\n");

    resource->gpu_address = 0;
    resource->flags = 0;

    if (FAILED(hr = d3d12_resource_validate_desc(&resource->desc, device, 0)))
        return hr;

    resource->format = vkd3d_format_from_d3d12_resource_desc(device, desc, 0);

    switch (desc->Dimension)
    {
        case D3D12_RESOURCE_DIMENSION_BUFFER:
            buffer_desc = resource->desc;
            if (buffer_flags & VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT)
                buffer_desc.Width = align(resource->buffer_offset + desc->Width,
                        D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
            if (FAILED(hr = vkd3d_create_buffer_ex(device, heap_properties, heap_flags,
                    &buffer_desc, !!resource->host_allocation, buffer_flags, &resource->u.vk_buffer)))
                return hr;
            if (!(resource->gpu_address = vkd3d_gpu_va_allocator_allocate(&device->gpu_va_allocator,
                    desc->Alignment ? desc->Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                    desc->Width, resource)))
            {
                ERR("Failed to allocate GPU VA.\n");
                d3d12_resource_destroy(resource, device);
                return E_OUTOFMEMORY;
            }
            break;

        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            if (!resource->desc.MipLevels)
                resource->desc.MipLevels = max_miplevel_count(desc);
            resource->flags |= VKD3D_RESOURCE_INITIAL_STATE_TRANSITION;
            if (FAILED(hr = vkd3d_create_image(device, heap_properties, heap_flags,
                    &resource->desc, resource, &resource->u.vk_image)))
                return hr;
            break;

        default:
            WARN("Invalid resource dimension %#x.\n", resource->desc.Dimension);
            return E_INVALIDARG;
    }

    resource->map_count = 0;

    resource->initial_state = initial_state;

    resource->heap = NULL;
    resource->heap_offset = 0;

    memset(&resource->tiles, 0, sizeof(resource->tiles));

    if (FAILED(hr = vkd3d_private_store_init(&resource->private_store)))
    {
        d3d12_resource_destroy(resource, device);
        return hr;
    }

    d3d12_device_add_ref(resource->device = device);

    return S_OK;
}

static HRESULT d3d12_resource_create(struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, void *host_allocation,
        VkBufferCreateFlags buffer_flags, uint64_t buffer_offset, struct d3d12_resource **resource)
{
    struct d3d12_resource *object;
    HRESULT hr;

    if (!(object = vkd3d_calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    object->host_allocation = host_allocation;
    object->buffer_offset = buffer_offset;
    if (FAILED(hr = d3d12_resource_init(object, device, heap_properties, heap_flags,
            desc, initial_state, optimized_clear_value, buffer_flags)))
    {
        vkd3d_free(object);
        return hr;
    }

    *resource = object;

    return hr;
}

static HRESULT vkd3d_allocate_resource_memory(
        struct d3d12_device *device, struct d3d12_resource *resource,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags)
{
    D3D12_HEAP_DESC heap_desc;
    HRESULT hr;

    heap_desc.SizeInBytes = 0;
    heap_desc.Properties = *heap_properties;
    heap_desc.Alignment = 0;
    heap_desc.Flags = heap_flags;
    if (SUCCEEDED(hr = d3d12_heap_create(device, &heap_desc, resource, NULL, &resource->heap)))
    {
        resource->flags |= VKD3D_RESOURCE_DEDICATED_HEAP;
        if (device->vk_info.EXT_device_address_binding_report)
            vkd3d_annotate_binding(device->vkd3d_instance, resource, resource->heap->desc.SizeInBytes);
    }
    return hr;
}

HRESULT d3d12_committed_resource_create(struct d3d12_device *device,
        const D3D12_HEAP_PROPERTIES *heap_properties, D3D12_HEAP_FLAGS heap_flags,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, ID3D12ProtectedResourceSession *protected_session,
        struct d3d12_resource **resource)
{
    struct d3d12_resource *object;
    HRESULT hr;

    if (!heap_properties)
    {
        WARN("Heap properties are NULL.\n");
        return E_INVALIDARG;
    }

    if (protected_session)
        FIXME("Protected session is not supported.\n");

    if (FAILED(hr = d3d12_resource_create(device, heap_properties, heap_flags,
            desc, initial_state, optimized_clear_value, NULL, 0, 0, &object)))
        return hr;

    if (FAILED(hr = vkd3d_allocate_resource_memory(device, object, heap_properties, heap_flags)))
    {
        d3d12_resource_Release(&object->ID3D12Resource2_iface);
        return hr;
    }

    if ((device->cuda_interop_mode != VKD3D_CUDA_INTEROP_OFF || (device->vk_info.KHR_ray_query
            && initial_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) && device->vk_info.KHR_buffer_device_address
            && d3d12_resource_is_buffer(object) && !object->host_allocation
            && !(object->flags & (VKD3D_RESOURCE_EXTERNAL | VKD3D_RESOURCE_SPARSE_BUFFER)))
    {
        VkDeviceAddress native_va = vkd3d_get_bound_buffer_address_ext(device, object);
        if (native_va && vkd3d_gpu_va_allocator_register_native(&device->gpu_va_allocator,
                native_va, object->desc.Width, object))
        {
            if (object->gpu_address)
                vkd3d_gpu_va_allocator_free(&device->gpu_va_allocator, object->gpu_address);
            object->gpu_address = native_va;
            object->flags |= VKD3D_RESOURCE_NATIVE_GPU_VA;
        }
    }

    TRACE("Created committed resource %p.\n", object);

    *resource = object;

    return S_OK;
}

struct vkd3d_prepared_buffer
{
    struct d3d12_resource resource;
    VkMemoryRequirements requirements;
};

static HRESULT vkd3d_bind_heap_memory(struct d3d12_device *device,
        struct d3d12_resource *resource, struct d3d12_heap *heap, uint64_t heap_offset, uint64_t reserved_size)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkDevice vk_device = device->vk_device;
    VkMemoryRequirements requirements;
    VkResult vr;

    if (resource->flags & VKD3D_RESOURCE_COMPACT_BUFFER)
        requirements = CONTAINING_RECORD(resource, struct vkd3d_prepared_buffer, resource)->requirements;
    else if (d3d12_resource_is_buffer(resource))
    {
        VK_CALL(vkGetBufferMemoryRequirements(vk_device, resource->u.vk_buffer, &requirements));
    }
    else
    {
        VK_CALL(vkGetImageMemoryRequirements(vk_device, resource->u.vk_image, &requirements));
        /* Padding in d3d12_device_GetResourceAllocationInfo() leaves room to align the offset. */
        heap_offset = align(heap_offset, requirements.alignment);
    }

    if (reserved_size && requirements.size > reserved_size) return E_INVALIDARG;
    if (heap_offset > heap->desc.SizeInBytes || requirements.size > heap->desc.SizeInBytes - heap_offset)
    {
        WARN("Heap too small for the resource (offset %"PRIu64", resource size %"PRIu64", heap size %"PRIu64".\n",
                heap_offset, requirements.size, heap->desc.SizeInBytes);
        return E_INVALIDARG;
    }

    if (heap_offset % requirements.alignment)
    {
        FIXME("Invalid heap offset %#"PRIx64" (alignment %#"PRIx64").\n",
                heap_offset, requirements.alignment);
        goto allocate_memory;
    }

    if (!(requirements.memoryTypeBits & (1u << heap->vk_memory_type)))
    {
        FIXME("Memory type %u cannot be bound to resource %p (allowed types %#x).\n",
                heap->vk_memory_type, resource, requirements.memoryTypeBits);
        goto allocate_memory;
    }

    /* Synchronisation is not required for binding, but vkMapMemory() may be called
     * from another thread and it requires exclusive access. */
    vkd3d_mutex_lock(&heap->mutex);

    if (d3d12_resource_is_buffer(resource))
        vr = VK_CALL(vkBindBufferMemory(vk_device, resource->u.vk_buffer, heap->vk_memory, heap_offset));
    else
        vr = VK_CALL(vkBindImageMemory(vk_device, resource->u.vk_image, heap->vk_memory, heap_offset));

    vkd3d_mutex_unlock(&heap->mutex);

    if (vr == VK_SUCCESS)
    {
        resource->heap = heap;
        resource->heap_offset = heap_offset;
        resource->heap_size = requirements.size;
        vkd3d_atomic_increment_u32(&heap->internal_refcount);
        if (device->vk_info.EXT_device_address_binding_report)
            vkd3d_annotate_binding(device->vkd3d_instance, resource, requirements.size);
    }
    else
    {
        WARN("Failed to bind memory, vr %d.\n", vr);
    }

    return hresult_from_vk_result(vr);

allocate_memory:
    if (reserved_size) return DXGI_ERROR_UNSUPPORTED;
    FIXME("Allocating device memory.\n");
    return vkd3d_allocate_resource_memory(device, resource, &heap->desc.Properties, heap->desc.Flags);
}

HRESULT d3d12_placed_resource_create(struct d3d12_device *device, struct d3d12_heap *heap, uint64_t heap_offset,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, struct d3d12_resource **resource)
{
    struct d3d12_resource *object;
    HRESULT hr;

    if (FAILED(hr = d3d12_resource_create(device, &heap->desc.Properties, heap->desc.Flags,
            desc, initial_state, optimized_clear_value, NULL, 0, 0, &object)))
        return hr;

    if (FAILED(hr = vkd3d_bind_heap_memory(device, object, heap, heap_offset, 0)))
    {
        d3d12_resource_Release(&object->ID3D12Resource2_iface);
        return hr;
    }

    TRACE("Created placed resource %p.\n", object);

    *resource = object;

    return S_OK;
}

D3D12_MEMORY_POOL CDECL vkd3d_get_memory_pool(ID3D12Heap *heap_iface, ID3D12Resource *resource_iface)
{
    const struct d3d12_heap *heap;

    if (heap_iface)
    {
        if (resource_iface || heap_iface->lpVtbl != &d3d12_heap_vtbl)
            return D3D12_MEMORY_POOL_UNKNOWN;
        heap = impl_from_ID3D12Heap(heap_iface);
    }
    else
    {
        if (!resource_iface || resource_iface->lpVtbl != (const ID3D12ResourceVtbl *)&d3d12_resource_vtbl)
            return D3D12_MEMORY_POOL_UNKNOWN;
        heap = impl_from_ID3D12Resource(resource_iface)->heap;
    }

    /* A DEFAULT allocation can fall back to a non-local memory type.
     * GetDesc and GetHeapProperties must still report the requested heap. */
    if (!heap || !heap->vk_memory || d3d12_device_is_uma(heap->device, NULL))
        return D3D12_MEMORY_POOL_UNKNOWN;
    return d3d12_heap_get_memory_property_flags(heap) & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
            ? D3D12_MEMORY_POOL_L1 : D3D12_MEMORY_POOL_L0;
}

HRESULT vkd3d_prepare_compact_buffer(ID3D12Device *iface, const D3D12_RESOURCE_DESC *desc,
        D3D12_RESOURCE_STATES state, D3D12_RESOURCE_ALLOCATION_INFO *info, ID3D12Resource **out)
{
    static const D3D12_HEAP_PROPERTIES heap_properties = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    VkBufferMemoryRequirementsInfo2 query = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
    const struct vkd3d_vk_device_procs *vk_procs;
    D3D12_RESOURCE_DESC1 desc1;
    struct vkd3d_prepared_buffer *buffer;
    struct d3d12_device *device;
    HRESULT hr;

    if (!out || !info) return E_INVALIDARG;
    *out = NULL;
    if (!iface || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return E_INVALIDARG;
    device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    if (!device->vk_info.KHR_dedicated_allocation) return DXGI_ERROR_UNSUPPORTED;

    d3d12_resource_desc1_from_desc(&desc1, desc);
    if (!(buffer = vkd3d_calloc(1, sizeof(*buffer)))) return E_OUTOFMEMORY;
    if (FAILED(hr = d3d12_resource_init(&buffer->resource, device, &heap_properties,
            D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, &desc1, state, NULL, 0)))
    {
        vkd3d_free(buffer);
        return hr;
    }

    vk_procs = &device->vk_procs;
    query.buffer = buffer->resource.u.vk_buffer;
    VK_CALL(vkGetBufferMemoryRequirements2KHR(device->vk_device, &query, &requirements));
    if (dedicated.requiresDedicatedAllocation)
    {
        d3d12_resource_Release(&buffer->resource.ID3D12Resource2_iface);
        return DXGI_ERROR_UNSUPPORTED;
    }

    buffer->requirements = requirements.memoryRequirements;
    info->SizeInBytes = buffer->requirements.size;
    info->Alignment = buffer->requirements.alignment;
    buffer->resource.flags |= VKD3D_RESOURCE_COMPACT_BUFFER;
    *out = (ID3D12Resource *)&buffer->resource.ID3D12Resource2_iface;
    return S_OK;
}

HRESULT vkd3d_bind_compact_buffer(ID3D12Resource *iface, ID3D12Heap *heap_iface,
        uint64_t offset, uint64_t reserved_size)
{
    struct d3d12_resource *resource;
    struct d3d12_heap *heap;

    if (!iface || iface->lpVtbl != (const ID3D12ResourceVtbl *)&d3d12_resource_vtbl
            || !heap_iface || heap_iface->lpVtbl != &d3d12_heap_vtbl || !reserved_size)
        return E_INVALIDARG;
    resource = impl_from_ID3D12Resource(iface);
    heap = impl_from_ID3D12Heap(heap_iface);
    if (!(resource->flags & VKD3D_RESOURCE_COMPACT_BUFFER) || resource->heap
            || resource->device != heap->device || heap->is_private
            || heap->desc.Properties.Type != D3D12_HEAP_TYPE_DEFAULT
            || (heap->desc.Flags & D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS) != D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS)
        return E_INVALIDARG;
    return vkd3d_bind_heap_memory(resource->device, resource, heap, offset, reserved_size);
}

HRESULT d3d12_reserved_resource_create(struct d3d12_device *device,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES initial_state,
        const D3D12_CLEAR_VALUE *optimized_clear_value, struct d3d12_resource **resource)
{
    struct d3d12_resource *object;
    HRESULT hr;

    if (FAILED(hr = d3d12_resource_create(device, NULL, 0,
            desc, initial_state, optimized_clear_value, NULL, 0, 0, &object)))
        return hr;

    if (!d3d12_resource_init_tiles(object, device))
    {
        d3d12_resource_Release(&object->ID3D12Resource2_iface);
        return E_OUTOFMEMORY;
    }

    TRACE("Created reserved resource %p.\n", object);

    *resource = object;

    return S_OK;
}

HRESULT vkd3d_create_host_buffer(ID3D12Device *iface, void *address, uint64_t size, ID3D12Resource **out)
{
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &host};
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0, 1, 1};
    D3D12_RESOURCE_DESC1 desc = {0};
    struct d3d12_resource *resource;
    struct d3d12_device *device;
    HRESULT hr;

    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!iface || !address || !size) return E_INVALIDARG;
    device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    if (!device->vk_info.EXT_external_memory_host || !device->vk_procs.vkGetMemoryHostPointerPropertiesEXT
            || !device->vkd3d_instance->vk_procs.vkGetPhysicalDeviceExternalBufferProperties
            || !device->vkd3d_instance->vk_procs.vkGetPhysicalDeviceProperties2KHR)
        return DXGI_ERROR_UNSUPPORTED;
    device->vkd3d_instance->vk_procs.vkGetPhysicalDeviceProperties2KHR(device->vk_physical_device, &properties);
    if (!host.minImportedHostPointerAlignment || size % host.minImportedHostPointerAlignment
            || (uintptr_t)address % host.minImportedHostPointerAlignment) return E_INVALIDARG;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(hr = d3d12_resource_create(device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, NULL, address, 0, 0, &resource)))
        return hr;
    if (FAILED(hr = vkd3d_allocate_resource_memory(device, resource, &heap, D3D12_HEAP_FLAG_NONE)))
    {
        d3d12_resource_Release(&resource->ID3D12Resource2_iface);
        return hr;
    }
    *out = (ID3D12Resource *)&resource->ID3D12Resource2_iface;
    return S_OK;
}

HRESULT vkd3d_create_image_resource(ID3D12Device *device,
        const struct vkd3d_image_resource_create_info *create_info, ID3D12Resource **resource)
{
    struct d3d12_device *d3d12_device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)device);
    struct d3d12_resource *object;
    HRESULT hr;

    TRACE("device %p, create_info %p, resource %p.\n", device, create_info, resource);

    if (!create_info || !resource)
        return E_INVALIDARG;
    if (create_info->type != VKD3D_STRUCTURE_TYPE_IMAGE_RESOURCE_CREATE_INFO)
    {
        WARN("Invalid structure type %#x.\n", create_info->type);
        return E_INVALIDARG;
    }
    if (create_info->next)
        WARN("Unhandled next %p.\n", create_info->next);

    if (!(object = vkd3d_malloc(sizeof(*object))))
        return E_OUTOFMEMORY;

    memset(object, 0, sizeof(*object));

    object->ID3D12Resource2_iface.lpVtbl = &d3d12_resource_vtbl;
    object->refcount = 1;
    object->internal_refcount = 1;
    d3d12_resource_desc1_from_desc(&object->desc, &create_info->desc);
    object->format = vkd3d_format_from_d3d12_resource_desc(d3d12_device, &object->desc, 0);
    object->u.vk_image = create_info->vk_image;
    object->flags = VKD3D_RESOURCE_EXTERNAL;
    object->flags |= create_info->flags & VKD3D_RESOURCE_PUBLIC_FLAGS;
    object->initial_state = D3D12_RESOURCE_STATE_COMMON;
    if (create_info->flags & VKD3D_RESOURCE_PRESENT_STATE_TRANSITION)
        object->present_state = create_info->present_state;
    else
        object->present_state = D3D12_RESOURCE_STATE_COMMON;

    if (FAILED(hr = vkd3d_private_store_init(&object->private_store)))
    {
        vkd3d_free(object);
        return hr;
    }

    d3d12_device_add_ref(object->device = d3d12_device);

    TRACE("Created resource %p.\n", object);

    *resource = (ID3D12Resource *)&object->ID3D12Resource2_iface;

    return S_OK;
}

HRESULT vkd3d_create_sparse_buffer(ID3D12Device *iface, uint64_t size,
        struct vkd3d_sparse_buffer *sparse, ID3D12Resource **out)
{
    if (size % D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES)
    {
        if (out && sparse)
        {
            *out = NULL;
            memset(sparse, 0, sizeof(*sparse));
        }
        return E_INVALIDARG;
    }
    return vkd3d_create_sparse_buffer_window(iface, size, 0, sparse, out);
}

HRESULT vkd3d_create_sparse_buffer_window(ID3D12Device *iface, uint64_t size, uint64_t offset,
        struct vkd3d_sparse_buffer *sparse, ID3D12Resource **out)
{
    const VkBufferCreateFlags flags = VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT | VK_BUFFER_CREATE_SPARSE_ALIASED_BIT;
    const uint64_t tile_size = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    const struct vkd3d_vk_device_procs *vk_procs;
    const VkPhysicalDeviceLimits *limits;
    D3D12_RESOURCE_DESC1 desc = {0};
    VkMemoryRequirements requirements;
    struct d3d12_resource *resource;
    struct d3d12_device *device;
    HRESULT hr;

    if (!out || !sparse) return E_INVALIDARG;
    *out = NULL;
    memset(sparse, 0, sizeof(*sparse));
    if (!iface || !size || offset >= tile_size || size > UINT64_MAX - offset - (tile_size - 1))
        return E_INVALIDARG;

    device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    vk_procs = &device->vk_procs;
    if (!device->vk_info.sparse_buffer_aliasing || !vk_procs->vkQueueBindSparse)
        return DXGI_ERROR_UNSUPPORTED;
    limits = &device->vk_info.device_limits;
    if (offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
            || offset % limits->minUniformBufferOffsetAlignment
            || offset % limits->minTexelBufferOffsetAlignment)
        return DXGI_ERROR_UNSUPPORTED;

    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(hr = d3d12_resource_create(device, NULL, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, NULL, NULL, flags, offset, &resource)))
        return hr;

    VK_CALL(vkGetBufferMemoryRequirements(device->vk_device, resource->u.vk_buffer, &requirements));
    if (tile_size % requirements.alignment)
    {
        d3d12_resource_Release(&resource->ID3D12Resource2_iface);
        return DXGI_ERROR_UNSUPPORTED;
    }
    sparse->buffer = resource->u.vk_buffer;
    sparse->requirements = requirements;
    resource->flags |= VKD3D_RESOURCE_SPARSE_BUFFER;
    *out = (ID3D12Resource *)&resource->ID3D12Resource2_iface;
    return S_OK;
}

HRESULT vkd3d_get_sparse_buffer_memory(ID3D12Resource *iface, uint32_t memory_type_bits, VkDeviceMemory *memory)
{
    const struct d3d12_resource *resource;
    const struct d3d12_heap *heap;

    if (!iface || iface->lpVtbl != (const ID3D12ResourceVtbl *)&d3d12_resource_vtbl || !memory) return E_INVALIDARG;
    *memory = VK_NULL_HANDLE;
    resource = impl_from_ID3D12Resource(iface);
    heap = resource->heap;
    if (!d3d12_resource_is_buffer(resource) || !heap || resource->heap_offset
            || heap->is_private || heap->desc.Properties.Type != D3D12_HEAP_TYPE_DEFAULT
            || !(memory_type_bits & (1u << heap->vk_memory_type))
            || !(d3d12_heap_get_memory_property_flags(heap) & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        return DXGI_ERROR_UNSUPPORTED;
    *memory = heap->vk_memory;
    return S_OK;
}

ULONG vkd3d_resource_incref(ID3D12Resource *resource)
{
    TRACE("resource %p.\n", resource);
    return d3d12_resource_incref(impl_from_ID3D12Resource(resource));
}

ULONG vkd3d_resource_decref(ID3D12Resource *resource)
{
    TRACE("resource %p.\n", resource);
    return d3d12_resource_decref(impl_from_ID3D12Resource(resource));
}

/* A racing weak reference can still read a released object's refcount.
 * Recycle payloads without moving or freeing their storage before device
 * teardown. Each allocation contributes as many pointer slots as objects,
 * so returning a batch can never require an allocation. The stack stores
 * object addresses, not links through the (usually cold) objects. */
#define VKD3D_OBJ_TLS_SLOTS 2u
#define VKD3D_OBJ_TLS_CAP 64u
#define VKD3D_OBJ_TLS_BATCH (VKD3D_OBJ_TLS_CAP / 2)

struct vkd3d_desc_cache_local
{
    uint64_t id;
    unsigned int count;
    void *items[VKD3D_OBJ_TLS_CAP];
};

static __thread struct vkd3d_desc_cache_local desc_obj_tls[VKD3D_OBJ_TLS_SLOTS];

static inline struct vkd3d_desc_cache_local *vkd3d_desc_cache_local(const struct vkd3d_desc_object_cache *cache)
{
    struct vkd3d_desc_cache_local *empty = NULL;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(desc_obj_tls); ++i)
    {
        if (desc_obj_tls[i].id == cache->id)
            return &desc_obj_tls[i];
        if (!empty && !desc_obj_tls[i].count)
            empty = &desc_obj_tls[i];
    }
    /* A device may have been destroyed on a different thread. Never
     * dereference or return a pointer under a different device's id. */
    if (empty)
        empty->id = cache->id;
    return empty;
}

static void *vkd3d_desc_object_cache_get(struct vkd3d_desc_object_cache *cache)
{
    struct vkd3d_desc_cache_local *local = vkd3d_desc_cache_local(cache);
    struct vkd3d_desc_cache_block *block;
    unsigned int count, i;
    void *object;

    if (local && local->count)
        return local->items[--local->count];

    vkd3d_mutex_lock(&cache->mutex);
    if (!(block = cache->available))
    {
        uint8_t *storage;

        /* Keep the buffer payload, including its backing reference, on
         * one cache line. Other view types retain their natural stride. */
        if (!(block = vkd3d_malloc(offsetof(struct vkd3d_desc_cache_block, storage)
                + 63 + ARRAY_SIZE(block->items) * cache->size)))
        {
            vkd3d_mutex_unlock(&cache->mutex);
            return NULL;
        }

        memset(block->pinned, 0, sizeof(block->pinned));
        storage = (uint8_t *)align((uintptr_t)block->storage, 64);
        for (i = 0; i < ARRAY_SIZE(block->items); ++i)
            block->items[i] = &storage[i * cache->size];
        block->next = NULL;
        cache->available = block;
        cache->count = ARRAY_SIZE(block->items);
    }

    object = block->items[--cache->count];
    if (local && cache->count)
    {
        count = min(cache->count, VKD3D_OBJ_TLS_BATCH - 1u);
        cache->count -= count;
        memcpy(local->items, &block->items[cache->count], count * sizeof(void *));
        local->count = count;
    }
    if (!cache->count)
    {
        cache->available = block->next;
        block->next = cache->empty;
        cache->empty = block;
        if (cache->available)
            cache->count = ARRAY_SIZE(block->items);
    }
    vkd3d_mutex_unlock(&cache->mutex);
    return object;
}

static void vkd3d_desc_object_cache_push(struct vkd3d_desc_object_cache *cache, void *object)
{
    struct vkd3d_desc_cache_local *local = vkd3d_desc_cache_local(cache);
    struct vkd3d_desc_cache_block *block;
    unsigned int count = 1, n;
    void **items = &object;

    if (local)
    {
        local->items[local->count++] = object;
        if (local->count < ARRAY_SIZE(local->items))
            return;
        count = VKD3D_OBJ_TLS_BATCH;
        local->count -= count;
        items = &local->items[local->count];
    }

    vkd3d_mutex_lock(&cache->mutex);
    while (count)
    {
        if (!(block = cache->available) || cache->count == ARRAY_SIZE(block->items))
        {
            block = cache->empty;
            VKD3D_ASSERT(block);
            cache->empty = block->next;
            block->next = cache->available;
            cache->available = block;
            cache->count = 0;
        }

        n = min(count, ARRAY_SIZE(block->items) - cache->count);
        memcpy(&block->items[cache->count], items, n * sizeof(void *));
        cache->count += n;
        count -= n;
        items += n;
    }
    vkd3d_mutex_unlock(&cache->mutex);
}

static struct vkd3d_cbuffer_desc *vkd3d_buffer_desc_create(struct d3d12_device *device,
        uint32_t magic, VkDescriptorType vk_descriptor_type)
{
    struct vkd3d_cbuffer_desc *desc;

    if (!(desc = vkd3d_desc_object_cache_get(&device->cbuffer_desc_cache)))
        return NULL;

    desc->h.magic = magic;
    desc->h.vk_descriptor_type = vk_descriptor_type;
    __atomic_store_n(&desc->h.buffer_offset_key, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&desc->h.refcount, 0, __ATOMIC_RELAXED);
    desc->owner = NULL;

    return desc;
}

static struct vkd3d_view *vkd3d_view_create(uint32_t magic, VkDescriptorType vk_descriptor_type,
        enum vkd3d_view_type type, struct d3d12_device *device)
{
    struct vkd3d_view *view;

    VKD3D_ASSERT(magic);

    if (!(view = vkd3d_desc_object_cache_get(&device->view_desc_cache)))
    {
        ERR("Failed to allocate descriptor object.\n");
        return NULL;
    }

    view->h.magic = magic;
    view->h.vk_descriptor_type = vk_descriptor_type;
    __atomic_store_n(&view->h.buffer_offset_key, 0, __ATOMIC_RELAXED);
    /* A weak lookup may still point at recycled storage. Keep it
     * unacquirable until the caller has initialized the view. */
    __atomic_store_n(&view->h.refcount, 0, __ATOMIC_RELAXED);
    view->v.type = type;
    view->v.counter_view = NULL;

    return view;
}

static bool vkd3d_buffer_view_cache_put(struct d3d12_device *device, const struct vkd3d_view *view);

static void vkd3d_view_destroy(struct vkd3d_view *view, struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

    TRACE("Destroying view %p.\n", view);

    switch (view->v.type)
    {
        case VKD3D_VIEW_TYPE_BUFFER:
            if (!vkd3d_buffer_view_cache_put(device, view))
                VK_CALL(vkDestroyBufferView(device->vk_device, view->v.u.vk_buffer_view, NULL));
            if (view->v.info.buffer.owner)
                vkd3d_buffer_view_owner_decref(view->v.info.buffer.owner, device);
            break;
        case VKD3D_VIEW_TYPE_IMAGE:
            d3d12_device_invalidate_fb_cache_view(device, view->v.u.vk_image_view);
            VK_CALL(vkDestroyImageView(device->vk_device, view->v.u.vk_image_view, NULL));
            if (view->v.info.texture.owner)
                vkd3d_image_view_owner_decref(view->v.info.texture.owner, device);
            break;
        case VKD3D_VIEW_TYPE_SAMPLER:
            VK_CALL(vkDestroySampler(device->vk_device, view->v.u.vk_sampler, NULL));
            break;
        default:
            WARN("Unhandled view type %d.\n", view->v.type);
    }

    if (view->v.counter_view)
        vkd3d_view_decref(view->v.counter_view, device);

    vkd3d_desc_object_cache_push(&device->view_desc_cache, view);
}

void vkd3d_mark_descriptor_immortal(uintptr_t destination)
{
    struct d3d12_desc *desc = (struct d3d12_desc *)destination;
    union d3d12_desc_object u;

    if (!desc) return;
    if ((u.object = __atomic_load_n(&desc->s.u.object, __ATOMIC_ACQUIRE)))
    {
        if (u.header->magic == VKD3D_DESCRIPTOR_MAGIC_CBV
                || u.header->vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
        {
            struct vkd3d_buffer_view_owner *owner = __atomic_exchange_n(&u.cb_desc->owner, NULL, __ATOMIC_ACQ_REL);

            if (owner)
                vkd3d_buffer_view_owner_decref(owner, d3d12_desc_get_descriptor_heap(desc)->device);
        }
        __atomic_store_n(&u.header->refcount, VKD3D_VIEW_REFCOUNT_IMMORTAL, __ATOMIC_RELEASE);
    }
}

void vkd3d_view_decref(void *view, struct d3d12_device *device)
{
    union d3d12_desc_object u = {view};

    if (__atomic_load_n(&u.header->refcount, __ATOMIC_RELAXED) == VKD3D_VIEW_REFCOUNT_IMMORTAL)
        return;

    if (vkd3d_atomic_decrement_u32(&u.header->refcount))
        return;

    if (u.header->magic != VKD3D_DESCRIPTOR_MAGIC_CBV
            && u.header->vk_descriptor_type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
    {
        vkd3d_view_destroy(u.view, device);
    }
    else
    {
        struct vkd3d_buffer_view_owner *owner = __atomic_exchange_n(&u.cb_desc->owner, NULL, __ATOMIC_ACQ_REL);

        u.cb_desc->serial = 0;
        if (owner)
            vkd3d_buffer_view_owner_decref(owner, device);
        vkd3d_desc_object_cache_push(&device->cbuffer_desc_cache, u.object);
    }
}

struct cbuffer_batch_entry
{
    struct vkd3d_cbuffer_desc *desc;
    uint64_t key;
};

static __thread struct
{
    struct d3d12_device *device;
    uint64_t id;
    struct cbuffer_batch_entry entries[256];
    unsigned int replaced_count;
    void *replaced[32];
} cbuffer_batch;

static void d3d12_desc_release_replaced(void)
{
    unsigned int i;

    for (i = 0; i < cbuffer_batch.replaced_count; ++i)
        vkd3d_view_decref(cbuffer_batch.replaced[i], cbuffer_batch.device);
    cbuffer_batch.replaced_count = 0;
}

static inline bool d3d12_desc_needs_fenced_retire(void *object)
{
    union d3d12_desc_object u = {object};

    if (!object)
        return false;
    if (__atomic_load_n(&u.header->refcount, __ATOMIC_RELAXED) == VKD3D_VIEW_REFCOUNT_IMMORTAL)
        return false;
    if (u.header->magic == VKD3D_DESCRIPTOR_MAGIC_CBV
            || u.header->vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
        return __atomic_load_n(&u.cb_desc->owner, __ATOMIC_RELAXED) != NULL;
    return true;
}

static inline void d3d12_desc_release_old_immediate(void *old, struct d3d12_device *device)
{
    if (!old)
        return;
    if (cbuffer_batch.device == device)
    {
        /* Updating a table walks consecutive slots, but their old payloads
         * can be scattered across the entire object cache. Transfer the
         * slot's old reference to this batch until its header is hot. */
        __builtin_prefetch(old, 1);
        cbuffer_batch.replaced[cbuffer_batch.replaced_count++] = old;
        if (cbuffer_batch.replaced_count == ARRAY_SIZE(cbuffer_batch.replaced))
            d3d12_desc_release_replaced();
    }
    else
    {
        vkd3d_view_decref(old, device);
    }
}

static inline bool d3d12_desc_replace(struct d3d12_desc *dst, void *view, struct d3d12_device *device)
{
    void *old = vkd3d_atomic_exchange_ptr(&dst->s.u.object, view);

    if (old)
        d3d12_desc_release_old_immediate(old, device);
    return old != view;
}

struct vkd3d_retire_fence
{
    unsigned int queue_count;
    uint32_t resolved_mask;
    struct vkd3d_queue *queues[VKD3D_MAX_RETIRE_QUEUES];
    uint64_t need_submitted[VKD3D_MAX_RETIRE_QUEUES];
    uint64_t need_gpu[VKD3D_MAX_RETIRE_QUEUES];
};

struct vkd3d_retired_view_batch
{
    void **views;
    size_t view_count;
    size_t views_size;
    struct vkd3d_retire_fence fence;
};

struct vkd3d_retired_gpu_backing
{
    VkImage vk_image;
    VkBuffer vk_buffer;
    VkDeviceMemory vk_memory;
    bool unmap;
    struct d3d12_heap *heap;
    struct vkd3d_retire_fence fence;
};

static unsigned int d3d12_device_collect_retire_queues(const struct d3d12_device *device,
        struct vkd3d_queue *queues[VKD3D_MAX_RETIRE_QUEUES])
{
    struct vkd3d_queue * const candidates[VKD3D_MAX_RETIRE_QUEUES] =
    {
        device->direct_queue,
        device->async_direct_queue,
        device->latency_queues[0],
        device->latency_queues[1],
        device->latency_compute_queue,
        device->compute_queue,
        device->copy_queue,
    };
    unsigned int i, j, count = 0;

    for (i = 0; i < ARRAY_SIZE(candidates); ++i)
    {
        struct vkd3d_queue *q = candidates[i];

        if (!q || !q->retire_timeline)
            continue;
        for (j = 0; j < count; ++j)
            if (queues[j] == q)
                break;
        if (j == count)
            queues[count++] = q;
    }
    return count;
}

static uint64_t vkd3d_queue_completed_retire_seq(const struct d3d12_device *device,
        struct vkd3d_queue *q, uint64_t needed)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    uint64_t done = __atomic_load_n(&q->retire_completed_seq, __ATOMIC_ACQUIRE);

    if (done >= needed || !needed || !q->retire_timeline)
        return done;
    if (d3d12_device_removed_reason(device) != S_OK)
        return UINT64_MAX;
    if (VK_CALL(vkGetSemaphoreCounterValueKHR(device->vk_device, q->retire_timeline, &done)) == VK_SUCCESS)
    {
        uint64_t prev = __atomic_load_n(&q->retire_completed_seq, __ATOMIC_RELAXED);

        while (done > prev && !__atomic_compare_exchange_n(&q->retire_completed_seq, &prev, done,
                true, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            ;
        return max(done, prev);
    }
    /* A failed query doesn't prove completion. Only trust a previously
     * published value, as the driver may have overwritten the output. */
    return __atomic_load_n(&q->retire_completed_seq, __ATOMIC_ACQUIRE);
}

static bool d3d12_device_capture_retire_fence(const struct d3d12_device *device,
        struct vkd3d_retire_fence *fence)
{
    struct vkd3d_queue *queues[VKD3D_MAX_RETIRE_QUEUES];
    unsigned int k, q_count, pending = 0;

    memset(fence, 0, sizeof(*fence));
    if (d3d12_device_removed_reason(device) != S_OK)
        return false;

    q_count = d3d12_device_collect_retire_queues(device, queues);
    for (k = 0; k < q_count; ++k)
    {
        struct vkd3d_queue *q = queues[k];
        uint64_t enq = __atomic_load_n(&q->retire_enqueued_execs, __ATOMIC_ACQUIRE);
        uint64_t sub = __atomic_load_n(&q->retire_submitted_execs, __ATOMIC_ACQUIRE);
        uint64_t gpu = __atomic_load_n(&q->retire_inflight_seq, __ATOMIC_ACQUIRE);

        if (sub < enq)
        {
            fence->queues[pending] = q;
            fence->need_submitted[pending] = enq;
            fence->need_gpu[pending] = gpu;
            ++pending;
        }
        else if (gpu && vkd3d_queue_completed_retire_seq(device, q, gpu) < gpu)
        {
            fence->queues[pending] = q;
            fence->need_submitted[pending] = enq;
            fence->need_gpu[pending] = gpu;
            fence->resolved_mask |= 1u << pending;
            ++pending;
        }
    }
    fence->queue_count = pending;
    return pending != 0;
}

static bool d3d12_device_retire_fence_ready(const struct d3d12_device *device,
        struct vkd3d_retire_fence *fence)
{
    unsigned int k;

    if (d3d12_device_removed_reason(device) != S_OK)
        return true;
    for (k = 0; k < fence->queue_count; ++k)
    {
        struct vkd3d_queue *q = fence->queues[k];

        if (!(fence->resolved_mask & (1u << k)))
        {
            if (__atomic_load_n(&q->retire_submitted_execs, __ATOMIC_ACQUIRE) < fence->need_submitted[k])
                return false;
            fence->need_gpu[k] = max(fence->need_gpu[k],
                    __atomic_load_n(&q->retire_inflight_seq, __ATOMIC_ACQUIRE));
            fence->resolved_mask |= 1u << k;
        }
        if (fence->need_gpu[k]
                && vkd3d_queue_completed_retire_seq(device, q, fence->need_gpu[k]) < fence->need_gpu[k])
            return false;
    }
    return true;
}

static void d3d12_device_recycle_view_buffer_locked(struct d3d12_device *device, void **views, size_t views_size)
{
    if (!views)
        return;
    if (!device->retired_views_spare && views_size <= 16384)
    {
        device->retired_views_spare = views;
        device->retired_views_spare_size = views_size;
        return;
    }
    vkd3d_free(views);
}

static void d3d12_device_destroy_gpu_backing_immediate(struct d3d12_device *device,
        const struct vkd3d_retired_gpu_backing *item)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

    if (item->vk_image)
        VK_CALL(vkDestroyImage(device->vk_device, item->vk_image, NULL));
    if (item->vk_buffer)
        VK_CALL(vkDestroyBuffer(device->vk_device, item->vk_buffer, NULL));
    if (item->vk_memory)
    {
        if (item->unmap)
            VK_CALL(vkUnmapMemory(device->vk_device, item->vk_memory));
        VK_CALL(vkFreeMemory(device->vk_device, item->vk_memory, NULL));
    }
    if (item->heap)
        d3d12_heap_decref_ready(item->heap);
}

/* Both retirement FIFOs are protected by retired_views_mutex. Move the
 * wrapped prefix only when growing a full queue. Removing one completed
 * fence must not copy all the later fences on the submission thread. */
static bool vkd3d_retire_reserve(void **items, size_t *capacity, size_t head,
        size_t count, size_t stride, size_t *tail)
{
    if (count == *capacity)
    {
        if (!vkd3d_array_reserve(items, capacity, count + max(head, 1), stride))
            return false;
        if (head)
            memcpy((char *)*items + count * stride, *items, head * stride);
    }
    *tail = (head + count) % *capacity;
    return true;
}

static void d3d12_device_queue_gpu_backing(struct d3d12_device *device,
        VkImage vk_image, VkBuffer vk_buffer, VkDeviceMemory vk_memory, bool unmap,
        struct d3d12_heap *heap)
{
    struct vkd3d_retired_gpu_backing item =
    {
        .vk_image = vk_image,
        .vk_buffer = vk_buffer,
        .vk_memory = vk_memory,
        .unmap = unmap,
        .heap = heap,
    };
    size_t tail;

    if (!vk_image && !vk_buffer && !vk_memory && !heap)
        return;
    if (!d3d12_device_capture_retire_fence(device, &item.fence))
    {
        d3d12_device_destroy_gpu_backing_immediate(device, &item);
        return;
    }

    vkd3d_mutex_lock(&device->retired_views_mutex);
    if (!vkd3d_retire_reserve((void **)&device->retired_gpu_backings, &device->retired_gpu_backings_size,
            device->retired_gpu_backing_head, device->retired_gpu_backing_count, sizeof(*device->retired_gpu_backings), &tail))
    {
        const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

        vkd3d_mutex_unlock(&device->retired_views_mutex);
        if (d3d12_device_removed_reason(device) == S_OK)
            VK_CALL(vkDeviceWaitIdle(device->vk_device));
        d3d12_device_destroy_gpu_backing_immediate(device, &item);
        return;
    }
    device->retired_gpu_backings[tail] = item;
    __atomic_store_n(&device->retired_gpu_backing_count, device->retired_gpu_backing_count + 1, __ATOMIC_RELEASE);
    vkd3d_mutex_unlock(&device->retired_views_mutex);
}

static void d3d12_device_retire_gpu_backing_heap(struct d3d12_device *device,
        VkImage vk_image, VkBuffer vk_buffer, struct d3d12_heap *heap)
{
    d3d12_device_queue_gpu_backing(device, vk_image, vk_buffer, VK_NULL_HANDLE, false, heap);
}

void d3d12_device_retire_gpu_backing(struct d3d12_device *device,
        VkImage vk_image, VkBuffer vk_buffer, VkDeviceMemory vk_memory, bool unmap)
{
    d3d12_device_queue_gpu_backing(device, vk_image, vk_buffer, vk_memory, unmap, NULL);
}

void d3d12_device_drain_retired_views(struct d3d12_device *device, bool force)
{
    for (;;)
    {
        bool progressed = false;

        for (;;)
        {
            struct vkd3d_retired_view_batch ready;
            size_t head, j;

            vkd3d_mutex_lock(&device->retired_views_mutex);
            if (!device->retired_view_batch_count)
            {
                vkd3d_mutex_unlock(&device->retired_views_mutex);
                break;
            }
            head = device->retired_view_batch_head;
            if (!force && !d3d12_device_retire_fence_ready(device, &device->retired_view_batches[head].fence))
            {
                vkd3d_mutex_unlock(&device->retired_views_mutex);
                break;
            }
            ready = device->retired_view_batches[head];
            device->retired_view_batch_head = (head + 1) % device->retired_view_batches_size;
            __atomic_store_n(&device->retired_view_count, device->retired_view_count - ready.view_count, __ATOMIC_RELEASE);
            __atomic_store_n(&device->retired_view_batch_count, device->retired_view_batch_count - 1, __ATOMIC_RELEASE);
            vkd3d_mutex_unlock(&device->retired_views_mutex);

            for (j = 0; j < ready.view_count; ++j)
                vkd3d_view_decref(ready.views[j], device);

            vkd3d_mutex_lock(&device->retired_views_mutex);
            d3d12_device_recycle_view_buffer_locked(device, ready.views, ready.views_size);
            vkd3d_mutex_unlock(&device->retired_views_mutex);
            progressed = true;
        }

        for (;;)
        {
            struct vkd3d_retired_gpu_backing ready_backing;
            size_t head;

            vkd3d_mutex_lock(&device->retired_views_mutex);
            if (!device->retired_gpu_backing_count)
            {
                vkd3d_mutex_unlock(&device->retired_views_mutex);
                break;
            }
            head = device->retired_gpu_backing_head;
            if (!force && !d3d12_device_retire_fence_ready(device, &device->retired_gpu_backings[head].fence))
            {
                vkd3d_mutex_unlock(&device->retired_views_mutex);
                break;
            }
            ready_backing = device->retired_gpu_backings[head];
            device->retired_gpu_backing_head = (head + 1) % device->retired_gpu_backings_size;
            __atomic_store_n(&device->retired_gpu_backing_count, device->retired_gpu_backing_count - 1, __ATOMIC_RELEASE);
            vkd3d_mutex_unlock(&device->retired_views_mutex);

            d3d12_device_destroy_gpu_backing_immediate(device, &ready_backing);
            progressed = true;
        }

        if (!progressed || (!force && !d3d12_device_has_pending_retirements(device)))
            break;
        if (!force)
            break;
    }
}

/* Failure to grow a retirement array must not release a view while a
 * publisher or the GPU can still read it. Keep one reference per object
 * in its allocation block until device teardown. The free pointer arrays
 * are shuffled between blocks, so identify objects by storage address. */
static bool vkd3d_desc_cache_pin(struct vkd3d_desc_object_cache *cache, void *object)
{
    struct vkd3d_desc_cache_block *block, *lists[2];
    unsigned int i, index;
    uintptr_t offset;
    bool pinned;
    uint64_t bit;

    C_ASSERT(ARRAY_SIZE(block->items) == 64 * ARRAY_SIZE(block->pinned));
    vkd3d_mutex_lock(&cache->mutex);
    lists[0] = cache->available;
    lists[1] = cache->empty;
    for (i = 0; i < ARRAY_SIZE(lists); ++i)
    {
        for (block = lists[i]; block; block = block->next)
        {
            offset = (uintptr_t)object - align((uintptr_t)block->storage, 64);
            if (offset >= ARRAY_SIZE(block->items) * cache->size)
                continue;
            VKD3D_ASSERT(!(offset % cache->size));
            index = offset / cache->size;
            bit = UINT64_C(1) << (index % 64);
            if (!block->pinned[0] && !block->pinned[1])
            {
                block->pinned_next = cache->pinned;
                cache->pinned = block;
            }
            pinned = !!(block->pinned[index / 64] & bit);
            block->pinned[index / 64] |= bit;
            vkd3d_mutex_unlock(&cache->mutex);
            return !pinned;
        }
    }
    vkd3d_mutex_unlock(&cache->mutex);
    ERR("Descriptor %p has no allocation block. Retaining its reference.\n", object);
    return true;
}

static void d3d12_device_pin_displaced_views(struct d3d12_device *device, void * const *views, size_t count)
{
    struct vkd3d_desc_object_cache *cache;
    struct vkd3d_desc_header *header;
    size_t i;

    WARN("Retaining %zu displaced descriptors after allocation failure.\n", count);
    for (i = 0; i < count; ++i)
    {
        header = views[i];
        if (__atomic_load_n(&header->refcount, __ATOMIC_RELAXED) == VKD3D_VIEW_REFCOUNT_IMMORTAL)
            continue;
        cache = header->magic == VKD3D_DESCRIPTOR_MAGIC_CBV || header->vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                ? &device->cbuffer_desc_cache : &device->view_desc_cache;
        if (!vkd3d_desc_cache_pin(cache, header))
            vkd3d_view_decref(header, device);
    }
}

static void vkd3d_desc_cache_unpin(struct vkd3d_desc_object_cache *cache, struct d3d12_device *device)
{
    struct vkd3d_desc_cache_block *block;
    unsigned int i;

    /* Returning a view to the cache may move its block between free lists. */
    while ((block = cache->pinned))
    {
        uint8_t *storage = (uint8_t *)align((uintptr_t)block->storage, 64);

        cache->pinned = block->pinned_next;
        for (i = 0; i < ARRAY_SIZE(block->items); ++i)
            if (block->pinned[i / 64] & (UINT64_C(1) << (i % 64)))
                vkd3d_view_decref(storage + i * cache->size, device);
    }
}

static void d3d12_device_retire_flushed_views_sized(struct d3d12_device *device,
        void **views, size_t view_count, size_t views_size, bool defer)
{
    struct vkd3d_retire_fence fence;
    size_t j, tail;

    if (!views || !view_count)
    {
        vkd3d_free(views);
        return;
    }

    if (!defer && d3d12_device_has_pending_retirements(device))
        d3d12_device_drain_retired_views(device, false);

    /* Capture the queue positions at publication even when another thread
     * will release the references. A fence with no queues is ready now. */
    if (!d3d12_device_capture_retire_fence(device, &fence) && !defer)
    {
        for (j = 0; j < view_count; ++j)
            vkd3d_view_decref(views[j], device);
        vkd3d_mutex_lock(&device->retired_views_mutex);
        d3d12_device_recycle_view_buffer_locked(device, views, views_size);
        vkd3d_mutex_unlock(&device->retired_views_mutex);
        return;
    }

    vkd3d_mutex_lock(&device->retired_views_mutex);
    if (!vkd3d_retire_reserve((void **)&device->retired_view_batches, &device->retired_view_batches_size,
            device->retired_view_batch_head, device->retired_view_batch_count, sizeof(*device->retired_view_batches), &tail))
    {
        vkd3d_mutex_unlock(&device->retired_views_mutex);
        d3d12_device_pin_displaced_views(device, views, view_count);
        vkd3d_free(views);
        return;
    }
    {
        struct vkd3d_retired_view_batch *b = &device->retired_view_batches[tail];

        b->views = views;
        b->view_count = view_count;
        b->views_size = views_size;
        b->fence = fence;
        __atomic_store_n(&device->retired_view_count, device->retired_view_count + view_count, __ATOMIC_RELEASE);
        __atomic_store_n(&device->retired_view_batch_count, device->retired_view_batch_count + 1, __ATOMIC_RELEASE);
    }
    vkd3d_mutex_unlock(&device->retired_views_mutex);
}

void d3d12_device_retire_flushed_views(struct d3d12_device *device, void **views, size_t view_count)
{
    d3d12_device_retire_flushed_views_sized(device, views, view_count, view_count, false);
}

void d3d12_device_retired_views_cleanup(struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

    if ((d3d12_device_has_pending_retirements(device) || device->view_desc_cache.pinned
            || device->cbuffer_desc_cache.pinned) && d3d12_device_removed_reason(device) == S_OK)
        VK_CALL(vkDeviceWaitIdle(device->vk_device));
    vkd3d_desc_cache_unpin(&device->view_desc_cache, device);
    vkd3d_desc_cache_unpin(&device->cbuffer_desc_cache, device);
    d3d12_device_drain_retired_views(device, true);
    vkd3d_free(device->retired_view_batches);
    device->retired_view_batches = NULL;
    device->retired_view_batches_size = 0;
    vkd3d_free(device->retired_gpu_backings);
    device->retired_gpu_backings = NULL;
    device->retired_gpu_backings_size = 0;
    vkd3d_free(device->retired_views_spare);
    device->retired_views_spare = NULL;
    device->retired_views_spare_size = 0;
    vkd3d_mutex_destroy(&device->retired_views_mutex);
}

static void d3d12_heap_push_displaced_views(struct d3d12_descriptor_heap *heap,
        void * const *views, size_t count, struct d3d12_device *device)
{
    if (!count)
        return;
    vkd3d_mutex_lock(&heap->displaced_views_mutex);
    if (!heap->displaced_views)
    {
        vkd3d_mutex_lock(&device->retired_views_mutex);
        if (device->retired_views_spare)
        {
            heap->displaced_views = device->retired_views_spare;
            heap->displaced_views_size = device->retired_views_spare_size;
            device->retired_views_spare = NULL;
            device->retired_views_spare_size = 0;
        }
        vkd3d_mutex_unlock(&device->retired_views_mutex);
    }
    if (count > SIZE_MAX - heap->displaced_views_count
            || !vkd3d_array_reserve((void **)&heap->displaced_views, &heap->displaced_views_size,
            heap->displaced_views_count + count, sizeof(*heap->displaced_views)))
    {
        vkd3d_mutex_unlock(&heap->displaced_views_mutex);
        d3d12_device_pin_displaced_views(device, views, count);
        return;
    }
    memcpy(heap->displaced_views + heap->displaced_views_count, views, count * sizeof(*views));
    __atomic_store_n(&heap->displaced_views_count, heap->displaced_views_count + count, __ATOMIC_RELEASE);
    vkd3d_mutex_unlock(&heap->displaced_views_mutex);
}

static void d3d12_heap_detach_displaced_views(struct d3d12_descriptor_heap *heap,
        void ***out_views, size_t *out_count, size_t *out_size)
{
    *out_views = NULL;
    *out_count = 0;
    *out_size = 0;
    if (!heap->use_vk_heaps || !__atomic_load_n(&heap->displaced_views_count, __ATOMIC_ACQUIRE))
        return;
    vkd3d_mutex_lock(&heap->displaced_views_mutex);
    if (heap->displaced_views_count)
    {
        *out_views = heap->displaced_views;
        *out_count = heap->displaced_views_count;
        *out_size = heap->displaced_views_size;
        heap->displaced_views = NULL;
        heap->displaced_views_size = 0;
        __atomic_store_n(&heap->displaced_views_count, 0, __ATOMIC_RELEASE);
    }
    vkd3d_mutex_unlock(&heap->displaced_views_mutex);
}

#define VKD3D_DESCRIPTOR_WRITE_BUFFER_SIZE 512
#define VKD3D_DESCRIPTOR_WRITE_REF_LIMIT 512

struct descriptor_writes
{
    struct d3d12_descriptor_heap *heap;
    VkDescriptorImageInfo vk_image_infos[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT];
    VkDescriptorBufferInfo vk_buffer_infos[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT];
    VkBufferView vk_texel_buffer_views[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT];
    VkWriteDescriptorSet vk_descriptor_writes[VKD3D_DESCRIPTOR_WRITE_BUFFER_SIZE * 2];
    unsigned int count;
    unsigned int slot_count;
};

static const VkDescriptorImageInfo null_sampled_images[4096] =
{
    [0 ... 4095] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
};

/* A single mutable descriptor cannot simultaneously hold a buffer/CBV BDA
 * payload and a valid TIC view or null TIC sentinel (0xffffffff on NVIDIA).
 * Isolate all TIC-backed view types (sampled/storage images and uniform/storage
 * texel buffers) onto heap->sampled_set and clear displaced slots to null. */
static bool is_projected_view_type(VkDescriptorType type)
{
    return type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
            || type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
            || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
            || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
}

static bool is_live_projected_view(const VkWriteDescriptorSet *write)
{
    if (write->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
            || write->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
        return write->pImageInfo && write->pImageInfo->imageView != VK_NULL_HANDLE;
    if (write->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
            || write->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
        return write->pTexelBufferView && *write->pTexelBufferView != VK_NULL_HANDLE;
    return false;
}

static unsigned int project_sampled_images(struct descriptor_writes *writes)
{
    struct d3d12_descriptor_heap *heap = writes->heap;
    unsigned int i, orig_count = writes->count, total = orig_count;

    C_ASSERT(VKD3D_DESCRIPTOR_WRITE_REF_LIMIT <= ARRAY_SIZE(null_sampled_images));
    for (i = 0; i < orig_count; ++i)
    {
        const VkWriteDescriptorSet *src = &writes->vk_descriptor_writes[i];
        unsigned int base = src->dstArrayElement, n = src->descriptorCount;
        bool is_view = is_projected_view_type(src->descriptorType);
        VkWriteDescriptorSet *dst;
        uint8_t *active;

        if (src->dstSet != heap->vk_descriptor_sets[VKD3D_SET_INDEX_MUTABLE].vk_set)
            continue;
        if (base >= heap->sampled_count)
            continue;
        if (n > heap->sampled_count - base)
            n = heap->sampled_count - base;
        active = heap->sampled_active + base;
        if (!is_view && !(n == 1 ? *active != 0 : memchr(active, 1, n) != NULL))
            continue;
        if (total >= ARRAY_SIZE(writes->vk_descriptor_writes))
            break;

        dst = &writes->vk_descriptor_writes[total++];
        *dst = *src;
        dst->dstSet = heap->sampled_set;
        dst->descriptorCount = n;
        if (is_view)
        {
            /* The coalescer keeps consecutive null and live views separate. */
            memset(active, is_live_projected_view(src), n);
        }
        else
        {
            memset(active, 0, n);
            dst->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            dst->pImageInfo = null_sampled_images;
            dst->pBufferInfo = NULL;
            dst->pTexelBufferView = NULL;
        }
    }
    return total;
}

static void descriptor_writes_flush(struct descriptor_writes *writes, struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    unsigned int total;

    if (writes->count)
    {
        TRACE("Publishing %u Vulkan descriptor writes.\n", writes->count);
        total = (writes->heap && writes->heap->sampled_set) ? project_sampled_images(writes) : writes->count;
        VK_CALL(vkUpdateDescriptorSets(device->vk_device, total, writes->vk_descriptor_writes, 0, NULL));
        writes->count = 0;
    }
    writes->slot_count = 0;
}

static enum vkd3d_vk_descriptor_set_index vkd3d_vk_descriptor_set_index_from_vk_descriptor_type(
        VkDescriptorType type)
{
    static const enum vkd3d_vk_descriptor_set_index table[] =
    {
        [VK_DESCRIPTOR_TYPE_SAMPLER]                = VKD3D_SET_INDEX_SAMPLER,
        [VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER] = VKD3D_SET_INDEX_COUNT,
        [VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE]          = VKD3D_SET_INDEX_SAMPLED_IMAGE,
        [VK_DESCRIPTOR_TYPE_STORAGE_IMAGE]          = VKD3D_SET_INDEX_STORAGE_IMAGE,
        [VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER]   = VKD3D_SET_INDEX_UNIFORM_TEXEL_BUFFER,
        [VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER]   = VKD3D_SET_INDEX_STORAGE_TEXEL_BUFFER,
        [VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER]         = VKD3D_SET_INDEX_UNIFORM_BUFFER,
        [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER]         = VKD3D_SET_INDEX_UNIFORM_BUFFER,
    };

    VKD3D_ASSERT(type < ARRAY_SIZE(table));
    VKD3D_ASSERT(table[type] < VKD3D_SET_INDEX_COUNT);

    return table[type];
}

static void d3d12_desc_write_vk_heap_null_descriptor(struct d3d12_descriptor_heap *descriptor_heap,
        uint32_t dst_array_element, struct descriptor_writes *writes, struct d3d12_device *device,
        VkDescriptorType type)
{
    static const VkDescriptorBufferInfo buffers[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT] =
    {
        [0 ... VKD3D_DESCRIPTOR_WRITE_REF_LIMIT - 1] = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE},
    };
    static const VkDescriptorImageInfo sampled[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT] =
    {
        [0 ... VKD3D_DESCRIPTOR_WRITE_REF_LIMIT - 1] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    static const VkDescriptorImageInfo storage[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT] =
    {
        [0 ... VKD3D_DESCRIPTOR_WRITE_REF_LIMIT - 1] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL},
    };
    static const VkBufferView texels[VKD3D_DESCRIPTOR_WRITE_REF_LIMIT];
    struct d3d12_descriptor_heap_vk_set *descriptor_set;
    enum vkd3d_vk_descriptor_set_index first = VKD3D_SET_INDEX_UNIFORM_BUFFER, last = VKD3D_SET_INDEX_STORAGE_IMAGE, set;
    unsigned int i = writes->count, set_count;

    /* Binding a shader with the wrong null descriptor type works in Windows.
     * To support that here we must write one to all applicable Vulkan sets. */
    if (device->vk_info.EXT_mutable_descriptor_type)
        first = last = vkd3d_vk_descriptor_set_index_from_vk_descriptor_type(type);
    set_count = last - first + 1;

    if (i >= set_count)
    {
        VkWriteDescriptorSet *previous = &writes->vk_descriptor_writes[i - set_count];
        const struct d3d12_descriptor_heap_vk_set *vk_set = &descriptor_heap->vk_descriptor_sets[first];
        VkDescriptorType null_type = device->vk_info.EXT_mutable_descriptor_type ? type : vk_set->vk_type;

        /* Null records always point at these immutable arrays, including
         * when one slot clears all five non-mutable sets together. */
        if ((previous->pBufferInfo == buffers || previous->pImageInfo == sampled
                || previous->pImageInfo == storage || previous->pTexelBufferView == texels)
                && previous->dstSet == vk_set->vk_set && previous->descriptorType == null_type
                && previous->descriptorCount < VKD3D_DESCRIPTOR_WRITE_REF_LIMIT
                && (previous->dstArrayElement == dst_array_element + 1
                        || previous->dstArrayElement + previous->descriptorCount == dst_array_element))
        {
            for (; previous != &writes->vk_descriptor_writes[i]; ++previous)
            {
                previous->dstArrayElement = min(previous->dstArrayElement, dst_array_element);
                ++previous->descriptorCount;
            }
            return;
        }
    }

    if (i + set_count >= VKD3D_DESCRIPTOR_WRITE_BUFFER_SIZE - 1)
    {
        descriptor_writes_flush(writes, device);
        i = 0;
    }
    for (set = first; set <= last; ++set)
    {
        descriptor_set = &descriptor_heap->vk_descriptor_sets[set];
        writes->vk_descriptor_writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes->vk_descriptor_writes[i].pNext = NULL;
        writes->vk_descriptor_writes[i].dstSet = descriptor_set->vk_set;
        writes->vk_descriptor_writes[i].dstBinding = 0;
        writes->vk_descriptor_writes[i].dstArrayElement = dst_array_element;
        writes->vk_descriptor_writes[i].descriptorCount = 1;
        writes->vk_descriptor_writes[i].descriptorType =
                device->vk_info.EXT_mutable_descriptor_type ? type : descriptor_set->vk_type;
        switch (set)
        {
            case VKD3D_SET_INDEX_UNIFORM_BUFFER:
                writes->vk_descriptor_writes[i].pImageInfo = NULL;
                writes->vk_descriptor_writes[i].pBufferInfo = buffers;
                writes->vk_descriptor_writes[i].pTexelBufferView = NULL;
                break;
            case VKD3D_SET_INDEX_SAMPLED_IMAGE:
            case VKD3D_SET_INDEX_STORAGE_IMAGE:
                writes->vk_descriptor_writes[i].pImageInfo = set == VKD3D_SET_INDEX_STORAGE_IMAGE ? storage : sampled;
                writes->vk_descriptor_writes[i].pBufferInfo = NULL;
                writes->vk_descriptor_writes[i].pTexelBufferView = NULL;
                break;
            case VKD3D_SET_INDEX_UNIFORM_TEXEL_BUFFER:
            case VKD3D_SET_INDEX_STORAGE_TEXEL_BUFFER:
                writes->vk_descriptor_writes[i].pImageInfo = NULL;
                writes->vk_descriptor_writes[i].pBufferInfo = NULL;
                writes->vk_descriptor_writes[i].pTexelBufferView = texels;
                break;
            default:
                VKD3D_ASSERT(false);
                break;
        }
        ++i;
    }

    writes->count = i;
}

static VkDescriptorImageInfo d3d12_desc_get_image_info(const struct vkd3d_view *view, VkDescriptorType type)
{
    if (type == VK_DESCRIPTOR_TYPE_SAMPLER)
        return (VkDescriptorImageInfo){view->v.u.vk_sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    return (VkDescriptorImageInfo){VK_NULL_HANDLE, view->v.u.vk_image_view,
            type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
}

static void d3d12_desc_write_vk_heap(struct d3d12_descriptor_heap *descriptor_heap, unsigned int dst_array_element,
        struct descriptor_writes *writes, void *object, struct d3d12_device *device)
{
    unsigned int first = ARRAY_SIZE(writes->vk_image_infos) - writes->slot_count;
    VkDescriptorImageInfo *image_info = &writes->vk_image_infos[first];
    struct d3d12_descriptor_heap_vk_set *descriptor_set;
    union d3d12_desc_object u = {object};
    unsigned int i = writes->count;
    VkDescriptorType type;
    bool is_null = false;

    type = u.header->vk_descriptor_type;
    descriptor_set = &descriptor_heap->vk_descriptor_sets[vkd3d_vk_descriptor_set_index_from_vk_descriptor_type(type)];

    if (i)
    {
        VkWriteDescriptorSet *previous = &writes->vk_descriptor_writes[i - 1];

        if (previous->descriptorType == type && previous->dstSet == descriptor_set->vk_set
                && previous->dstArrayElement == dst_array_element + 1)
        {
            /* The dirty list visits these slots in reverse order. Prepend the
             * lower slot so the descriptor infos are in Vulkan array order. */
            if ((type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
                    && u.cb_desc->vk_cbv_info.buffer
                    && previous->pBufferInfo->buffer)
            {
                VkDescriptorBufferInfo *info = &writes->vk_buffer_infos[first];

                if (previous->descriptorCount == 1)
                    info[1] = *previous->pBufferInfo;
                *info = u.cb_desc->vk_cbv_info;
                previous->dstArrayElement = dst_array_element;
                ++previous->descriptorCount;
                previous->pBufferInfo = info;
                return;
            }
            if ((type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                    || (type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && !u.view->v.counter_view))
                    && u.view->v.u.vk_buffer_view
                    && *previous->pTexelBufferView)
            {
                VkBufferView *views = &writes->vk_texel_buffer_views[first];

                if (previous->descriptorCount == 1)
                    views[1] = *previous->pTexelBufferView;
                *views = u.view->v.u.vk_buffer_view;
                previous->dstArrayElement = dst_array_element;
                ++previous->descriptorCount;
                previous->pTexelBufferView = views;
                return;
            }
            if (previous->pImageInfo == image_info + 1 && (type == VK_DESCRIPTOR_TYPE_SAMPLER
                    || ((type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                            && !u.view->v.counter_view && u.view->v.u.vk_image_view && previous->pImageInfo->imageView)))
            {
                *image_info = d3d12_desc_get_image_info(u.view, type);
                previous->dstArrayElement = dst_array_element;
                ++previous->descriptorCount;
                previous->pImageInfo = image_info;
                return;
            }
        }
    }

    writes->vk_descriptor_writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes->vk_descriptor_writes[i].pNext = NULL;
    writes->vk_descriptor_writes[i].dstSet = descriptor_set->vk_set;
    writes->vk_descriptor_writes[i].dstBinding = 0;
    writes->vk_descriptor_writes[i].dstArrayElement = dst_array_element;
    writes->vk_descriptor_writes[i].descriptorCount = 1;
    writes->vk_descriptor_writes[i].descriptorType = type;
    switch (type)
    {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            writes->vk_descriptor_writes[i].pImageInfo = NULL;
            writes->vk_descriptor_writes[i].pBufferInfo = &u.cb_desc->vk_cbv_info;
            writes->vk_descriptor_writes[i].pTexelBufferView = NULL;
            is_null = !u.cb_desc->vk_cbv_info.buffer;
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            writes->vk_descriptor_writes[i].pImageInfo = image_info;
            writes->vk_descriptor_writes[i].pBufferInfo = NULL;
            writes->vk_descriptor_writes[i].pTexelBufferView = NULL;
            *image_info = d3d12_desc_get_image_info(u.view, type);
            is_null = type != VK_DESCRIPTOR_TYPE_SAMPLER && !image_info->imageView;
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            writes->vk_descriptor_writes[i].pImageInfo = NULL;
            writes->vk_descriptor_writes[i].pBufferInfo = NULL;
            writes->vk_descriptor_writes[i].pTexelBufferView = &u.view->v.u.vk_buffer_view;
            is_null = !u.view->v.u.vk_buffer_view;
            break;
        default:
            ERR("Unhandled descriptor type %#x.\n", type);
            break;
    }
    if (is_null && device->vk_info.EXT_robustness2)
    {
        /* Null writes use the shared immutable payload arrays. */
        --writes->slot_count;
        d3d12_desc_write_vk_heap_null_descriptor(descriptor_heap, dst_array_element, writes, device, type);
        return;
    }

    ++i;
    if (u.header->magic == VKD3D_DESCRIPTOR_MAGIC_UAV
            && type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && u.view->v.counter_view)
    {
        descriptor_set = &descriptor_heap->vk_descriptor_sets[VKD3D_SET_INDEX_UAV_COUNTER];
        writes->vk_descriptor_writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes->vk_descriptor_writes[i].pNext = NULL;
        writes->vk_descriptor_writes[i].dstSet = descriptor_set->vk_set;
        writes->vk_descriptor_writes[i].dstBinding = 0;
        writes->vk_descriptor_writes[i].dstArrayElement = dst_array_element;
        writes->vk_descriptor_writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        writes->vk_descriptor_writes[i].descriptorCount = 1;
        writes->vk_descriptor_writes[i].pImageInfo = NULL;
        writes->vk_descriptor_writes[i].pBufferInfo = NULL;
        writes->vk_descriptor_writes[i++].pTexelBufferView = &u.view->v.counter_view->v.u.vk_buffer_view;
    }

    writes->count = i;
}

static inline void d3d12_desc_flush_vk_slot(struct d3d12_descriptor_heap *heap, unsigned int index,
        struct descriptor_writes *writes, struct d3d12_device *device)
{
    const struct d3d12_desc *desc = (const struct d3d12_desc *)heap->descriptors + index;
    void *object;

    /* vk_sets_mutex serializes publication. This flush has already detached
     * the previous batch of displaced views. Any writer replacing a slot
     * we read transfers its reference to a later batch, so the immutable
     * payload stays live through vkUpdateDescriptorSets. Other readers,
     * including descriptor copies, must still acquire their own reference. */
    if (!(object = __atomic_load_n(&desc->s.u.object, __ATOMIC_ACQUIRE)))
    {
        if (device->vk_info.EXT_robustness2)
            d3d12_desc_write_vk_heap_null_descriptor(heap, index, writes, device, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        return;
    }

    ++writes->slot_count;
    d3d12_desc_write_vk_heap(heap, index, writes, object, device);
    if (writes->count >= VKD3D_DESCRIPTOR_WRITE_BUFFER_SIZE - 1
            || writes->slot_count == ARRAY_SIZE(writes->vk_image_infos))
        descriptor_writes_flush(writes, device);
}

#define VKD3D_DESCRIPTOR_GROUP_LINKED (UINT64_C(1) << VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE)

/* Only publishers of the same group need to agree on who links it.
 * The list head is already updated with CAS. Keep the locks with the
 * optional table so small, virtual and non-view heaps don't pay for them. */
struct d3d12_descriptor_dirty_table
{
    union
    {
        struct vkd3d_mutex mutex;
        char cache_line[64];
    } locks[64];
    struct d3d12_descriptor_dirty_group entries[];
};

static inline struct vkd3d_mutex *d3d12_desc_group_mutex(struct d3d12_descriptor_dirty_table *table,
        unsigned int group)
{
    return &table->locks[group / 4 % ARRAY_SIZE(table->locks)].mutex;
}

#define VKD3D_DESCRIPTOR_GROUP_BATCH_SLOTS 4u
#define VKD3D_DESCRIPTOR_GROUP_BATCH_DISPLACED 64u

static __thread struct
{
    struct d3d12_descriptor_heap *heap;
    unsigned int group[VKD3D_DESCRIPTOR_GROUP_BATCH_SLOTS];
    uint32_t mask[VKD3D_DESCRIPTOR_GROUP_BATCH_SLOTS];
    unsigned int displaced_count;
    void *displaced[VKD3D_DESCRIPTOR_GROUP_BATCH_DISPLACED];
} descriptor_group_batch;

static void d3d12_desc_publish_group_batch(void);

void d3d12_desc_flush_vk_heap_updates_locked(struct d3d12_descriptor_heap *descriptor_heap, struct d3d12_device *device)
{
    struct d3d12_desc *descriptors = (struct d3d12_desc *)descriptor_heap->descriptors;
    void **flushed_views = NULL;
    size_t flushed_view_count = 0, flushed_views_size = 0;
    struct descriptor_writes writes;
    unsigned int i, next;

    if (descriptor_group_batch.heap == descriptor_heap)
        d3d12_desc_publish_group_batch();
    d3d12_heap_detach_displaced_views(descriptor_heap, &flushed_views, &flushed_view_count, &flushed_views_size);
    if ((i = vkd3d_atomic_exchange_u32(&descriptor_heap->dirty_list_head, UINT_MAX)) == UINT_MAX)
        goto retire;

    writes.heap = descriptor_heap;
    writes.count = 0;
    writes.slot_count = 0;

    if (descriptor_heap->dirty_groups)
    {
        for (; i != UINT_MAX; i = next)
        {
            struct d3d12_descriptor_dirty_group *group = &descriptor_heap->dirty_groups->entries[i];
            uint32_t mask;

            /* The writer marks a group linked after publishing its index.
             * Wait for that publication before making the group reusable. */
            if (!(__atomic_load_n(&group->state, __ATOMIC_ACQUIRE) & VKD3D_DESCRIPTOR_GROUP_LINKED))
            {
                struct vkd3d_mutex *mutex = d3d12_desc_group_mutex(descriptor_heap->dirty_groups, i);
                vkd3d_mutex_lock(mutex);
                vkd3d_mutex_unlock(mutex);
            }
            next = group->next;
            mask = __atomic_exchange_n(&group->state, 0, __ATOMIC_ACQ_REL);
            while (mask)
            {
                unsigned int bit = vkd3d_log2i(mask);

                mask ^= 1u << bit;
                d3d12_desc_flush_vk_slot(descriptor_heap, i * VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE + bit, &writes, device);
            }
        }
    }
    else
    {
        for (; i != UINT_MAX; i = next)
        {
            next = (int)vkd3d_atomic_exchange_u32(&descriptors[i].next, 0) >> 1;
            /* Reading the current object after clearing the mark can
             * publish a racing update again in the next flush. */
            d3d12_desc_flush_vk_slot(descriptor_heap, i, &writes, device);
        }
    }

    descriptor_writes_flush(&writes, device);

retire:
    /* With Scarlett tables the caller services the queue after unlocking
     * all heaps. Keep publication synchronous, including the last write. */
    if (flushed_view_count)
        d3d12_device_retire_flushed_views_sized(device, flushed_views, flushed_view_count,
                flushed_views_size, d3d12_device_defer_retirements(device));
    else if (!d3d12_device_defer_retirements(device) && d3d12_device_has_pending_retirements(device))
        d3d12_device_drain_retired_views(device, false);
}

static void d3d12_desc_mark_group_mask(struct d3d12_descriptor_heap *heap, unsigned int i, uint32_t mask,
        struct d3d12_device *device)
{
    struct d3d12_descriptor_dirty_group *group = &heap->dirty_groups->entries[i];
    struct vkd3d_mutex *mutex = d3d12_desc_group_mutex(heap->dirty_groups, i);
    bool linked = false;
    uint64_t state;
    unsigned int head;

    if (__atomic_fetch_or(&group->state, mask, __ATOMIC_ACQ_REL) & VKD3D_DESCRIPTOR_GROUP_LINKED)
        return;

    /* A completed write must be visible to a submit even if another
     * thread set the first dirty bit and has yet to enqueue the group. */
    vkd3d_mutex_lock(mutex);
    state = __atomic_load_n(&group->state, __ATOMIC_ACQUIRE);
    if (state && !(state & VKD3D_DESCRIPTOR_GROUP_LINKED))
    {
        do
        {
            head = __atomic_load_n(&heap->dirty_list_head, __ATOMIC_RELAXED);
            group->next = head;
        } while (!vkd3d_atomic_compare_exchange_u32(&heap->dirty_list_head, head, i));
        __atomic_fetch_or(&group->state, VKD3D_DESCRIPTOR_GROUP_LINKED, __ATOMIC_RELEASE);
        linked = true;
    }
    vkd3d_mutex_unlock(mutex);

    /* Count newly queued groups, not just empty-to-nonempty transitions.
     * The device coalesces notifications within a write batch and across
     * batches. A skipped first wake must not silence an entire heap. */
    if (linked)
        d3d12_device_notify_descriptor_write(device);
}

static void d3d12_desc_publish_group_batch(void)
{
    struct d3d12_descriptor_heap *heap = descriptor_group_batch.heap;
    unsigned int s;

    if (!heap) return;
    for (s = 0; s < VKD3D_DESCRIPTOR_GROUP_BATCH_SLOTS; ++s)
    {
        uint32_t mask = descriptor_group_batch.mask[s];

        if (!mask) continue;
        descriptor_group_batch.mask[s] = 0;
        d3d12_desc_mark_group_mask(heap, descriptor_group_batch.group[s], mask, heap->device);
    }
    if (descriptor_group_batch.displaced_count)
    {
        unsigned int count = descriptor_group_batch.displaced_count;

        descriptor_group_batch.displaced_count = 0;
        d3d12_heap_push_displaced_views(heap, descriptor_group_batch.displaced, count, heap->device);
    }
}

static inline void d3d12_desc_mark_group_as_modified(struct d3d12_descriptor_heap *heap, unsigned int index,
        struct d3d12_device *device)
{
    unsigned int group = index / VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE;
    uint32_t mask = 1u << (index % VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE);

    if (descriptor_group_batch.heap != heap)
        d3d12_desc_mark_group_mask(heap, group, mask, device);
    else
    {
        unsigned int slot = group & (VKD3D_DESCRIPTOR_GROUP_BATCH_SLOTS - 1u);

        if (descriptor_group_batch.mask[slot] && descriptor_group_batch.group[slot] != group)
        {
            uint32_t old_mask = descriptor_group_batch.mask[slot];

            descriptor_group_batch.mask[slot] = 0;
            d3d12_desc_mark_group_mask(heap, descriptor_group_batch.group[slot], old_mask, device);
        }
        descriptor_group_batch.group[slot] = group;
        descriptor_group_batch.mask[slot] |= mask;
    }
}

static void d3d12_desc_mark_as_modified(struct d3d12_desc *dst, struct d3d12_descriptor_heap *descriptor_heap,
        struct d3d12_device *device)
{
    unsigned int i, head;

    i = dst->index;
    head = __atomic_load_n(&descriptor_heap->dirty_list_head, __ATOMIC_RELAXED);

    /* Only one thread can swap the value away from zero. */
    if (!vkd3d_atomic_compare_exchange_u32(&dst->next, 0, (head << 1) | 1))
        return;
    /* Now it is safe to modify 'next' to another nonzero value if necessary. */
    while (!vkd3d_atomic_compare_exchange_u32(&descriptor_heap->dirty_list_head, head, i))
    {
        head = __atomic_load_n(&descriptor_heap->dirty_list_head, __ATOMIC_RELAXED);
        vkd3d_atomic_exchange_u32(&dst->next, (head << 1) | 1);
    }

    if (head == UINT_MAX)
        d3d12_device_notify_descriptor_write(device);
}

static inline void descriptor_heap_write_atomic(struct d3d12_descriptor_heap *descriptor_heap, struct d3d12_desc *dst,
        const struct d3d12_desc *src, struct d3d12_device *device)
{
    void *object = src->s.u.object;
    void *old;

    if (!descriptor_heap->use_vk_heaps)
    {
        d3d12_desc_replace(dst, object, device);
        return;
    }

    old = vkd3d_atomic_exchange_ptr(&dst->s.u.object, object);
    if (old == object)
    {
        d3d12_desc_release_old_immediate(old, device);
        return;
    }

    /* Publish the dirty mark before retiring a displaced view so a concurrent
     * flush that detaches old is guaranteed to publish the replacement too. */
    if (descriptor_heap->dirty_groups)
        d3d12_desc_mark_group_as_modified(descriptor_heap, dst->index, device);
    else if (!dst->next)
        d3d12_desc_mark_as_modified(dst, descriptor_heap, device);

    /* Even a buffer descriptor without a backing owner may still supply
     * pBufferInfo to a concurrent publisher. Keep every displaced payload. */
    if (old && descriptor_group_batch.heap == descriptor_heap)
    {
        descriptor_group_batch.displaced[descriptor_group_batch.displaced_count++] = old;
        if (descriptor_group_batch.displaced_count == VKD3D_DESCRIPTOR_GROUP_BATCH_DISPLACED)
            d3d12_desc_publish_group_batch();
    }
    else if (old)
    {
        d3d12_heap_push_displaced_views(descriptor_heap, &old, 1, device);
    }
}

void d3d12_desc_write_atomic(struct d3d12_desc *dst, const struct d3d12_desc *src,
        struct d3d12_device *device)
{
    descriptor_heap_write_atomic(d3d12_desc_get_descriptor_heap(dst), dst, src, device);
}

static void d3d12_desc_destroy(struct d3d12_desc *descriptor, struct d3d12_device *device)
{
    d3d12_desc_replace(descriptor, NULL, device);
}

static bool d3d12_desc_copy_shared_group(struct d3d12_descriptor_heap *dst_heap, struct d3d12_desc *dst,
        const struct d3d12_desc *src, unsigned int count, struct d3d12_device *device, uint32_t *mask,
        void **displaced, unsigned int *displaced_count)
{
    union d3d12_desc_object u;
    uint32_t changed = 0, remaining;
    unsigned int i, refs;
    void *common;

    if (count < 2 || !(common = __atomic_load_n(&src->s.u.object, __ATOMIC_ACQUIRE))
            || common != __atomic_load_n(&src[count - 1].s.u.object, __ATOMIC_ACQUIRE))
        return false;
    for (i = 0; i < count; ++i)
    {
        if (__atomic_load_n(&src[i].s.u.object, __ATOMIC_ACQUIRE) != common) return false;
        if (__atomic_load_n(&dst[i].s.u.object, __ATOMIC_ACQUIRE) != common) break;
    }
    if (i == count)
    {
        *mask = 0;
        return true;
    }

    if (!(u.object = d3d12_desc_get_object_ref(&src[i], device))) return false;
    for (; i < count; ++i)
    {
        if (__atomic_load_n(&src[i].s.u.object, __ATOMIC_ACQUIRE) != u.object)
        {
            vkd3d_view_decref(u.object, device);
            return false;
        }
        if (__atomic_load_n(&dst[i].s.u.object, __ATOMIC_ACQUIRE) != u.object)
            changed |= 1u << i;
    }

    /* Each changed slot takes a reference. The first acquisition keeps
     * the shared payload live while we sample the rest of the group. */
    if (__atomic_load_n(&u.header->refcount, __ATOMIC_RELAXED) != VKD3D_VIEW_REFCOUNT_IMMORTAL)
    {
        if (!(refs = vkd3d_popcount(changed))) vkd3d_view_decref(u.object, device);
        else if (refs > 1) vkd3d_atomic_add_fetch_u32(&u.header->refcount, refs - 1);
    }
    for (remaining = changed; remaining; remaining &= remaining - 1)
    {
        unsigned int bit = vkd3d_log2i(remaining & -remaining);
        void *old = vkd3d_atomic_exchange_ptr(&dst[bit].s.u.object, u.object);

        if (dst_heap->use_vk_heaps && old && old != u.object)
            displaced[(*displaced_count)++] = old;
        else
            d3d12_desc_release_old_immediate(old, device);
    }
    *mask = changed;
    return true;
}

void d3d12_desc_copy_range(struct d3d12_desc *dst, const struct d3d12_desc *src, unsigned int count,
        struct d3d12_descriptor_heap *dst_heap, struct d3d12_device *device)
{
    unsigned int i;

    if (!dst_heap->dirty_groups || count < 2)
    {
        for (i = 0; i < count; ++i)
        {
            void *old = __atomic_load_n(&dst[i].s.u.object, __ATOMIC_ACQUIRE);
            struct d3d12_desc tmp;

            if (old == __atomic_load_n(&src[i].s.u.object, __ATOMIC_ACQUIRE))
                continue;
            /* Overlap fetching the displaced header with taking the new
             * reference. Only the atomic exchange can transfer ownership. */
            if (old)
                __builtin_prefetch(old, 0);
            tmp.s.u.object = d3d12_desc_get_object_ref(&src[i], device);
            descriptor_heap_write_atomic(dst_heap, &dst[i], &tmp, device);
        }
        return;
    }

    /* Once this copy returns, a submit can flush all changed slots.
     * Claim the group's dirty bits after its destination objects are installed. */
    while (count)
    {
        void *displaced[VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE];
        unsigned int displaced_count = 0;
        unsigned int group_offset = dst->index % VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE;
        unsigned int length = min(count, VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE - group_offset);
        uint32_t mask = 0;

        if (!d3d12_desc_copy_shared_group(dst_heap, dst, src, length, device, &mask, displaced, &displaced_count))
        {
            for (i = 0; i < length; ++i)
            {
                void *new_obj, *old;

                if (__atomic_load_n(&dst[i].s.u.object, __ATOMIC_ACQUIRE)
                        == __atomic_load_n(&src[i].s.u.object, __ATOMIC_ACQUIRE))
                    continue;
                new_obj = d3d12_desc_get_object_ref(&src[i], device);
                old = vkd3d_atomic_exchange_ptr(&dst[i].s.u.object, new_obj);
                if (dst_heap->use_vk_heaps && old && old != new_obj)
                    displaced[displaced_count++] = old;
                else
                    d3d12_desc_release_old_immediate(old, device);
                if (old != new_obj)
                    mask |= 1u << i;
            }
        }
        if (mask)
            d3d12_desc_mark_group_mask(dst_heap, dst->index / VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE,
                    mask << group_offset, device);
        if (displaced_count)
            d3d12_heap_push_displaced_views(dst_heap, displaced, displaced_count, device);
        dst += length;
        src += length;
        count -= length;
    }
}

static VkDeviceSize vkd3d_get_required_texel_buffer_alignment(const struct d3d12_device *device,
        const struct vkd3d_format *format)
{
    const VkPhysicalDeviceTexelBufferAlignmentPropertiesEXT *properties;
    const struct vkd3d_vulkan_info *vk_info = &device->vk_info;
    VkDeviceSize alignment;

    if (vk_info->EXT_texel_buffer_alignment)
    {
        properties = &vk_info->texel_buffer_alignment_properties;

        alignment = max(properties->storageTexelBufferOffsetAlignmentBytes,
                properties->uniformTexelBufferOffsetAlignmentBytes);

        if (properties->storageTexelBufferOffsetSingleTexelAlignment
                && properties->uniformTexelBufferOffsetSingleTexelAlignment)
        {
            VKD3D_ASSERT(!vkd3d_format_is_compressed(format));
            return min(format->byte_count, alignment);
        }

        return alignment;
    }

    return vk_info->device_limits.minTexelBufferOffsetAlignment;
}

BOOL vkd3d_supports_raw_buffer_srv_range(ID3D12Device *iface, uint64_t offset, uint64_t size)
{
    const struct d3d12_device *device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    const struct vkd3d_format *format = vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);

    return format && !(offset % vkd3d_get_required_texel_buffer_alignment(device, format))
            && size && !(size % format->byte_count)
            && size / format->byte_count <= device->vk_info.device_limits.maxTexelBufferElements;
}

/* Buffer views: descriptors of the same buffer range are written over and over (a guest descriptor heap is
 * mirrored slot by slot), and creating and destroying a VkBufferView costs the driver an allocation each time.
 * A view whose last descriptor goes away is kept here for an identical view; a collision destroys the older one.
 * A buffer's kept views go before the buffer does (a later buffer can get the same handle). */
static inline unsigned int vkd3d_buffer_view_cache_hash(VkBuffer buffer, VkFormat format,
        VkDeviceSize offset, VkDeviceSize range)
{
    uint64_t k = ((uint64_t)buffer * 0x9e3779b97f4a7c15ull) ^ (offset * 0xc2b2ae3d27d4eb4full)
            ^ (range * 0x165667b19e3779f9ull) ^ ((uint64_t)format * 0x27d4eb2f165667c5ull);
    return (unsigned int)(k >> 40);
}

/* Cache entries stay in their lookup slots. Link the occupied slots so
 * retirement can dispose of exactly the views of that buffer. Zero is
 * the end of the chain. Callers hold buffer_view_cache_mutex. */
static void vkd3d_buffer_view_cache_unlink(struct vkd3d_buffer_view_cache_entry *entries,
        struct vkd3d_buffer_view_cache_entry *entry)
{
    if (entry->previous)
        entries[entry->previous - 1].next = entry->next;
    else if (entry->owner)
        entry->owner->cached_head = entry->next;
    if (entry->next)
        entries[entry->next - 1].previous = entry->previous;
    entry->view = VK_NULL_HANDLE;
}

static VkBufferView vkd3d_buffer_view_cache_take(struct d3d12_device *device, uint64_t serial, VkFormat format,
        VkDeviceSize offset, VkDeviceSize range)
{
    struct vkd3d_buffer_view_cache_entry *e;
    VkBufferView view = VK_NULL_HANDLE;

    if (!device->buffer_view_cache || !serial)
        return VK_NULL_HANDLE;
    e = &device->buffer_view_cache[vkd3d_buffer_view_cache_hash((VkBuffer)serial, format, offset, range)
            % VKD3D_BUFFER_VIEW_CACHE_SIZE];
    /* Lock-free miss pre-check avoids buffer_view_cache_mutex contention across recording threads. */
    if (!__atomic_load_n(&e->view, __ATOMIC_RELAXED)
            || __atomic_load_n(&e->serial, __ATOMIC_RELAXED) != serial)
        return VK_NULL_HANDLE;
    vkd3d_mutex_lock(&device->buffer_view_cache_mutex);
    if (e->view && e->serial == serial && e->format == format && e->offset == offset && e->range == range)
    {
        view = e->view;
        vkd3d_buffer_view_cache_unlink(device->buffer_view_cache, e);
    }
    vkd3d_mutex_unlock(&device->buffer_view_cache_mutex);
    return view;
}

static void bv_prof_note(int idx);
/* Keeps the view of a destroyed descriptor; false: the caller destroys it. */
static bool vkd3d_buffer_view_cache_put(struct d3d12_device *device, const struct vkd3d_view *view)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_buffer_view_owner *owner = view->v.info.buffer.owner;
    struct vkd3d_buffer_view_cache_entry *entries = device->buffer_view_cache;
    uint64_t serial = view->v.info.buffer.serial;
    struct vkd3d_buffer_view_cache_entry *e;
    VkBufferView old = VK_NULL_HANDLE;
    unsigned int slot;

    /* Backed null views are owned by the device and use reserved keys. */
    if (!entries || (!owner && serial < VKD3D_NULL_UAV_BUFFER_SERIAL))
        return false;
    slot = vkd3d_buffer_view_cache_hash((VkBuffer)serial,
            view->v.format->vk_format, view->v.info.buffer.offset, view->v.info.buffer.size)
            % VKD3D_BUFFER_VIEW_CACHE_SIZE;
    e = &entries[slot];
    vkd3d_mutex_lock(&device->buffer_view_cache_mutex);
    if (owner && owner->retired)
    {
        vkd3d_mutex_unlock(&device->buffer_view_cache_mutex);
        return false;
    }
    if ((old = e->view))
        vkd3d_buffer_view_cache_unlink(entries, e);
    *e = (struct vkd3d_buffer_view_cache_entry){.owner = owner, .format = view->v.format->vk_format,
            .offset = view->v.info.buffer.offset, .range = view->v.info.buffer.size, .view = view->v.u.vk_buffer_view,
            .serial = serial};
    if (owner)
    {
        if ((e->next = owner->cached_head))
            entries[e->next - 1].previous = slot + 1;
        owner->cached_head = slot + 1;
    }
    vkd3d_mutex_unlock(&device->buffer_view_cache_mutex);
    if (old)
    {
        bv_prof_note(1);
        VK_CALL(vkDestroyBufferView(device->vk_device, old, NULL));
    }
    return true;
}

static void vkd3d_flush_buffer_view_owner_cache(struct d3d12_device *device, struct vkd3d_buffer_view_owner *owner)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_buffer_view_cache_entry *entries = device->buffer_view_cache;

    if (!entries)
    {
        owner->retired = true;
        return;
    }
    vkd3d_mutex_lock(&device->buffer_view_cache_mutex);
    owner->retired = true;
    while (owner->cached_head)
    {
        struct vkd3d_buffer_view_cache_entry *e = &entries[owner->cached_head - 1];

        VK_CALL(vkDestroyBufferView(device->vk_device, e->view, NULL));
        vkd3d_buffer_view_cache_unlink(entries, e);
    }
    vkd3d_mutex_unlock(&device->buffer_view_cache_mutex);
}

void vkd3d_buffer_view_cache_cleanup(struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    unsigned int i;

    vkd3d_free(device->live_buffer_views);
    if (device->buffer_view_cache)
        for (i = 0; i < VKD3D_BUFFER_VIEW_CACHE_SIZE; ++i)
            if (device->buffer_view_cache[i].view)
                VK_CALL(vkDestroyBufferView(device->vk_device, device->buffer_view_cache[i].view, NULL));
    vkd3d_free(device->buffer_view_cache);
    device->buffer_view_cache = NULL;
    vkd3d_mutex_destroy(&device->buffer_view_cache_mutex);
}

static long long g_bv_stat[12]; /* 0:vkCreate 1:vkDestroy 2:cache_hit 3:same 4:trans 5:ret 6:live 7:raw 8:wide 9:typed 10:small(<256K) 11:uav */
static void bv_prof_note(int idx)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("XS_BV_PROF"); on = (e && e[0] == '1') ? 1 : 0; }
    if (!on) return;
    long long v = __atomic_add_fetch(&g_bv_stat[idx], 1, __ATOMIC_RELAXED);
    if (idx == 0 && (v & 0xffff) == 0)
        ERR("BV_PROF create=%lld destroy=%lld cache=%lld same=%lld ret=%lld live=%lld | raw=%lld wide=%lld typed=%lld small256k=%lld uav=%lld\n",
                g_bv_stat[0], g_bv_stat[1], g_bv_stat[2], g_bv_stat[3],
                g_bv_stat[5], g_bv_stat[6], g_bv_stat[7], g_bv_stat[8],
                g_bv_stat[9], g_bv_stat[10], g_bv_stat[11]);
}

static bool vkd3d_create_vk_buffer_view(struct d3d12_device *device, uint64_t serial,
        VkBuffer vk_buffer, const struct vkd3d_format *format,
        VkDeviceSize offset, VkDeviceSize range, VkBufferView *vk_view)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct VkBufferViewCreateInfo view_desc;
    VkDeviceSize alignment;
    VkResult vr;

    if (vkd3d_format_is_compressed(format))
    {
        WARN("Invalid format for buffer view %#x.\n", format->dxgi_format);
        return false;
    }

    alignment = vkd3d_get_required_texel_buffer_alignment(device, format);
    if (offset % alignment)
        FIXME("Offset %#"PRIx64" violates the required alignment %#"PRIx64".\n", offset, alignment);

    view_desc.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
    view_desc.pNext = NULL;
    view_desc.flags = 0;
    view_desc.buffer = vk_buffer;
    view_desc.format = format->vk_format;
    view_desc.offset = offset;
    view_desc.range = range;
    if ((*vk_view = vkd3d_buffer_view_cache_take(device, serial, format->vk_format, offset, range)))
    {
        bv_prof_note(2);
        return true;
    }
    bv_prof_note(0);
    if (format->dxgi_format == DXGI_FORMAT_R32_UINT) bv_prof_note(7);
    else if (format->dxgi_format == DXGI_FORMAT_R32G32B32A32_UINT) bv_prof_note(8);
    else bv_prof_note(9);
    if (range <= (256u * 1024u) - (offset % (256u * 1024u))) bv_prof_note(10);
    if ((vr = VK_CALL(vkCreateBufferView(device->vk_device, &view_desc, NULL, vk_view))) < 0)
        ERR("Failed to create Vulkan buffer view (buffer %#"PRIx64", format %u, offset %#"PRIx64
                ", range %#"PRIx64"), vr %d.\n", (uint64_t)vk_buffer, format->vk_format, offset, range, vr);
    return vr == VK_SUCCESS;
}

static struct vkd3d_buffer_view_owner *vkd3d_get_buffer_view_owner(struct d3d12_resource *resource)
{
    struct vkd3d_buffer_view_owner *owner, *existing = NULL;

    if (!resource || (resource->flags & VKD3D_RESOURCE_EXTERNAL) || !resource->u.vk_buffer
            || ((resource->flags & VKD3D_RESOURCE_COMPACT_BUFFER) && !resource->heap))
        return NULL;
    if ((owner = __atomic_load_n(&resource->buffer_view_owner, __ATOMIC_ACQUIRE)))
        return owner;
    if (!(owner = vkd3d_calloc(1, sizeof(*owner))))
        return NULL;
    owner->refcount = 1;
    owner->vk_buffer = resource->u.vk_buffer;
    owner->heap = resource->heap;
    if (__atomic_compare_exchange_n(&resource->buffer_view_owner, &existing, owner, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return owner;
    vkd3d_free(owner);
    return existing;
}

static bool vkd3d_create_buffer_view_with_counter(struct d3d12_device *device, uint32_t magic, VkBuffer vk_buffer,
        const struct vkd3d_format *format, VkDeviceSize offset, VkDeviceSize size, struct d3d12_resource *resource,
        struct vkd3d_view *counter_view, struct vkd3d_view **view)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_buffer_view_owner *owner = NULL;
    VkBufferView vk_view = VK_NULL_HANDLE;
    struct vkd3d_view *object;
    uint64_t serial = 0;

    if (resource)
        serial = d3d12_resource_get_buffer_view_serial(resource);
    else if (vk_buffer)
        serial = magic == VKD3D_DESCRIPTOR_MAGIC_UAV ? VKD3D_NULL_UAV_BUFFER_SERIAL : VKD3D_NULL_SRV_BUFFER_SERIAL;
    if (vk_buffer && !vkd3d_create_vk_buffer_view(device, serial, vk_buffer, format, offset, size, &vk_view))
        return false;

    if (!(object = vkd3d_view_create(magic, magic == VKD3D_DESCRIPTOR_MAGIC_UAV
            ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
            VKD3D_VIEW_TYPE_BUFFER, device)))
    {
        VK_CALL(vkDestroyBufferView(device->vk_device, vk_view, NULL));
        return false;
    }

    __atomic_store_n(&object->h.buffer_offset_key, (uint32_t)offset | 1u, __ATOMIC_RELAXED);
    object->v.u.vk_buffer_view = vk_view;
    object->v.format = format;
    object->v.info.buffer.offset = offset;
    object->v.info.buffer.size = size;
    object->v.info.buffer.vk_buffer = vk_buffer;
    object->v.info.buffer.serial = serial;
    if (vk_view && resource && !(resource->flags & VKD3D_RESOURCE_EXTERNAL))
    {
        owner = vkd3d_get_buffer_view_owner(resource);
        if (!vkd3d_buffer_view_owner_try_incref(owner))
        {
            WARN("Cannot retain backing for buffer view.\n");
            VK_CALL(vkDestroyBufferView(device->vk_device, vk_view, NULL));
            vkd3d_desc_object_cache_push(&device->view_desc_cache, object);
            return false;
        }
    }
    object->v.info.buffer.owner = owner;
    /* A weak lookup can acquire a recycled object as soon as its refcount
     * becomes nonzero. Transfer the counter reference before that point. */
    object->v.counter_view = counter_view;
    __atomic_store_n(&object->h.refcount, 1, __ATOMIC_RELEASE);
    *view = object;
    return true;
}

bool vkd3d_create_buffer_view(struct d3d12_device *device, uint32_t magic, VkBuffer vk_buffer,
        const struct vkd3d_format *format, VkDeviceSize offset, VkDeviceSize size, struct d3d12_resource *resource,
        struct vkd3d_view **view)
{
    return vkd3d_create_buffer_view_with_counter(device, magic, vk_buffer, format, offset, size, resource, NULL, view);
}

#define VKD3D_VIEW_RAW_BUFFER 0x1

/* Descriptor object storage remains allocated until device destruction.
 * Read the offset hint atomically because the slot may have released
 * and recycled its object. A possible match still needs a reference
 * and the exact view comparison. */
static inline bool vkd3d_buffer_view_may_match_offset(const struct vkd3d_desc_header *header, VkDeviceSize offset)
{
    return header && __atomic_load_n(&header->buffer_offset_key, __ATOMIC_RELAXED) == ((uint32_t)offset | 1u);
}

static inline bool vkd3d_buffer_view_matches(const struct vkd3d_view *view, const struct d3d12_resource *resource,
        uint32_t magic, const struct vkd3d_format *format, VkDeviceSize offset, VkDeviceSize size)
{
    return view->h.magic == magic && view->v.type == VKD3D_VIEW_TYPE_BUFFER && view->v.format == format
            && view->v.info.buffer.vk_buffer == resource->u.vk_buffer && view->v.info.buffer.offset == offset
            && view->v.info.buffer.size == size && view->v.info.buffer.serial == resource->view_serial
            && !view->v.counter_view;
}

static struct vkd3d_retained_buffer_views *vkd3d_try_retain_buffer_views(struct d3d12_resource *resource)
{
    struct d3d12_device *device = resource->device;
    struct vkd3d_retained_buffer_views *cache = NULL;

    /* Repeated misses on large buffers justify retaining view objects
     * beyond individual descriptor lifetimes. Limit the device cost. */
    if (__atomic_load_n(&device->retained_buffer_view_caches, __ATOMIC_RELAXED) >= VKD3D_RETAINED_VIEW_CACHE_LIMIT
            || __atomic_add_fetch(&resource->buffer_view_cache_misses, 1, __ATOMIC_RELAXED)
            % VKD3D_RETAINED_VIEW_CACHE_MISSES)
        return NULL;
    if (__atomic_add_fetch(&device->retained_buffer_view_caches, 1, __ATOMIC_RELAXED) <= VKD3D_RETAINED_VIEW_CACHE_LIMIT)
    {
        if ((cache = vkd3d_calloc(1, sizeof(*cache))))
        {
            struct vkd3d_retained_buffer_views *expected = NULL;

            if (__atomic_compare_exchange_n(&resource->retained_buffer_views, &expected, cache, false,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return cache;
            vkd3d_free(cache);
            cache = expected;
        }
    }
    __atomic_sub_fetch(&device->retained_buffer_view_caches, 1, __ATOMIC_RELAXED);
    return cache;
}

static bool vkd3d_use_retained_buffer_view(struct vkd3d_retained_buffer_views *cache, unsigned int hash,
        struct d3d12_resource *resource, uint32_t magic, const struct vkd3d_format *format,
        VkDeviceSize offset, VkDeviceSize size, struct vkd3d_view **view)
{
    struct d3d12_device *device = resource->device;
    struct vkd3d_view *created = NULL, *cur, **slot;
    uint32_t offset_key = (uint32_t)offset | 1u;
    unsigned int i, idx;

    /* Each entry owns a reference until replacement or buffer destruction.
     * A lookup must take its own reference before reading the view key. */
    for (i = 0; i < VKD3D_RETAINED_VIEW_CACHE_PROBES; ++i)
    {
        idx = (hash + i) % ARRAY_SIZE(cache->views);
        slot = &cache->views[idx];
        if (!(cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE)))
        {
            if (!created && !vkd3d_create_buffer_view(device, magic, resource->u.vk_buffer,
                    format, offset, size, resource, &created))
                return false;
            vkd3d_view_incref(created);
            if (__atomic_compare_exchange_n(slot, &cur, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            {
                __atomic_store_n(&cache->offset_keys[idx], offset_key, __ATOMIC_RELEASE);
                *view = created;
                return true;
            }
            vkd3d_view_decref(created, device);
        }
        if (__atomic_load_n(&cache->offset_keys[idx], __ATOMIC_RELAXED) == offset_key
                && vkd3d_buffer_view_may_match_offset(&cur->h, offset) && vkd3d_view_incref(cur))
        {
            if (vkd3d_buffer_view_matches(cur, resource, magic, format, offset, size))
            {
                if (created)
                    vkd3d_view_decref(created, device);
                *view = cur;
                return true;
            }
            vkd3d_view_decref(cur, device);
        }
    }
    if (!created && !vkd3d_create_buffer_view(device, magic, resource->u.vk_buffer,
            format, offset, size, resource, &created))
        return false;
    idx = hash % ARRAY_SIZE(cache->views);
    slot = &cache->views[idx];
    vkd3d_view_incref(created);
    cur = __atomic_exchange_n(slot, created, __ATOMIC_ACQ_REL);
    __atomic_store_n(&cache->offset_keys[idx], offset_key, __ATOMIC_RELEASE);
    vkd3d_view_decref(cur, device);
    *view = created;
    return true;
}

void vkd3d_enable_transient_buffer_srv_cache(ID3D12Resource *iface)
{
    struct vkd3d_transient_srv_cache *cache, *existing = NULL;
    struct d3d12_resource *resource;
    unsigned int i;

    if (!iface || iface->lpVtbl != (const ID3D12ResourceVtbl *)&d3d12_resource_vtbl) return;
    resource = impl_from_ID3D12Resource2((ID3D12Resource2 *)iface);
    if (!d3d12_resource_is_buffer(resource) || (resource->flags & VKD3D_RESOURCE_EXTERNAL)
            || __atomic_load_n(&resource->transient_srv_cache, __ATOMIC_ACQUIRE)) return;
    if (!(cache = vkd3d_calloc(1, sizeof(*cache)))) return;

    for (i = 0; i < VKD3D_TRANSIENT_SRV_CACHE_STRIPES; ++i)
        vkd3d_mutex_init(&cache->mutex[i]);
    if (!__atomic_compare_exchange_n(&resource->transient_srv_cache, &existing, cache, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        for (i = 0; i < VKD3D_TRANSIENT_SRV_CACHE_STRIPES; ++i)
            vkd3d_mutex_destroy(&cache->mutex[i]);
        vkd3d_free(cache);
    }
}

/* Scarlett's upload ring allocates at 256-byte offsets. The buffer view
 * describes the offset and extent regardless of which guest bytes now
 * occupy the ring slot. The cache and each descriptor own separate refs. */
static bool vkd3d_create_transient_buffer_srv(struct d3d12_device *device, struct d3d12_resource *resource,
        struct vkd3d_transient_srv_cache *cache, const struct vkd3d_format *format, VkDeviceSize offset,
        VkDeviceSize size, struct vkd3d_view **view)
{
    unsigned int slot = (offset >> 8) % ARRAY_SIZE(cache->views);
    struct vkd3d_mutex *stripe = &cache->mutex[slot & (VKD3D_TRANSIENT_SRV_CACHE_STRIPES - 1u)];
    struct vkd3d_view *old, *created = NULL;
    uint32_t offset_key = (uint32_t)offset | 1u;

    /* As with a descriptor read, the view pool keeps object storage live.
     * Recheck the slot after taking a reference in case it was recycled. */
    if (__atomic_load_n(&cache->offset_keys[slot], __ATOMIC_RELAXED) == offset_key
            && (old = __atomic_load_n(&cache->views[slot], __ATOMIC_ACQUIRE))
            && vkd3d_buffer_view_may_match_offset(&old->h, offset) && vkd3d_view_incref(old))
    {
        if (old == __atomic_load_n(&cache->views[slot], __ATOMIC_ACQUIRE)
                && old->v.info.buffer.offset == offset && old->v.info.buffer.size == size)
        {
            *view = old;
            return true;
        }
        vkd3d_view_decref(old, device);
    }
    if (!vkd3d_create_buffer_view(device, VKD3D_DESCRIPTOR_MAGIC_SRV, resource->u.vk_buffer,
            format, offset, size, resource, &created))
        return false;
    vkd3d_mutex_lock(stripe);
    old = __atomic_load_n(&cache->views[slot], __ATOMIC_RELAXED);
    if (old && old->v.info.buffer.offset == offset && old->v.info.buffer.size == size)
    {
        vkd3d_view_incref(old);
        *view = old;
        vkd3d_mutex_unlock(stripe);
        vkd3d_view_decref(created, device);
        return true;
    }
    vkd3d_view_incref(created);
    __atomic_store_n(&cache->views[slot], created, __ATOMIC_RELEASE);
    __atomic_store_n(&cache->offset_keys[slot], offset_key, __ATOMIC_RELEASE);
    vkd3d_mutex_unlock(stripe);
    if (old) vkd3d_view_decref(old, device);
    *view = created;
    return true;
}

uint64_t d3d12_resource_get_buffer_view_serial(struct d3d12_resource *resource)
{
    static uint64_t next_serial;
    uint64_t serial, expected = 0;

    if ((serial = __atomic_load_n(&resource->view_serial, __ATOMIC_RELAXED)))
        return serial;
    serial = __atomic_add_fetch(&next_serial, 1, __ATOMIC_RELAXED);
    if (!__atomic_compare_exchange_n(&resource->view_serial, &expected, serial, false,
            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return expected;
    return serial;
}

static bool vkd3d_create_buffer_view_for_resource(struct d3d12_device *device,
        uint32_t magic, struct d3d12_resource *resource, DXGI_FORMAT view_format,
        unsigned int offset, unsigned int size, unsigned int structure_stride,
        unsigned int flags, const struct d3d12_desc *dst, struct vkd3d_view *counter_view, struct vkd3d_view **view)
{
    struct vkd3d_transient_srv_cache *transient_cache;
    const struct vkd3d_format *format;
    VkDeviceSize element_size;

    if (view_format == DXGI_FORMAT_R32_TYPELESS && (flags & VKD3D_VIEW_RAW_BUFFER))
    {
        format = vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);
        element_size = format->byte_count;
    }
    else if (view_format == DXGI_FORMAT_UNKNOWN && structure_stride)
    {
        format = vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);
        element_size = structure_stride;
    }
    else if ((format = vkd3d_format_from_d3d12_resource_desc(device, &resource->desc, view_format)))
    {
        /* TODO: if view_format is DXGI_FORMAT_UNKNOWN, this is always 1, which
         * may not match driver behaviour (return false?). */
        element_size = format->byte_count;
    }
    else
    {
        WARN("Failed to find format for %#x.\n", resource->desc.Format);
        return false;
    }

    VKD3D_ASSERT(d3d12_resource_is_buffer(resource));

    {
        /* Clamp views that extend past the buffer (VUID-VkBufferViewCreateInfo-offset-00925/00931, range-00928);
         * fully out-of-range views become null views (reads 0 with robustness2). */
        VkDeviceSize byte_off = offset * element_size, byte_size = size * element_size, width = resource->desc.Width;
        VkDeviceSize texel = format->byte_count ? format->byte_count : 4;
        if (byte_off >= width)
            byte_size = 0;
        else if (byte_size > width - byte_off)
            byte_size = (width - byte_off) / texel * texel;
        if (!byte_size)
            return vkd3d_create_buffer_view_with_counter(device, magic, VK_NULL_HANDLE, format, 0, 0,
                    NULL, counter_view, view);
        byte_off += resource->buffer_offset;
        /* An ordinary view cache hit cannot stand in for a counter-bearing UAV. */
        if (counter_view)
            return vkd3d_create_buffer_view_with_counter(device, magic, resource->u.vk_buffer,
                    format, byte_off, byte_size, resource, counter_view, view);
        d3d12_resource_get_buffer_view_serial(resource);
        /* The descriptor being written already holds this very view (the same descriptor written again):
         * keep it. The serial tells this resource's buffer from a later one with the same handle. */
        if (dst && vkd3d_buffer_view_may_match_offset(__atomic_load_n(&dst->s.u.header, __ATOMIC_ACQUIRE), byte_off))
        {
            void *object = d3d12_desc_get_object_ref(dst, device);
            struct vkd3d_view *cur = object;
            if (cur && vkd3d_buffer_view_matches(cur, resource, magic, format, byte_off, byte_size))
            {
                bv_prof_note(3);
                *view = cur;
                return true;
            }
            if (object)
                vkd3d_view_decref(object, device);
        }
        if (magic == VKD3D_DESCRIPTOR_MAGIC_SRV && view_format == DXGI_FORMAT_R32_TYPELESS
                && (flags & VKD3D_VIEW_RAW_BUFFER) && !(byte_off % 256)
                && (transient_cache = __atomic_load_n(&resource->transient_srv_cache, __ATOMIC_ACQUIRE)))
            return vkd3d_create_transient_buffer_srv(device, resource, transient_cache, format, byte_off, byte_size, view);
        /* These weak pointers only address the owning device's object
         * pool. Take a reference and compare the complete key because a
         * released view can be recycled. UAV counters use separate objects. */
        if (dst)
        {
            const bool can_retain = width >= VKD3D_RETAINED_VIEW_CACHE_MIN_SIZE
                    && !(resource->flags & VKD3D_RESOURCE_EXTERNAL);
            struct vkd3d_retained_buffer_views *cache = NULL;
            struct vkd3d_view **slot = NULL, *cur;
            unsigned int hash;

            hash = vkd3d_buffer_view_cache_hash((VkBuffer)resource->view_serial,
                    format->vk_format, byte_off, byte_size) ^ (magic & 1);
            if (can_retain && (cache = __atomic_load_n(&resource->retained_buffer_views, __ATOMIC_ACQUIRE)))
            {
                bv_prof_note(5);
                return vkd3d_use_retained_buffer_view(cache, hash, resource, magic, format, byte_off, byte_size, view);
            }

            if (device->live_buffer_views)
            {
                slot = &device->live_buffer_views[hash % VKD3D_BUFFER_VIEW_CACHE_SIZE];
                cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
                if (cur && vkd3d_view_incref(cur))
                {
                    if (vkd3d_buffer_view_matches(cur, resource, magic, format, byte_off, byte_size))
                    {
                        bv_prof_note(6);
                        *view = cur;
                        return true;
                    }
                    vkd3d_view_decref(cur, device);
                }
            }
            if (can_retain && (cache = vkd3d_try_retain_buffer_views(resource)))
                return vkd3d_use_retained_buffer_view(cache, hash, resource, magic, format, byte_off, byte_size, view);
            if (!vkd3d_create_buffer_view(device, magic, resource->u.vk_buffer, format,
                    byte_off, byte_size, resource, view))
                return false;
            if (slot)
                __atomic_store_n(slot, *view, __ATOMIC_RELEASE);
            return true;
        }
        return vkd3d_create_buffer_view(device, magic, resource->u.vk_buffer,
                format, byte_off, byte_size, resource, view);
    }
}

static void vkd3d_set_view_swizzle_for_format(VkComponentMapping *components,
        const struct vkd3d_format *format, bool allowed_swizzle)
{
    components->r = VK_COMPONENT_SWIZZLE_R;
    components->g = VK_COMPONENT_SWIZZLE_G;
    components->b = VK_COMPONENT_SWIZZLE_B;
    components->a = VK_COMPONENT_SWIZZLE_A;

    if (format->vk_aspect_mask == VK_IMAGE_ASPECT_STENCIL_BIT)
    {
        if (allowed_swizzle)
        {
            components->r = VK_COMPONENT_SWIZZLE_ZERO;
            components->g = VK_COMPONENT_SWIZZLE_R;
            components->b = VK_COMPONENT_SWIZZLE_ZERO;
            components->a = VK_COMPONENT_SWIZZLE_ZERO;
        }
        else
        {
            FIXME("Stencil swizzle is not supported for format %#x.\n",
                    format->dxgi_format);
        }
    }

    if (format->dxgi_format == DXGI_FORMAT_A8_UNORM)
    {
        if (allowed_swizzle)
        {
            components->r = VK_COMPONENT_SWIZZLE_ZERO;
            components->g = VK_COMPONENT_SWIZZLE_ZERO;
            components->b = VK_COMPONENT_SWIZZLE_ZERO;
            components->a = VK_COMPONENT_SWIZZLE_R;
        }
        else
        {
            FIXME("Alpha swizzle is not supported.\n");
        }
    }

    if (format->dxgi_format == DXGI_FORMAT_B8G8R8X8_UNORM
            || format->dxgi_format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
    {
        if (allowed_swizzle)
        {
            components->r = VK_COMPONENT_SWIZZLE_R;
            components->g = VK_COMPONENT_SWIZZLE_G;
            components->b = VK_COMPONENT_SWIZZLE_B;
            components->a = VK_COMPONENT_SWIZZLE_ONE;
        }
        else
        {
            FIXME("B8G8R8X8 swizzle is not supported.\n");
        }
    }
}

static VkComponentSwizzle vk_component_swizzle_from_d3d12(unsigned int component_mapping,
        unsigned int component_index)
{
    D3D12_SHADER_COMPONENT_MAPPING mapping
            = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(component_index, component_mapping);

    switch (mapping)
    {
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0:
            return VK_COMPONENT_SWIZZLE_R;
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1:
            return VK_COMPONENT_SWIZZLE_G;
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2:
            return VK_COMPONENT_SWIZZLE_B;
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3:
            return VK_COMPONENT_SWIZZLE_A;
        case D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0:
            return VK_COMPONENT_SWIZZLE_ZERO;
        case D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1:
            return VK_COMPONENT_SWIZZLE_ONE;
    }

    FIXME("Invalid component mapping %#x.\n", mapping);
    return VK_COMPONENT_SWIZZLE_IDENTITY;
}

static void vk_component_mapping_from_d3d12(VkComponentMapping *components,
        unsigned int component_mapping)
{
    components->r = vk_component_swizzle_from_d3d12(component_mapping, 0);
    components->g = vk_component_swizzle_from_d3d12(component_mapping, 1);
    components->b = vk_component_swizzle_from_d3d12(component_mapping, 2);
    components->a = vk_component_swizzle_from_d3d12(component_mapping, 3);
}

static VkComponentSwizzle swizzle_vk_component(const VkComponentMapping *components,
        VkComponentSwizzle component, VkComponentSwizzle swizzle)
{
    switch (swizzle)
    {
        case VK_COMPONENT_SWIZZLE_IDENTITY:
            break;

        case VK_COMPONENT_SWIZZLE_R:
            component = components->r;
            break;

        case VK_COMPONENT_SWIZZLE_G:
            component = components->g;
            break;

        case VK_COMPONENT_SWIZZLE_B:
            component = components->b;
            break;

        case VK_COMPONENT_SWIZZLE_A:
            component = components->a;
            break;

        case VK_COMPONENT_SWIZZLE_ONE:
        case VK_COMPONENT_SWIZZLE_ZERO:
            component = swizzle;
            break;

        default:
            FIXME("Invalid component swizzle %#x.\n", swizzle);
            break;
    }

    VKD3D_ASSERT(component != VK_COMPONENT_SWIZZLE_IDENTITY);
    return component;
}

static void vk_component_mapping_compose(VkComponentMapping *dst, const VkComponentMapping *b)
{
    const VkComponentMapping a = *dst;

    dst->r = swizzle_vk_component(&a, a.r, b->r);
    dst->g = swizzle_vk_component(&a, a.g, b->g);
    dst->b = swizzle_vk_component(&a, a.b, b->b);
    dst->a = swizzle_vk_component(&a, a.a, b->a);
}

static bool init_default_texture_view_desc(struct vkd3d_texture_view_desc *desc,
        struct d3d12_resource *resource, DXGI_FORMAT view_format)
{
    const struct d3d12_device *device = resource->device;

    if (view_format == resource->desc.Format)
    {
        desc->format = resource->format;
    }
    else if (!(desc->format = vkd3d_format_from_d3d12_resource_desc(device, &resource->desc, view_format)))
    {
        const struct vkd3d_format *vf = view_format ? vkd3d_get_format(device, view_format, false) : NULL;
        if (vf && resource->format && vf->byte_count == resource->format->byte_count)
        {
            desc->format = vf;
        }
        else
        {
            FIXME("Failed to find format (resource format %#x, view format %#x).\n",
                    resource->desc.Format, view_format);
            return false;
        }
    }

    desc->miplevel_idx = 0;
    desc->miplevel_count = 1;
    desc->layer_idx = 0;
    desc->layer_count = d3d12_resource_desc_get_layer_count(&resource->desc);
    desc->vk_image_aspect = desc->format->vk_aspect_mask;

    switch (resource->desc.Dimension)
    {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            desc->view_type = resource->desc.DepthOrArraySize > 1
                    ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
            break;

        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            desc->view_type = resource->desc.DepthOrArraySize > 1
                    ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            break;

        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            desc->view_type = VK_IMAGE_VIEW_TYPE_3D;
            desc->layer_count = 1;
            break;

        default:
            FIXME("Resource dimension %#x not implemented.\n", resource->desc.Dimension);
            return false;
    }

    desc->components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
    desc->components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
    desc->components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
    desc->components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
    desc->allowed_swizzle = false;
    desc->usage = 0;
    return true;
}

static void vkd3d_texture_view_desc_normalise(struct vkd3d_texture_view_desc *desc,
        const D3D12_RESOURCE_DESC1 *resource_desc)
{
    unsigned int max_layer_count;

    if (resource_desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        if (desc->view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)
            max_layer_count = max(1, resource_desc->DepthOrArraySize >> desc->miplevel_idx);
        else
            max_layer_count = 1;
    }
    else
    {
        max_layer_count = resource_desc->DepthOrArraySize;
    }

    if (desc->layer_idx >= max_layer_count)
    {
        WARN("Layer index %u exceeds maximum available layer %u.\n", desc->layer_idx, max_layer_count - 1);
        desc->layer_count = 1;
        return;
    }

    max_layer_count -= desc->layer_idx;
    if (desc->layer_count <= max_layer_count)
        return;

    if (desc->layer_count != UINT_MAX)
        WARN("Layer count %u exceeds maximum %u.\n", desc->layer_count, max_layer_count);
    desc->layer_count = max_layer_count;
}

static struct vkd3d_image_view_owner *vkd3d_get_image_view_owner(struct d3d12_resource *resource)
{
    struct vkd3d_image_view_owner *owner, *existing = NULL;

    if (!resource || (resource->flags & VKD3D_RESOURCE_EXTERNAL) || !resource->u.vk_image)
        return NULL;
    if ((owner = __atomic_load_n(&resource->image_view_owner, __ATOMIC_ACQUIRE)))
        return owner;
    if (!(owner = vkd3d_calloc(1, sizeof(*owner))))
        return NULL;
    owner->refcount = 1;
    owner->vk_image = resource->u.vk_image;
    owner->heap = resource->heap;
    if (__atomic_compare_exchange_n(&resource->image_view_owner, &existing, owner, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return owner;
    vkd3d_free(owner);
    return existing;
}

static bool vkd3d_create_texture_view_with_owner(struct d3d12_device *device, uint32_t magic, VkImage vk_image,
        struct vkd3d_image_view_owner *owner, const struct vkd3d_texture_view_desc *desc, struct vkd3d_view **view)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    const struct vkd3d_format *format = desc->format;
    VkImageViewUsageCreateInfoKHR usage_desc;
    struct VkImageViewCreateInfo view_desc;
    VkImageView vk_view = VK_NULL_HANDLE;
    struct vkd3d_view *object;
    VkResult vr;

    if (vk_image)
    {
        view_desc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_desc.pNext = &usage_desc;
        view_desc.flags = 0;
        view_desc.image = vk_image;
        view_desc.viewType = desc->view_type;
        view_desc.format = format->vk_format;
        vkd3d_set_view_swizzle_for_format(&view_desc.components, format, desc->allowed_swizzle);
        if (desc->allowed_swizzle)
            vk_component_mapping_compose(&view_desc.components, &desc->components);
        view_desc.subresourceRange.aspectMask = desc->vk_image_aspect;
        view_desc.subresourceRange.baseMipLevel = desc->miplevel_idx;
        view_desc.subresourceRange.levelCount = desc->miplevel_count;
        view_desc.subresourceRange.baseArrayLayer = desc->layer_idx;
        view_desc.subresourceRange.layerCount = desc->layer_count;

        usage_desc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        usage_desc.pNext = NULL;
        usage_desc.usage = desc->usage;

        if ((vr = VK_CALL(vkCreateImageView(device->vk_device, &view_desc, NULL, &vk_view))) < 0)
        {
            WARN("Failed to create Vulkan image view, vr %d (vk_fmt %u dxgi_fmt %#x usage %#x type %u).\n",
                    vr, view_desc.format, format->dxgi_format, desc->usage, desc->view_type);
            return false;
        }
    }

    if (!(object = vkd3d_view_create(magic, magic == VKD3D_DESCRIPTOR_MAGIC_UAV ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
            : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VKD3D_VIEW_TYPE_IMAGE, device)))
    {
        VK_CALL(vkDestroyImageView(device->vk_device, vk_view, NULL));
        return false;
    }

    if (owner)
        vkd3d_atomic_increment_u32(&owner->refcount);
    object->v.u.vk_image_view = vk_view;
    object->v.format = format;
    object->v.info.texture.vk_view_type = desc->view_type;
    object->v.info.texture.miplevel_idx = desc->miplevel_idx;
    object->v.info.texture.layer_idx = desc->layer_idx;
    object->v.info.texture.layer_count = desc->layer_count;
    object->v.info.texture.packed_b5 = false;
    object->v.info.texture.owner = owner;
    __atomic_store_n(&object->h.refcount, 1, __ATOMIC_RELEASE);
    *view = object;
    return true;
}

bool vkd3d_create_texture_view(struct d3d12_device *device, uint32_t magic, VkImage vk_image,
        const struct vkd3d_texture_view_desc *desc, struct vkd3d_view **view)
{
    return vkd3d_create_texture_view_with_owner(device, magic, vk_image, NULL, desc, view);
}

static bool vkd3d_create_resource_texture_view(struct d3d12_device *device, struct d3d12_resource *resource,
        uint32_t magic, const struct vkd3d_texture_view_desc *desc, struct vkd3d_view **view)
{
    struct vkd3d_image_view_owner *owner = NULL;

    if (!(resource->flags & VKD3D_RESOURCE_EXTERNAL) && resource->u.vk_image
            && !(owner = vkd3d_get_image_view_owner(resource)))
        return false;
    return vkd3d_create_texture_view_with_owner(device, magic, resource->u.vk_image, owner, desc, view);
}

void vkd3d_begin_cbuffer_batch(struct d3d12_device *device)
{
    /* The device owns all recycled objects. A later device may occupy
     * the same address, but has a distinct object cache id. */
    if (cbuffer_batch.id != device->cbuffer_desc_cache.id)
    {
        memset(cbuffer_batch.entries, 0, sizeof(cbuffer_batch.entries));
        cbuffer_batch.id = device->cbuffer_desc_cache.id;
    }
    cbuffer_batch.device = device;
}

void vkd3d_end_cbuffer_batch(void)
{
    d3d12_desc_release_replaced();
    cbuffer_batch.device = NULL;
}

static struct vkd3d_cbuffer_desc *vkd3d_get_buffer_desc(struct d3d12_device *device,
        struct d3d12_resource *resource, const VkDescriptorBufferInfo *info,
        uint32_t magic, VkDescriptorType type, uint8_t ssbo_pad)
{
    bool want_owner = resource && info->buffer == resource->u.vk_buffer
            && !resource->transient_srv_cache && !(resource->flags & VKD3D_RESOURCE_EXTERNAL);
    struct vkd3d_buffer_view_owner *owner = NULL;
    struct cbuffer_batch_entry *entry = NULL;
    struct vkd3d_cbuffer_desc *desc;
    uint64_t key = 0, serial = 0;

    if (want_owner)
        owner = vkd3d_get_buffer_view_owner(resource);

    if (device == cbuffer_batch.device)
    {
        /* Reusing a Vulkan handle must still dirty the destination slot
         * when the resource behind it has changed. */
        if (resource) serial = d3d12_resource_get_buffer_view_serial(resource);
        key = serial ^ (info->offset >> 4) ^ (info->range << 9)
                ^ ((uint64_t)type << 56) ^ ((uint64_t)ssbo_pad << 52);
        entry = &cbuffer_batch.entries[(key * UINT64_C(0x9e3779b97f4a7c15)) >> 56];

        /* As in d3d12_desc_get_object_ref(), the storage stays valid but
         * a slot may have dropped the last reference. Pin before reading
         * the payload and check every field in case it was recycled. */
        if (entry->key == key && (desc = entry->desc) && vkd3d_view_incref(desc))
        {
            if (desc->serial == serial && desc->h.vk_descriptor_type == type && desc->h.magic == magic
                    && desc->ssbo_pad == ssbo_pad && desc->vk_cbv_info.buffer == info->buffer
                    && desc->vk_cbv_info.offset == info->offset && desc->vk_cbv_info.range == info->range
                    && __atomic_load_n(&desc->owner, __ATOMIC_ACQUIRE) == owner)
                return desc;
            vkd3d_view_decref(desc, device);
        }
    }

    if (!(desc = vkd3d_buffer_desc_create(device, magic, type))) return NULL;
    if (owner && !vkd3d_buffer_view_owner_try_incref(owner))
        owner = NULL;
    desc->vk_cbv_info = *info;
    desc->ssbo_pad = ssbo_pad;
    desc->serial = serial;
    __atomic_store_n(&desc->owner, owner, __ATOMIC_RELAXED);
    /* Publish the entire immutable payload to weak readers. */
    __atomic_store_n(&desc->h.refcount, 1, __ATOMIC_RELEASE);
    if (entry)
    {
        entry->key = key;
        entry->desc = desc;
    }
    return desc;
}

void d3d12_desc_create_cbv(struct d3d12_desc *descriptor,
        struct d3d12_device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc)
{
    VkDescriptorBufferInfo buffer_info;
    struct d3d12_resource *resource = NULL;
    static const D3D12_CONSTANT_BUFFER_VIEW_DESC null_desc;

    /* A NULL desc creates a null CBV in D3D12; leaving the descriptor untouched keeps stale (possibly freed or
     * differently typed) contents that the GPU then dereferences. */
    if (!desc)
        desc = &null_desc;

    if (desc->SizeInBytes & (D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1))
    {
        WARN("Size is not %u bytes aligned.\n", D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        return;
    }

    if (desc->BufferLocation)
    {
        resource = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, desc->BufferLocation);
        buffer_info.buffer = resource->u.vk_buffer;
        buffer_info.offset = desc->BufferLocation - resource->gpu_address;
        buffer_info.range = min(desc->SizeInBytes, resource->desc.Width - buffer_info.offset);
        buffer_info.offset += resource->buffer_offset;
    }
    else
    {
        /* NULL descriptor */
        buffer_info.buffer = device->null_resources.vk_buffer;
        buffer_info.offset = 0;
        buffer_info.range = VK_WHOLE_SIZE;
    }

    if (!(descriptor->s.u.cb_desc = vkd3d_get_buffer_desc(device, resource, &buffer_info,
            VKD3D_DESCRIPTOR_MAGIC_CBV, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0)))
        ERR("Failed to allocate descriptor object.\n");
}

static unsigned int vkd3d_view_flags_from_d3d12_buffer_srv_flags(D3D12_BUFFER_SRV_FLAGS flags)
{
    if (flags == D3D12_BUFFER_SRV_FLAG_RAW)
        return VKD3D_VIEW_RAW_BUFFER;
    if (flags)
        FIXME("Unhandled buffer SRV flags %#x.\n", flags);
    return 0;
}

static void vkd3d_create_null_srv(struct d3d12_desc *descriptor,
        struct d3d12_device *device, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
{
    struct vkd3d_null_resources *null_resources = &device->null_resources;
    struct vkd3d_texture_view_desc vkd3d_desc;
    VkImage vk_image;

    if (!desc)
    {
        WARN("D3D12_SHADER_RESOURCE_VIEW_DESC is required for NULL view.\n");
        return;
    }

    switch (desc->ViewDimension)
    {
        case D3D12_SRV_DIMENSION_BUFFER:
            if (!device->vk_info.EXT_robustness2)
                WARN("Creating NULL buffer SRV %#x.\n", desc->Format);

            vkd3d_create_buffer_view(device, VKD3D_DESCRIPTOR_MAGIC_SRV, null_resources->vk_buffer,
                    vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false),
                    0, VKD3D_NULL_BUFFER_SIZE, NULL, &descriptor->s.u.view);
            return;

        case D3D12_SRV_DIMENSION_TEXTURE2D:
            vk_image = null_resources->vk_2d_image;
            vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            vk_image = null_resources->vk_2d_image;
            vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            break;

        default:
            if (device->vk_info.EXT_robustness2)
            {
                vk_image = VK_NULL_HANDLE;
                /* view_type is not used for Vulkan null descriptors, but make it valid. */
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
                break;
            }
            FIXME("Unhandled view dimension %#x.\n", desc->ViewDimension);
            return;
    }

    if (!device->vk_info.EXT_robustness2)
        WARN("Creating NULL SRV %#x.\n", desc->ViewDimension);

    vkd3d_desc.format = vkd3d_get_format(device, VKD3D_NULL_VIEW_FORMAT, false);
    vkd3d_desc.miplevel_idx = 0;
    vkd3d_desc.miplevel_count = 1;
    vkd3d_desc.layer_idx = 0;
    vkd3d_desc.layer_count = 1;
    vkd3d_desc.vk_image_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    vkd3d_desc.components.r = VK_COMPONENT_SWIZZLE_ZERO;
    vkd3d_desc.components.g = VK_COMPONENT_SWIZZLE_ZERO;
    vkd3d_desc.components.b = VK_COMPONENT_SWIZZLE_ZERO;
    vkd3d_desc.components.a = VK_COMPONENT_SWIZZLE_ZERO;
    vkd3d_desc.allowed_swizzle = true;
    vkd3d_desc.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

    vkd3d_create_texture_view(device, VKD3D_DESCRIPTOR_MAGIC_SRV, vk_image, &vkd3d_desc, &descriptor->s.u.view);
}

static void vkd3d_create_buffer_srv(struct d3d12_desc *descriptor,
        struct d3d12_device *device, struct d3d12_resource *resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, const struct d3d12_desc *dst)
{
    unsigned int flags;

    if (!desc)
    {
        FIXME("Default SRV views not supported.\n");
        return;
    }

    if (desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
    {
        WARN("Unexpected view dimension %#x.\n", desc->ViewDimension);
        return;
    }

    flags = vkd3d_view_flags_from_d3d12_buffer_srv_flags(desc->u.Buffer.Flags);
    vkd3d_create_buffer_view_for_resource(device, VKD3D_DESCRIPTOR_MAGIC_SRV, resource, desc->Format,
            desc->u.Buffer.FirstElement, desc->u.Buffer.NumElements,
            desc->u.Buffer.StructureByteStride, flags, dst, NULL, &descriptor->s.u.view);
}

BOOL CDECL vkd3d_scarlett_create_wide_buffer_srv(ID3D12Device *iface, ID3D12Resource *resource_iface,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination)
{
    struct d3d12_device *device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    struct d3d12_resource *resource = unsafe_impl_from_ID3D12Resource(resource_iface);
    const struct vkd3d_format *format = vkd3d_get_format(device, DXGI_FORMAT_R32G32B32A32_UINT, false);
    struct d3d12_desc tmp = {0};

    /* Check the same effective offset used by the ordinary view factory,
     * including the start of a sparse placed buffer within its first tile. */
    if (!resource || !d3d12_resource_is_buffer(resource) || !format || (offset & 15) || (size & 15)
            || !size || offset / 4 > UINT32_MAX || offset >= resource->desc.Width || size > resource->desc.Width - offset
            || size / 16 > device->vk_info.device_limits.maxTexelBufferElements
            || (offset + resource->buffer_offset) % vkd3d_get_required_texel_buffer_alignment(device, format))
        return FALSE;
    if (device->vk_info.scarlett_robust_texel_reads)
    {
        const struct vkd3d_format *raw = vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);

        /* The native bounds path needs both views over the same byte range. */
        if (!raw || size / 4 > device->vk_info.device_limits.maxTexelBufferElements
                || (offset + resource->buffer_offset) % vkd3d_get_required_texel_buffer_alignment(device, raw))
            return FALSE;
    }
    if (!vkd3d_create_buffer_view_for_resource(device, VKD3D_DESCRIPTOR_MAGIC_SRV, resource, format->dxgi_format,
            offset / 16, size / 16, 0, 0, NULL, NULL, &tmp.s.u.view))
        return FALSE;
    d3d12_desc_write_atomic(d3d12_desc_from_cpu_handle(destination), &tmp, device);
    return TRUE;
}

BOOL CDECL vkd3d_scarlett_raw_window_srv(ID3D12Device *iface, ID3D12Resource *resource_iface,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination)
{
    struct d3d12_device *device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    struct d3d12_resource *resource = unsafe_impl_from_ID3D12Resource(resource_iface);
    struct d3d12_desc tmp = {0};
    struct d3d12_desc *dst;

    if (!device->use_vk_heaps || !device->vk_info.scarlett_robust_texel_reads)
        return FALSE;
    if (!resource_iface)
        return vkd3d_supports_raw_buffer_srv_range(iface, offset, size);
    if (!destination.ptr) return FALSE;
    dst = d3d12_desc_from_cpu_handle(destination);

    /* A window must be completely backed, and the draw can select only
     * coordinates inside the original view or the robust OOB coordinate. */
    if (!d3d12_desc_get_descriptor_heap(dst)->use_vk_heaps || !resource || !resource->heap
            || !d3d12_resource_is_buffer(resource) || resource->device != device
            || (resource->flags & (VKD3D_RESOURCE_SPARSE_BUFFER | VKD3D_RESOURCE_EXTERNAL))
            || (offset & 3) || offset / 4 > UINT32_MAX
            || offset > resource->desc.Width || size > resource->desc.Width - offset
            || !vkd3d_supports_raw_buffer_srv_range(iface, resource->buffer_offset + offset, size)
            || !vkd3d_create_buffer_view_for_resource(device, VKD3D_DESCRIPTOR_MAGIC_SRV, resource, DXGI_FORMAT_R32_TYPELESS,
                    offset / 4, size / 4, 0, VKD3D_VIEW_RAW_BUFFER, NULL, NULL, &tmp.s.u.view))
        return FALSE;

    d3d12_desc_write_atomic(dst, &tmp, device);
    return TRUE;
}

static BOOL vkd3d_scarlett_create_ssbo_desc(ID3D12Device *iface, ID3D12Resource *resource_iface,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination, uint32_t magic)
{
    struct d3d12_device *device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    VkDescriptorBufferInfo buffer_info;
    struct d3d12_resource *resource = NULL;
    struct d3d12_desc tmp = {0};
    uint8_t ssbo_pad = 0;

    if (!device || !device->use_vk_heaps || !device->vk_info.scarlett_ssbo_srv)
        return FALSE;
    if (!resource_iface && !destination.ptr)
        return TRUE;
    if (!destination.ptr)
        return FALSE;

    if (!resource_iface)
    {
        buffer_info.buffer = (magic == VKD3D_DESCRIPTOR_MAGIC_UAV)
                ? device->null_resources.vk_storage_buffer : VK_NULL_HANDLE;
        buffer_info.offset = 0;
        buffer_info.range = VK_WHOLE_SIZE;
    }
    else
    {
        VkDeviceSize abs_off, aligned_off, pad, avail, clamped_size, max_avail, range;

        resource = unsafe_impl_from_ID3D12Resource(resource_iface);
        if (!resource || !d3d12_resource_is_buffer(resource) || (resource->buffer_offset & 15))
            return FALSE;
        abs_off = resource->buffer_offset + offset;
        aligned_off = abs_off & ~(VkDeviceSize)15;
        pad = abs_off - aligned_off;
        avail = offset < resource->desc.Width ? resource->desc.Width - offset : 0;
        clamped_size = size < avail ? size : avail;
        max_avail = avail + pad;
        if (max_avail > device->vk_info.device_limits.maxStorageBufferRange)
            max_avail = device->vk_info.device_limits.maxStorageBufferRange;
        range = clamped_size ? ((clamped_size + pad + 3ull) & ~(VkDeviceSize)3) : 0;
        if (range > max_avail)
            range = max_avail;
        if (!range)
        {
            buffer_info.buffer = (magic == VKD3D_DESCRIPTOR_MAGIC_UAV)
                    ? device->null_resources.vk_storage_buffer : VK_NULL_HANDLE;
            buffer_info.offset = 0;
            buffer_info.range = VK_WHOLE_SIZE;
        }
        else
        {
            buffer_info.buffer = resource->u.vk_buffer;
            buffer_info.offset = aligned_off;
            buffer_info.range = range;
            ssbo_pad = (uint8_t)pad;
        }
    }

    if (!(tmp.s.u.cb_desc = vkd3d_get_buffer_desc(device, resource, &buffer_info,
            magic, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ssbo_pad)))
        return FALSE;
    d3d12_desc_write_atomic(d3d12_desc_from_cpu_handle(destination), &tmp, device);
    /* Return 2 when the Vulkan SSBO range is a non-zero multiple of 16 bytes,
     * guaranteeing 16-byte/8-byte aligned vector SSBO loads never suffer
     * partial-OOB zeroing under robustBufferAccess2. */
    if (buffer_info.buffer && buffer_info.range != VK_WHOLE_SIZE
            && buffer_info.range >= 16 && !(buffer_info.range & 15))
        return 2;
    return TRUE;
}

BOOL CDECL vkd3d_scarlett_create_ssbo_srv(ID3D12Device *iface, ID3D12Resource *resource_iface,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination)
{
    return vkd3d_scarlett_create_ssbo_desc(iface, resource_iface, offset, size, destination,
            VKD3D_DESCRIPTOR_MAGIC_SRV);
}

BOOL CDECL vkd3d_scarlett_create_ssbo_uav(ID3D12Device *iface, ID3D12Resource *resource_iface,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination)
{
    return vkd3d_scarlett_create_ssbo_desc(iface, resource_iface, offset, size, destination,
            VKD3D_DESCRIPTOR_MAGIC_UAV);
}

static VkImageAspectFlags vk_image_aspect_flags_from_d3d12_plane_slice(const struct vkd3d_format *format,
        unsigned int plane_slice)
{
    VkImageAspectFlags aspect_flags = format->vk_aspect_mask;
    unsigned int i;

    /* For all formats we currently handle, the n-th aspect bit in Vulkan, if the lowest bit set is
     * n = 0, corresponds to the n-th plane in D3D12, so clear the lowest bit for each slice skipped. */
    for (i = 0; i < plane_slice; i++)
        aspect_flags &= aspect_flags - 1;

    if (!aspect_flags)
    {
        WARN("Invalid plane slice %u for format %#x.\n", plane_slice, format->vk_format);
        aspect_flags = format->vk_aspect_mask;
    }

    /* The selected slice is now the lowest bit in the aspect flags, so clear the others. */
    return aspect_flags & -aspect_flags;
}

static bool vkd3d_texture_view_desc_equal(const struct vkd3d_texture_view_desc *a,
        const struct vkd3d_texture_view_desc *b)
{
    return a->view_type == b->view_type && a->format == b->format
            && a->miplevel_idx == b->miplevel_idx && a->miplevel_count == b->miplevel_count
            && a->layer_idx == b->layer_idx && a->layer_count == b->layer_count
            && a->vk_image_aspect == b->vk_image_aspect && a->usage == b->usage
            && a->allowed_swizzle == b->allowed_swizzle && a->components.r == b->components.r
            && a->components.g == b->components.g && a->components.b == b->components.b
            && a->components.a == b->components.a;
}

/* A CPU descriptor can disappear before its replacement reaches the Vulkan
 * set. Keep each distinct view with the image, whose release is already
 * ordered after the last GPU use. Neither the view nor the slot owns the
 * resource, so clearing descriptors cannot form a reference cycle. */
static void vkd3d_get_texture_view(struct d3d12_device *device, struct d3d12_resource *resource,
        uint32_t magic, const struct vkd3d_texture_view_desc *desc, bool packed_b5, struct vkd3d_view **view)
{
    struct vkd3d_texture_view_cache *cache, *existing = NULL;
    size_t i;

    if (!(cache = __atomic_load_n(&resource->texture_view_cache, __ATOMIC_ACQUIRE)))
    {
        if (!(cache = vkd3d_calloc(1, sizeof(*cache))))
        {
            ERR("Failed to allocate texture view cache.\n");
            return;
        }
        vkd3d_mutex_init(&cache->mutex);
        if (!__atomic_compare_exchange_n(&resource->texture_view_cache, &existing, cache, false,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        {
            vkd3d_mutex_destroy(&cache->mutex);
            vkd3d_free(cache);
            cache = existing;
        }
    }

    vkd3d_mutex_lock(&cache->mutex);
    for (i = 0; i < cache->count; ++i)
    {
        if (cache->entries[i].view->h.magic == magic
                && cache->entries[i].view->v.info.texture.packed_b5 == packed_b5
                && vkd3d_texture_view_desc_equal(&cache->entries[i].desc, desc))
        {
            *view = cache->entries[i].view;
            vkd3d_view_incref(*view);
            vkd3d_mutex_unlock(&cache->mutex);
            return;
        }
    }
    if (!vkd3d_array_reserve((void **)&cache->entries, &cache->capacity, i + 1, sizeof(*cache->entries)))
        ERR("Failed to grow texture view cache.\n");
    else if (vkd3d_create_resource_texture_view(device, resource, magic, desc, view))
    {
        (*view)->v.info.texture.packed_b5 = packed_b5;
        vkd3d_view_incref(*view);
        cache->entries[i].view = *view;
        cache->entries[i].desc = *desc;
        ++cache->count;
    }
    vkd3d_mutex_unlock(&cache->mutex);
}

void d3d12_desc_create_srv(struct d3d12_desc *descriptor,
        struct d3d12_device *device, struct d3d12_resource *resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, bool cache_texture, const struct d3d12_desc *dst)
{
    struct vkd3d_texture_view_desc vkd3d_desc;

    if (!resource)
    {
        vkd3d_create_null_srv(descriptor, device, desc);
        return;
    }

    if (d3d12_resource_is_buffer(resource))
    {
        vkd3d_create_buffer_srv(descriptor, device, resource, desc, dst);
        return;
    }

    if (!init_default_texture_view_desc(&vkd3d_desc, resource, desc ? desc->Format : 0))
        return;

    vkd3d_desc.miplevel_count = VK_REMAINING_MIP_LEVELS;
    vkd3d_desc.allowed_swizzle = true;
    vkd3d_desc.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

    if (desc)
    {
        if (desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
        {
            TRACE("Component mapping %s for format %#x.\n",
                    debug_d3d12_shader_component_mapping(desc->Shader4ComponentMapping), desc->Format);

            vk_component_mapping_from_d3d12(&vkd3d_desc.components, desc->Shader4ComponentMapping);
        }

        switch (desc->ViewDimension)
        {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_1D;
                vkd3d_desc.miplevel_idx = desc->u.Texture1D.MostDetailedMip;
                vkd3d_desc.miplevel_count = desc->u.Texture1D.MipLevels;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
                vkd3d_desc.miplevel_idx = desc->u.Texture2D.MostDetailedMip;
                vkd3d_desc.miplevel_count = desc->u.Texture2D.MipLevels;
                if (desc->u.Texture2D.PlaneSlice)
                    vkd3d_desc.vk_image_aspect = vk_image_aspect_flags_from_d3d12_plane_slice(resource->format,
                            desc->u.Texture2D.PlaneSlice);
                if (desc->u.Texture2D.ResourceMinLODClamp)
                    FIXME("Unhandled min LOD clamp %.8e.\n", desc->u.Texture2D.ResourceMinLODClamp);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.miplevel_idx = desc->u.Texture2DArray.MostDetailedMip;
                vkd3d_desc.miplevel_count = desc->u.Texture2DArray.MipLevels;
                vkd3d_desc.layer_idx = desc->u.Texture2DArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DArray.ArraySize;
                if (desc->u.Texture2DArray.PlaneSlice)
                    vkd3d_desc.vk_image_aspect = vk_image_aspect_flags_from_d3d12_plane_slice(resource->format,
                            desc->u.Texture2DArray.PlaneSlice);
                if (desc->u.Texture2DArray.ResourceMinLODClamp)
                    FIXME("Unhandled min LOD clamp %.8e.\n", desc->u.Texture2DArray.ResourceMinLODClamp);
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.layer_idx = desc->u.Texture2DMSArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DMSArray.ArraySize;
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_3D;
                vkd3d_desc.miplevel_idx = desc->u.Texture3D.MostDetailedMip;
                vkd3d_desc.miplevel_count = desc->u.Texture3D.MipLevels;
                if (desc->u.Texture3D.ResourceMinLODClamp)
                    FIXME("Unhandled min LOD clamp %.8e.\n", desc->u.Texture2D.ResourceMinLODClamp);
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_CUBE;
                vkd3d_desc.miplevel_idx = desc->u.TextureCube.MostDetailedMip;
                vkd3d_desc.miplevel_count = desc->u.TextureCube.MipLevels;
                vkd3d_desc.layer_count = 6;
                if (desc->u.TextureCube.ResourceMinLODClamp)
                    FIXME("Unhandled min LOD clamp %.8e.\n", desc->u.TextureCube.ResourceMinLODClamp);
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
                vkd3d_desc.miplevel_idx = desc->u.TextureCubeArray.MostDetailedMip;
                vkd3d_desc.miplevel_count = desc->u.TextureCubeArray.MipLevels;
                vkd3d_desc.layer_idx = desc->u.TextureCubeArray.First2DArrayFace;
                vkd3d_desc.layer_count = desc->u.TextureCubeArray.NumCubes;
                if (vkd3d_desc.layer_count != UINT_MAX)
                    vkd3d_desc.layer_count *= 6;
                if (desc->u.TextureCubeArray.ResourceMinLODClamp)
                    FIXME("Unhandled min LOD clamp %.8e.\n", desc->u.TextureCubeArray.ResourceMinLODClamp);
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            default:
                FIXME("Unhandled view dimension %#x.\n", desc->ViewDimension);
        }
    }

    if ((cache_texture || device->scarlett_descriptor_tables) && !(resource->flags & VKD3D_RESOURCE_EXTERNAL))
        vkd3d_get_texture_view(device, resource, VKD3D_DESCRIPTOR_MAGIC_SRV, &vkd3d_desc, false, &descriptor->s.u.view);
    else
        vkd3d_create_resource_texture_view(device, resource, VKD3D_DESCRIPTOR_MAGIC_SRV, &vkd3d_desc,
                &descriptor->s.u.view);
}

static unsigned int vkd3d_view_flags_from_d3d12_buffer_uav_flags(D3D12_BUFFER_UAV_FLAGS flags)
{
    if (flags == D3D12_BUFFER_UAV_FLAG_RAW)
        return VKD3D_VIEW_RAW_BUFFER;
    if (flags)
        FIXME("Unhandled buffer UAV flags %#x.\n", flags);
    return 0;
}

static void vkd3d_create_null_uav(struct d3d12_desc *descriptor,
        struct d3d12_device *device, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc)
{
    struct vkd3d_null_resources *null_resources = &device->null_resources;
    struct vkd3d_texture_view_desc vkd3d_desc;
    VkImage vk_image;

    if (!desc)
    {
        WARN("View desc is required for NULL view.\n");
        return;
    }

    switch (desc->ViewDimension)
    {
        case D3D12_UAV_DIMENSION_BUFFER:
            if (!device->vk_info.EXT_robustness2)
                WARN("Creating NULL buffer UAV %#x.\n", desc->Format);

            vkd3d_create_buffer_view(device, VKD3D_DESCRIPTOR_MAGIC_UAV, null_resources->vk_storage_buffer,
                    vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false),
                    0, VKD3D_NULL_BUFFER_SIZE, NULL, &descriptor->s.u.view);
            return;

        case D3D12_UAV_DIMENSION_TEXTURE2D:
            vk_image = null_resources->vk_2d_storage_image;
            vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            vk_image = null_resources->vk_2d_storage_image;
            vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            break;

        default:
            if (device->vk_info.EXT_robustness2)
            {
                vk_image = VK_NULL_HANDLE;
                /* view_type is not used for Vulkan null descriptors, but make it valid. */
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
                break;
            }
            FIXME("Unhandled view dimension %#x.\n", desc->ViewDimension);
            return;
    }

    if (!device->vk_info.EXT_robustness2)
        WARN("Creating NULL UAV %#x.\n", desc->ViewDimension);

    vkd3d_desc.format = vkd3d_get_format(device, VKD3D_NULL_VIEW_FORMAT, false);
    vkd3d_desc.miplevel_idx = 0;
    vkd3d_desc.miplevel_count = 1;
    vkd3d_desc.layer_idx = 0;
    vkd3d_desc.layer_count = 1;
    vkd3d_desc.vk_image_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    vkd3d_desc.components.r = VK_COMPONENT_SWIZZLE_R;
    vkd3d_desc.components.g = VK_COMPONENT_SWIZZLE_G;
    vkd3d_desc.components.b = VK_COMPONENT_SWIZZLE_B;
    vkd3d_desc.components.a = VK_COMPONENT_SWIZZLE_A;
    vkd3d_desc.allowed_swizzle = false;
    vkd3d_desc.usage = VK_IMAGE_USAGE_STORAGE_BIT;

    vkd3d_create_texture_view(device, VKD3D_DESCRIPTOR_MAGIC_UAV, vk_image, &vkd3d_desc, &descriptor->s.u.view);
}

static void vkd3d_create_buffer_uav(struct d3d12_desc *descriptor, struct d3d12_device *device,
        struct d3d12_resource *resource, struct d3d12_resource *counter_resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, const struct d3d12_desc *dst)
{
    struct vkd3d_view *counter_view = NULL;
    unsigned int flags;

    if (!desc)
    {
        FIXME("Default UAV views not supported.\n");
        return;
    }

    if (desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
    {
        WARN("Unexpected view dimension %#x.\n", desc->ViewDimension);
        return;
    }

    if (counter_resource)
    {
        VkDeviceSize offset = desc->u.Buffer.CounterOffsetInBytes;
        const struct vkd3d_format *format;

        VKD3D_ASSERT(d3d12_resource_is_buffer(counter_resource));
        VKD3D_ASSERT(desc->u.Buffer.StructureByteStride);

        format = vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);
        /* A descriptor copy must retain both buffers even when the data
         * and the counter have different allocations and lifetimes. */
        if (offset >= counter_resource->desc.Width || counter_resource->desc.Width - offset < sizeof(uint32_t)
                || !vkd3d_create_buffer_view(device, VKD3D_DESCRIPTOR_MAGIC_UAV, counter_resource->u.vk_buffer,
                format, counter_resource->buffer_offset + offset, sizeof(uint32_t), counter_resource, &counter_view))
        {
            WARN("Failed to create counter buffer view.\n");
            return;
        }
    }

    flags = vkd3d_view_flags_from_d3d12_buffer_uav_flags(desc->u.Buffer.Flags);
    if (!vkd3d_create_buffer_view_for_resource(device, VKD3D_DESCRIPTOR_MAGIC_UAV, resource, desc->Format,
            desc->u.Buffer.FirstElement, desc->u.Buffer.NumElements,
            desc->u.Buffer.StructureByteStride, flags, dst, counter_view, &descriptor->s.u.view) && counter_view)
        vkd3d_view_decref(counter_view, device);
}

static void vkd3d_create_texture_uav(struct d3d12_desc *descriptor,
        struct d3d12_device *device, struct d3d12_resource *resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc)
{
    static const struct vkd3d_format atomic64_format =
    {
        WINE_DXGI_FORMAT_R64_UINT_UAV, VK_FORMAT_R64_UINT, 8, 1, 1, 1,
        VK_IMAGE_ASPECT_COLOR_BIT, 1, VKD3D_FORMAT_TYPE_UINT,
    };
    const bool atomic64 = desc && desc->Format == WINE_DXGI_FORMAT_R64_UINT_UAV;
    struct vkd3d_texture_view_desc vkd3d_desc;
    bool packed_b5;

    if (atomic64 && (!device->vk_info.EXT_shader_image_atomic_int64
            || !resource->heap || (resource->flags & VKD3D_RESOURCE_EXTERNAL)
            || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            || resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || resource->desc.DepthOrArraySize != 1 || resource->desc.SampleDesc.Count != 1
            || resource->desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR || !resource->format
            || desc->ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D
            || desc->u.Texture2D.PlaneSlice
            || (resource->format->vk_format != VK_FORMAT_R32G32_UINT
                && resource->format->vk_format != VK_FORMAT_R32G32_SFLOAT
                && resource->format->vk_format != VK_FORMAT_R32G32_SINT)))
        return;

    if (!init_default_texture_view_desc(&vkd3d_desc, resource,
            atomic64 ? DXGI_FORMAT_R32G32_UINT : desc ? desc->Format : 0))
        return;

    vkd3d_desc.usage = VK_IMAGE_USAGE_STORAGE_BIT;

    if ((resource->format && (resource->format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)))
            || (vkd3d_desc.format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)))
    {
        WARN("UAVs cannot be created for depth/stencil format %#x (resource format %#x).\n",
                vkd3d_desc.format->dxgi_format, resource->desc.Format);
        vkd3d_create_null_uav(descriptor, device, desc);
        return;
    }

    if (vkd3d_format_is_compressed(vkd3d_desc.format))
    {
        WARN("UAVs cannot be created for compressed formats.\n");
        return;
    }

    if (desc)
    {
        switch (desc->ViewDimension)
        {
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                vkd3d_desc.miplevel_idx = desc->u.Texture1D.MipSlice;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                vkd3d_desc.miplevel_idx = desc->u.Texture2D.MipSlice;
                if (desc->u.Texture2D.PlaneSlice)
                    vkd3d_desc.vk_image_aspect = vk_image_aspect_flags_from_d3d12_plane_slice(resource->format,
                            desc->u.Texture2D.PlaneSlice);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.miplevel_idx = desc->u.Texture2DArray.MipSlice;
                vkd3d_desc.layer_idx = desc->u.Texture2DArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DArray.ArraySize;
                if (desc->u.Texture2DArray.PlaneSlice)
                    vkd3d_desc.vk_image_aspect = vk_image_aspect_flags_from_d3d12_plane_slice(resource->format,
                            desc->u.Texture2DArray.PlaneSlice);
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_3D;
                vkd3d_desc.miplevel_idx = desc->u.Texture3D.MipSlice;
                if (desc->u.Texture3D.FirstWSlice || (desc->u.Texture3D.WSize != UINT_MAX
                        && desc->u.Texture3D.WSize != max(1u,
                        resource->desc.DepthOrArraySize >> desc->u.Texture3D.MipSlice)))
                    FIXME("Unhandled depth view %u-%u.\n",
                            desc->u.Texture3D.FirstWSlice, desc->u.Texture3D.WSize);
                break;
            default:
                FIXME("Unhandled view dimension %#x.\n", desc->ViewDimension);
        }
    }

    packed_b5 = device->vk_info.packed_b5_uav
            && (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            && resource->format->vk_format == VK_FORMAT_A1R5G5B5_UNORM_PACK16
            && vkd3d_desc.format->vk_format == VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    if (packed_b5)
        vkd3d_desc.format = vkd3d_get_format(device, DXGI_FORMAT_R16_UINT, false);
    if (atomic64)
        vkd3d_desc.format = &atomic64_format;

    if (device->scarlett_descriptor_tables && !(resource->flags & VKD3D_RESOURCE_EXTERNAL))
        vkd3d_get_texture_view(device, resource, VKD3D_DESCRIPTOR_MAGIC_UAV, &vkd3d_desc, packed_b5, &descriptor->s.u.view);
    else if (vkd3d_create_resource_texture_view(device, resource, VKD3D_DESCRIPTOR_MAGIC_UAV, &vkd3d_desc,
            &descriptor->s.u.view))
        descriptor->s.u.view->v.info.texture.packed_b5 = packed_b5;
}

void d3d12_desc_create_uav(struct d3d12_desc *descriptor, struct d3d12_device *device,
        struct d3d12_resource *resource, struct d3d12_resource *counter_resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, const struct d3d12_desc *dst)
{
    if (!resource)
    {
        if (counter_resource)
            FIXME("Ignoring counter resource %p.\n", counter_resource);
        vkd3d_create_null_uav(descriptor, device, desc);
        return;
    }

    if (d3d12_resource_is_buffer(resource))
    {
        vkd3d_create_buffer_uav(descriptor, device, resource, counter_resource, desc, dst);
    }
    else
    {
        if (counter_resource)
            FIXME("Unexpected counter resource for texture view.\n");
        vkd3d_create_texture_uav(descriptor, device, resource, desc);
    }
}

void vkd3d_get_raw_buffer_view(struct d3d12_device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
        D3D12_ROOT_PARAMETER_TYPE type, struct vkd3d_raw_buffer_view *view)
{
    VkDeviceSize offset, remaining, max_bytes;
    struct d3d12_resource *resource;

    if (address)
    {
        resource = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, address);
        VKD3D_ASSERT(d3d12_resource_is_buffer(resource));
        offset = address - resource->gpu_address;
        remaining = resource->desc.Width > offset ? resource->desc.Width - offset : 0;
        /* VK_WHOLE_SIZE is valid only when the tail fits maxTexelBufferElements. */
        max_bytes = (VkDeviceSize)device->vk_info.device_limits.maxTexelBufferElements * 4;
        if (offset >= resource->desc.Width || remaining > max_bytes)
        {
            static unsigned int logged;

            if (logged++ < 40)
                ERR("ROOT_VIEW va %#"PRIx64" resource %p base %#"PRIx64" width %#"PRIx64" offset %#"PRIx64" remaining %#"PRIx64".\n",
                        address, resource, resource->gpu_address, resource->desc.Width, offset, remaining);
        }
        if (remaining >= 4 || (!(resource->flags & VKD3D_RESOURCE_SPARSE_BUFFER) && !device->vk_info.EXT_robustness2))
        {
            view->buffer = resource->u.vk_buffer;
            view->offset = resource->buffer_offset + offset;
            view->serial = d3d12_resource_get_buffer_view_serial(resource);
            if (remaining > max_bytes)
                view->range = max_bytes;
            else if (remaining >= 4 && ((remaining & 3) || (resource->flags & VKD3D_RESOURCE_SPARSE_BUFFER)))
                view->range = remaining & ~(VkDeviceSize)3;
            else
                view->range = VK_WHOLE_SIZE;
            return;
        }
    }

    view->buffer = VK_NULL_HANDLE;
    view->offset = view->serial = 0;
    view->range = VK_WHOLE_SIZE;
    if (!device->vk_info.EXT_robustness2)
    {
        view->buffer = type == D3D12_ROOT_PARAMETER_TYPE_UAV
                ? device->null_resources.vk_storage_buffer : device->null_resources.vk_buffer;
        view->serial = type == D3D12_ROOT_PARAMETER_TYPE_UAV ? VKD3D_NULL_UAV_BUFFER_SERIAL : VKD3D_NULL_SRV_BUFFER_SERIAL;
        if (!address)
            WARN("Using a backed null buffer view.\n");
    }
}

bool vkd3d_create_raw_buffer_view(struct d3d12_device *device,
        const struct vkd3d_raw_buffer_view *view, VkBufferView *vk_buffer_view)
{
    const struct vkd3d_format *format = vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);

    return vkd3d_create_vk_buffer_view(device, view->serial, view->buffer, format, view->offset, view->range, vk_buffer_view);
}

bool vkd3d_create_typed_root_buffer_view(struct d3d12_device *device, const struct vkd3d_raw_buffer_view *view,
        DXGI_FORMAT dxgi_format, VkBufferView *vk_buffer_view)
{
    const struct vkd3d_format *format = vkd3d_get_format(device, dxgi_format, false);

    return format && view->range && !(view->offset % vkd3d_get_required_texel_buffer_alignment(device, format))
            && !(view->range % format->byte_count)
            && view->range / format->byte_count <= device->vk_info.device_limits.maxTexelBufferElements
            && vkd3d_create_vk_buffer_view(device, view->serial, view->buffer, format, view->offset, view->range, vk_buffer_view);
}

/* samplers */

static VkSamplerReductionModeEXT vk_reduction_mode_from_d3d12(D3D12_FILTER_REDUCTION_TYPE mode)
{
    switch (mode)
    {
        case D3D12_FILTER_REDUCTION_TYPE_STANDARD:
        case D3D12_FILTER_REDUCTION_TYPE_COMPARISON:
            return VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
        case D3D12_FILTER_REDUCTION_TYPE_MINIMUM:
            return VK_SAMPLER_REDUCTION_MODE_MIN;
        case D3D12_FILTER_REDUCTION_TYPE_MAXIMUM:
            return VK_SAMPLER_REDUCTION_MODE_MAX;
        default:
            FIXME("Unhandled reduction mode %#x.\n", mode);
            return VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
    }
}

static VkFilter vk_filter_from_d3d12(D3D12_FILTER_TYPE type)
{
    switch (type)
    {
        case D3D12_FILTER_TYPE_POINT:
            return VK_FILTER_NEAREST;
        case D3D12_FILTER_TYPE_LINEAR:
            return VK_FILTER_LINEAR;
        default:
            FIXME("Unhandled filter type %#x.\n", type);
            return VK_FILTER_NEAREST;
    }
}

static VkSamplerMipmapMode vk_mipmap_mode_from_d3d12(D3D12_FILTER_TYPE type)
{
    switch (type)
    {
        case D3D12_FILTER_TYPE_POINT:
            return VK_SAMPLER_MIPMAP_MODE_NEAREST;
        case D3D12_FILTER_TYPE_LINEAR:
            return VK_SAMPLER_MIPMAP_MODE_LINEAR;
        default:
            FIXME("Unhandled filter type %#x.\n", type);
            return VK_SAMPLER_MIPMAP_MODE_NEAREST;
    }
}

static VkSamplerAddressMode vk_address_mode_from_d3d12(const struct d3d12_device *device,
        D3D12_TEXTURE_ADDRESS_MODE mode)
{
    switch (mode)
    {
        case D3D12_TEXTURE_ADDRESS_MODE_WRAP:
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR:
            return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case D3D12_TEXTURE_ADDRESS_MODE_CLAMP:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case D3D12_TEXTURE_ADDRESS_MODE_BORDER:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE:
            if (device->vk_info.KHR_sampler_mirror_clamp_to_edge)
                return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
            /* Fall through */
        default:
            FIXME("Unhandled address mode %#x.\n", mode);
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static VkBorderColor vk_border_colour_from_d3d12(D3D12_STATIC_BORDER_COLOR colour)
{
    switch (colour)
    {
        case D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK:
            return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        case D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK:
            return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        case D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE:
            return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        default:
            FIXME("Unhandled border colour %#x.\n", colour);
            return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
}

static VkResult d3d12_create_sampler(struct d3d12_device *device, D3D12_FILTER filter,
        D3D12_TEXTURE_ADDRESS_MODE address_u, D3D12_TEXTURE_ADDRESS_MODE address_v,
        D3D12_TEXTURE_ADDRESS_MODE address_w, float mip_lod_bias, unsigned int max_anisotropy,
        D3D12_COMPARISON_FUNC comparison_func, D3D12_STATIC_BORDER_COLOR border_colour,
        float min_lod, float max_lod, VkSampler *vk_sampler)
{
    VkSamplerReductionModeCreateInfoEXT reduction_desc;
    const struct vkd3d_vk_device_procs *vk_procs;
    struct VkSamplerCreateInfo sampler_desc;
    VkResult vr;

    vk_procs = &device->vk_procs;

    sampler_desc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_desc.pNext = NULL;
    sampler_desc.flags = 0;
    sampler_desc.magFilter = vk_filter_from_d3d12(D3D12_DECODE_MAG_FILTER(filter));
    sampler_desc.minFilter = vk_filter_from_d3d12(D3D12_DECODE_MIN_FILTER(filter));
    sampler_desc.mipmapMode = vk_mipmap_mode_from_d3d12(D3D12_DECODE_MIP_FILTER(filter));
    sampler_desc.addressModeU = vk_address_mode_from_d3d12(device, address_u);
    sampler_desc.addressModeV = vk_address_mode_from_d3d12(device, address_v);
    sampler_desc.addressModeW = vk_address_mode_from_d3d12(device, address_w);
    sampler_desc.mipLodBias = mip_lod_bias;
    /* Vulkan's VUID-VkSamplerCreateInfo-anisotropyEnable-01071 disallows zero
     * .maxAnisotropy in combination with VK_TRUE .anisotropyEnable. It's not
     * a valid combination in Direct3D 12 either, but such samplers can
     * nevertheless be successfully created. */
    sampler_desc.anisotropyEnable = D3D12_DECODE_IS_ANISOTROPIC_FILTER(filter) && max_anisotropy;
    sampler_desc.maxAnisotropy = max_anisotropy;
    sampler_desc.compareEnable = D3D12_DECODE_IS_COMPARISON_FILTER(filter);
    sampler_desc.compareOp = sampler_desc.compareEnable ? vk_compare_op_from_d3d12(comparison_func) : 0;
    sampler_desc.minLod = min_lod;
    sampler_desc.maxLod = max_lod;
    sampler_desc.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    sampler_desc.unnormalizedCoordinates = VK_FALSE;

    if (address_u == D3D12_TEXTURE_ADDRESS_MODE_BORDER || address_v == D3D12_TEXTURE_ADDRESS_MODE_BORDER
            || address_w == D3D12_TEXTURE_ADDRESS_MODE_BORDER)
        sampler_desc.borderColor = vk_border_colour_from_d3d12(border_colour);

    reduction_desc.reductionMode = vk_reduction_mode_from_d3d12(D3D12_DECODE_FILTER_REDUCTION(filter));
    if (reduction_desc.reductionMode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE)
    {
        if (device->vk_info.EXT_sampler_filter_minmax)
        {
            reduction_desc.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO_EXT;
            reduction_desc.pNext = NULL;
            vk_prepend_struct(&sampler_desc, &reduction_desc);
        }
        else
        {
            FIXME("Sampler min/max reduction filtering is not supported by the device.\n");
        }
    }

    if ((vr = VK_CALL(vkCreateSampler(device->vk_device, &sampler_desc, NULL, vk_sampler))) < 0)
        WARN("Failed to create Vulkan sampler, vr %d.\n", vr);

    return vr;
}

static D3D12_STATIC_BORDER_COLOR d3d12_static_border_colour(const float *colour)
{
    unsigned int i;

    static const struct
    {
        float colour[4];
        D3D12_STATIC_BORDER_COLOR static_colour;
    }
    colours[] =
    {
        {{0.0f, 0.0f, 0.0f, 0.0f}, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK},
        {{0.0f, 0.0f, 0.0f, 1.0f}, D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK},
        {{1.0f, 1.0f, 1.0f, 1.0f}, D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE},
    };

    for (i = 0; i < ARRAY_SIZE(colours); ++i)
    {
        if (!memcmp(colour, colours[i].colour, sizeof(colours[i].colour)))
            return colours[i].static_colour;
    }

    FIXME("Unhandled border colour {%.8e, %.8e, %.8e, %.8e}.\n", colour[0], colour[1], colour[2], colour[3]);

    return D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
}

void d3d12_desc_create_sampler(struct d3d12_desc *sampler,
        struct d3d12_device *device, const D3D12_SAMPLER_DESC *desc)
{
    D3D12_STATIC_BORDER_COLOR static_colour = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    struct vkd3d_view *view;

    if (!desc)
    {
        WARN("NULL sampler desc.\n");
        return;
    }

    if (TRACE_ON())
    {
        TRACE("    filter %s.\n", debug_d3d12_filter(desc->Filter));
        TRACE("    address {%s, %s, %s}.\n",
                debug_d3d12_texture_address_mode(desc->AddressU),
                debug_d3d12_texture_address_mode(desc->AddressV),
                debug_d3d12_texture_address_mode(desc->AddressW));
        TRACE("    lod-bias %.8e.\n", desc->MipLODBias);
        TRACE("    max-anisotropy %u.\n", desc->MaxAnisotropy);
        TRACE("    comparison %s.\n", debug_d3d12_comparison_func(desc->ComparisonFunc));
        TRACE("    border-colour {%.8e, %.8e, %.8e, %.8e}.\n",
                desc->BorderColor[0], desc->BorderColor[1], desc->BorderColor[2], desc->BorderColor[3]);
        TRACE("    min-lod %.8e.\n", desc->MinLOD);
        TRACE("    max-lod %.8e.\n", desc->MaxLOD);
    }

    if (desc->AddressU == D3D12_TEXTURE_ADDRESS_MODE_BORDER
            || desc->AddressV == D3D12_TEXTURE_ADDRESS_MODE_BORDER
            || desc->AddressW == D3D12_TEXTURE_ADDRESS_MODE_BORDER)
        static_colour = d3d12_static_border_colour(desc->BorderColor);

    if (!(view = vkd3d_view_create(VKD3D_DESCRIPTOR_MAGIC_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLER,
            VKD3D_VIEW_TYPE_SAMPLER, device)))
        return;
    view->v.u.vk_sampler = VK_NULL_HANDLE;
    view->v.format = NULL;

    if (d3d12_create_sampler(device, desc->Filter, desc->AddressU, desc->AddressV,
            desc->AddressW, desc->MipLODBias, desc->MaxAnisotropy, desc->ComparisonFunc,
            static_colour, desc->MinLOD, desc->MaxLOD, &view->v.u.vk_sampler) < 0)
    {
        vkd3d_view_destroy(view, device);
        return;
    }

    __atomic_store_n(&view->h.refcount, 1, __ATOMIC_RELEASE);
    sampler->s.u.view = view;
}

HRESULT vkd3d_create_static_sampler(struct d3d12_device *device,
        const D3D12_STATIC_SAMPLER_DESC *desc, VkSampler *vk_sampler)
{
    VkResult vr;

    vr = d3d12_create_sampler(device, desc->Filter, desc->AddressU, desc->AddressV,
            desc->AddressW, desc->MipLODBias, desc->MaxAnisotropy, desc->ComparisonFunc,
            desc->BorderColor, desc->MinLOD, desc->MaxLOD, vk_sampler);
    return hresult_from_vk_result(vr);
}

/* RTVs */
static void d3d12_rtv_desc_destroy(struct d3d12_rtv_desc *rtv, struct d3d12_device *device)
{
    if (!rtv->view)
        return;

    vkd3d_view_decref(rtv->view, device);
    memset(rtv, 0, sizeof(*rtv));
}

void d3d12_rtv_desc_create_rtv(struct d3d12_rtv_desc *rtv_desc, struct d3d12_device *device,
        struct d3d12_resource *resource, const D3D12_RENDER_TARGET_VIEW_DESC *desc)
{
    struct vkd3d_texture_view_desc vkd3d_desc;
    struct vkd3d_view *view;

    d3d12_rtv_desc_destroy(rtv_desc, device);

    if (!resource)
    {
        FIXME("NULL resource RTV not implemented.\n");
        return;
    }

    if (!init_default_texture_view_desc(&vkd3d_desc, resource, desc ? desc->Format : 0))
        return;

    vkd3d_desc.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    if (vkd3d_desc.format->vk_aspect_mask != VK_IMAGE_ASPECT_COLOR_BIT)
    {
        WARN("Trying to create RTV for depth/stencil format %#x.\n", vkd3d_desc.format->dxgi_format);
        return;
    }

    if (desc)
    {
        switch (desc->ViewDimension)
        {
            case D3D12_RTV_DIMENSION_TEXTURE2D:
                vkd3d_desc.miplevel_idx = desc->u.Texture2D.MipSlice;
                if (desc->u.Texture2D.PlaneSlice)
                    vkd3d_desc.vk_image_aspect = vk_image_aspect_flags_from_d3d12_plane_slice(resource->format,
                            desc->u.Texture2D.PlaneSlice);
                break;
            case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.miplevel_idx = desc->u.Texture2DArray.MipSlice;
                vkd3d_desc.layer_idx = desc->u.Texture2DArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DArray.ArraySize;
                if (desc->u.Texture2DArray.PlaneSlice)
                    vkd3d_desc.vk_image_aspect = vk_image_aspect_flags_from_d3d12_plane_slice(resource->format,
                            desc->u.Texture2DArray.PlaneSlice);
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            case D3D12_RTV_DIMENSION_TEXTURE2DMS:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
                break;
            case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.layer_idx = desc->u.Texture2DMSArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DMSArray.ArraySize;
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            case D3D12_RTV_DIMENSION_TEXTURE3D:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.miplevel_idx = desc->u.Texture3D.MipSlice;
                vkd3d_desc.layer_idx = desc->u.Texture3D.FirstWSlice;
                vkd3d_desc.layer_count = desc->u.Texture3D.WSize;
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            default:
                FIXME("Unhandled view dimension %#x.\n", desc->ViewDimension);
        }
    }
    else if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        vkd3d_desc.layer_idx = 0;
        vkd3d_desc.layer_count = resource->desc.DepthOrArraySize;
    }

    VKD3D_ASSERT(d3d12_resource_is_texture(resource));

    if (!vkd3d_create_resource_texture_view(device, resource, VKD3D_DESCRIPTOR_MAGIC_RTV, &vkd3d_desc, &view))
        return;

    rtv_desc->sample_count = vk_samples_from_dxgi_sample_desc(&resource->desc.SampleDesc);
    rtv_desc->format = vkd3d_desc.format;
    rtv_desc->width = d3d12_resource_desc_get_width(&resource->desc, vkd3d_desc.miplevel_idx);
    rtv_desc->height = d3d12_resource_desc_get_height(&resource->desc, vkd3d_desc.miplevel_idx);
    rtv_desc->layer_count = vkd3d_desc.layer_count;
    rtv_desc->view = view;
    rtv_desc->resource = resource;
}

/* DSVs */
static void d3d12_dsv_desc_destroy(struct d3d12_dsv_desc *dsv, struct d3d12_device *device)
{
    if (!dsv->view)
        return;

    vkd3d_view_decref(dsv->view, device);
    memset(dsv, 0, sizeof(*dsv));
}

void d3d12_dsv_desc_create_dsv(struct d3d12_dsv_desc *dsv_desc, struct d3d12_device *device,
        struct d3d12_resource *resource, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc)
{
    struct vkd3d_texture_view_desc vkd3d_desc;
    struct vkd3d_view *view;

    d3d12_dsv_desc_destroy(dsv_desc, device);

    if (!resource)
    {
        FIXME("NULL resource DSV not implemented.\n");
        return;
    }

    if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    {
        WARN("Cannot create DSV for 3D texture.\n");
        return;
    }

    if (!init_default_texture_view_desc(&vkd3d_desc, resource, desc ? desc->Format : 0))
        return;

    vkd3d_desc.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

    if (!(vkd3d_desc.format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)))
    {
        WARN("Trying to create DSV for format %#x.\n", vkd3d_desc.format->dxgi_format);
        return;
    }

    dsv_desc->flags = D3D12_DSV_FLAG_NONE;
    if (desc)
    {
        dsv_desc->flags = desc->Flags;
        if (desc->Flags & ~(D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL))
            FIXME("Ignoring flags %#x.\n", desc->Flags);

        switch (desc->ViewDimension)
        {
            case D3D12_DSV_DIMENSION_TEXTURE2D:
                vkd3d_desc.miplevel_idx = desc->u.Texture2D.MipSlice;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.miplevel_idx = desc->u.Texture2DArray.MipSlice;
                vkd3d_desc.layer_idx = desc->u.Texture2DArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DArray.ArraySize;
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2DMS:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D;
                break;
            case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
                vkd3d_desc.view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                vkd3d_desc.layer_idx = desc->u.Texture2DMSArray.FirstArraySlice;
                vkd3d_desc.layer_count = desc->u.Texture2DMSArray.ArraySize;
                vkd3d_texture_view_desc_normalise(&vkd3d_desc, &resource->desc);
                break;
            default:
                FIXME("Unhandled view dimension %#x.\n", desc->ViewDimension);
        }
    }

    VKD3D_ASSERT(d3d12_resource_is_texture(resource));

    if (!vkd3d_create_resource_texture_view(device, resource, VKD3D_DESCRIPTOR_MAGIC_DSV, &vkd3d_desc, &view))
        return;

    dsv_desc->sample_count = vk_samples_from_dxgi_sample_desc(&resource->desc.SampleDesc);
    dsv_desc->format = vkd3d_desc.format;
    dsv_desc->width = d3d12_resource_desc_get_width(&resource->desc, vkd3d_desc.miplevel_idx);
    dsv_desc->height = d3d12_resource_desc_get_height(&resource->desc, vkd3d_desc.miplevel_idx);
    dsv_desc->layer_count = vkd3d_desc.layer_count;
    dsv_desc->view = view;
    dsv_desc->resource = resource;
}

/* ID3D12DescriptorHeap */
static inline struct d3d12_descriptor_heap *impl_from_ID3D12DescriptorHeap(ID3D12DescriptorHeap *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_descriptor_heap, ID3D12DescriptorHeap_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_descriptor_heap_QueryInterface(ID3D12DescriptorHeap *iface,
        REFIID riid, void **object)
{
    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D12DescriptorHeap)
            || IsEqualGUID(riid, &IID_ID3D12Pageable)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        ID3D12DescriptorHeap_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_descriptor_heap_AddRef(ID3D12DescriptorHeap *iface)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&heap->refcount);

    TRACE("%p increasing refcount to %u.\n", heap, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d12_descriptor_heap_Release(ID3D12DescriptorHeap *iface)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&heap->refcount);

    TRACE("%p decreasing refcount to %u.\n", heap, refcount);

    if (!refcount)
    {
        const struct vkd3d_vk_device_procs *vk_procs;
        struct d3d12_device *device = heap->device;
        unsigned int i;

        vk_procs = &device->vk_procs;

        vkd3d_private_store_destroy(&heap->private_store);

        switch (heap->desc.Type)
        {
            case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
            case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
            {
                struct d3d12_desc *descriptors = (struct d3d12_desc *)heap->descriptors;
                struct vkd3d_retire_fence heap_retire_fence;
                bool fence_remaining;

                if (descriptor_group_batch.heap == heap)
                {
                    d3d12_desc_publish_group_batch();
                    descriptor_group_batch.heap = NULL;
                }
                if (heap->use_vk_heaps)
                    d3d12_device_remove_descriptor_heap(device, heap);

                fence_remaining = heap->use_vk_heaps && d3d12_device_capture_retire_fence(device, &heap_retire_fence);
                for (i = 0; i < heap->desc.NumDescriptors; ++i)
                {
                    if (fence_remaining)
                    {
                        void *old = vkd3d_atomic_exchange_ptr(&descriptors[i].s.u.object, NULL);

                        if (d3d12_desc_needs_fenced_retire(old))
                            d3d12_heap_push_displaced_views(heap, &old, 1, device);
                        else
                            d3d12_desc_release_old_immediate(old, device);
                    }
                    else
                    {
                        d3d12_desc_destroy(&descriptors[i], device);
                    }
                }
                if (heap->use_vk_heaps)
                {
                    void **flushed_views = NULL;
                    size_t flushed_view_count = 0, flushed_views_size = 0;

                    d3d12_heap_detach_displaced_views(heap, &flushed_views, &flushed_view_count, &flushed_views_size);
                    if (flushed_view_count)
                        d3d12_device_retire_flushed_views_sized(device, flushed_views,
                                flushed_view_count, flushed_views_size, false);
                }

                break;
            }

            case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
            {
                struct d3d12_rtv_desc *rtvs = (struct d3d12_rtv_desc *)heap->descriptors;

                for (i = 0; i < heap->desc.NumDescriptors; ++i)
                {
                    d3d12_rtv_desc_destroy(&rtvs[i], device);
                }
                break;
            }

            case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
            {
                struct d3d12_dsv_desc *dsvs = (struct d3d12_dsv_desc *)heap->descriptors;

                for (i = 0; i < heap->desc.NumDescriptors; ++i)
                {
                    d3d12_dsv_desc_destroy(&dsvs[i], device);
                }
                break;
            }

            default:
                break;
        }

        VK_CALL(vkDestroyDescriptorPool(device->vk_device, heap->vk_descriptor_pool, NULL));
        vkd3d_free(heap->sampled_active);
        vkd3d_mutex_destroy(&heap->vk_sets_mutex);
        vkd3d_mutex_destroy(&heap->displaced_views_mutex);
        vkd3d_free(heap->displaced_views);

        if (heap->dirty_groups)
        {
            for (i = 0; i < ARRAY_SIZE(heap->dirty_groups->locks); ++i)
                vkd3d_mutex_destroy(&heap->dirty_groups->locks[i].mutex);
            vkd3d_free(heap->dirty_groups);
        }
        vkd3d_free(heap);

        d3d12_device_release(device);
    }

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_descriptor_heap_GetPrivateData(ID3D12DescriptorHeap *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&heap->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_descriptor_heap_SetPrivateData(ID3D12DescriptorHeap *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&heap->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_descriptor_heap_SetPrivateDataInterface(ID3D12DescriptorHeap *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&heap->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_descriptor_heap_SetName(ID3D12DescriptorHeap *iface, const WCHAR *name)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, heap->device->wchar_size));

    return name ? S_OK : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE d3d12_descriptor_heap_GetDevice(ID3D12DescriptorHeap *iface, REFIID iid, void **device)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(heap->device, iid, device);
}

static D3D12_DESCRIPTOR_HEAP_DESC * STDMETHODCALLTYPE d3d12_descriptor_heap_GetDesc(ID3D12DescriptorHeap *iface,
        D3D12_DESCRIPTOR_HEAP_DESC *desc)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = heap->desc;
    return desc;
}

static D3D12_CPU_DESCRIPTOR_HANDLE * STDMETHODCALLTYPE d3d12_descriptor_heap_GetCPUDescriptorHandleForHeapStart(
        ID3D12DescriptorHeap *iface, D3D12_CPU_DESCRIPTOR_HANDLE *descriptor)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, descriptor %p.\n", iface, descriptor);

    descriptor->ptr = (SIZE_T)heap->descriptors;

    return descriptor;
}

static D3D12_GPU_DESCRIPTOR_HANDLE * STDMETHODCALLTYPE d3d12_descriptor_heap_GetGPUDescriptorHandleForHeapStart(
        ID3D12DescriptorHeap *iface, D3D12_GPU_DESCRIPTOR_HANDLE *descriptor)
{
    struct d3d12_descriptor_heap *heap = impl_from_ID3D12DescriptorHeap(iface);

    TRACE("iface %p, descriptor %p.\n", iface, descriptor);

    if (heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
    {
        descriptor->ptr = (uint64_t)(intptr_t)heap->descriptors;
    }
    else
    {
        WARN("Heap %p is not shader-visible.\n", iface);
        descriptor->ptr = 0;
    }

    return descriptor;
}

static const struct ID3D12DescriptorHeapVtbl d3d12_descriptor_heap_vtbl =
{
    /* IUnknown methods */
    d3d12_descriptor_heap_QueryInterface,
    d3d12_descriptor_heap_AddRef,
    d3d12_descriptor_heap_Release,
    /* ID3D12Object methods */
    d3d12_descriptor_heap_GetPrivateData,
    d3d12_descriptor_heap_SetPrivateData,
    d3d12_descriptor_heap_SetPrivateDataInterface,
    d3d12_descriptor_heap_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_descriptor_heap_GetDevice,
    /* ID3D12DescriptorHeap methods */
    d3d12_descriptor_heap_GetDesc,
    d3d12_descriptor_heap_GetCPUDescriptorHandleForHeapStart,
    d3d12_descriptor_heap_GetGPUDescriptorHandleForHeapStart,
};

struct d3d12_descriptor_heap *unsafe_impl_from_ID3D12DescriptorHeap(ID3D12DescriptorHeap *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == &d3d12_descriptor_heap_vtbl);
    return impl_from_ID3D12DescriptorHeap(iface);
}

void vkd3d_set_descriptor_group_batch(ID3D12DescriptorHeap *iface)
{
    struct d3d12_descriptor_heap *heap = NULL;

    d3d12_desc_publish_group_batch();
    if (iface && iface->lpVtbl == &d3d12_descriptor_heap_vtbl)
        heap = impl_from_ID3D12DescriptorHeap(iface);
    descriptor_group_batch.heap = heap && heap->dirty_groups ? heap : NULL;
}

static HRESULT d3d12_descriptor_heap_create_descriptor_pool(struct d3d12_descriptor_heap *descriptor_heap,
        struct d3d12_device *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkDescriptorPoolSize pool_sizes[VKD3D_SET_INDEX_COUNT + 1];
    struct VkDescriptorPoolCreateInfo pool_desc;
    VkDevice vk_device = device->vk_device;
    enum vkd3d_vk_descriptor_set_index set;
    VkResult vr;

    for (set = 0, pool_desc.poolSizeCount = 0; set < ARRAY_SIZE(device->vk_descriptor_heap_layouts); ++set)
    {
        if (device->vk_descriptor_heap_layouts[set].applicable_heap_type == desc->Type
                && device->vk_descriptor_heap_layouts[set].vk_set_layout)
        {
            pool_sizes[pool_desc.poolSizeCount].type =
                    (device->vk_info.EXT_mutable_descriptor_type && set == VKD3D_SET_INDEX_MUTABLE)
                    ? VK_DESCRIPTOR_TYPE_MUTABLE_EXT : device->vk_descriptor_heap_layouts[set].type;
            pool_sizes[pool_desc.poolSizeCount++].descriptorCount = desc->NumDescriptors;
        }
    }

    if (descriptor_heap->sampled_active)
        pool_sizes[pool_desc.poolSizeCount++] = (VkDescriptorPoolSize)
                {VK_DESCRIPTOR_TYPE_MUTABLE_EXT, descriptor_heap->sampled_count};

    pool_desc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_desc.pNext = NULL;
    pool_desc.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT_EXT;
    pool_desc.maxSets = pool_desc.poolSizeCount;
    pool_desc.pPoolSizes = pool_sizes;
    if ((vr = VK_CALL(vkCreateDescriptorPool(vk_device, &pool_desc, NULL, &descriptor_heap->vk_descriptor_pool))) < 0)
        ERR("Failed to create descriptor pool, vr %d.\n", vr);

    return hresult_from_vk_result(vr);
}

static HRESULT d3d12_descriptor_heap_create_descriptor_set(struct d3d12_descriptor_heap *descriptor_heap,
        struct d3d12_device *device, unsigned int set)
{
    struct d3d12_descriptor_heap_vk_set *descriptor_set = &descriptor_heap->vk_descriptor_sets[set];
    uint32_t variable_binding_size = min(descriptor_heap->desc.NumDescriptors,
            device->vk_descriptor_heap_layouts[set].count);
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkDescriptorSetVariableDescriptorCountAllocateInfoEXT set_size;
    VkDescriptorSetAllocateInfo set_desc;
    VkResult vr;
    HRESULT hr;

    if (!device->vk_descriptor_heap_layouts[set].vk_set_layout)
    {
        /* Mutable descriptors are in use, and this set is unused. */
        if (!descriptor_heap->vk_descriptor_sets[VKD3D_SET_INDEX_MUTABLE].vk_set
                && FAILED(hr = d3d12_descriptor_heap_create_descriptor_set(descriptor_heap,
                device, VKD3D_SET_INDEX_MUTABLE)))
            return hr;
        descriptor_set->vk_set = descriptor_heap->vk_descriptor_sets[VKD3D_SET_INDEX_MUTABLE].vk_set;
        descriptor_set->vk_type = device->vk_descriptor_heap_layouts[set].type;
        return S_OK;
    }

    set_desc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    set_desc.pNext = &set_size;
    set_desc.descriptorPool = descriptor_heap->vk_descriptor_pool;
    set_desc.descriptorSetCount = 1;
    set_desc.pSetLayouts = &device->vk_descriptor_heap_layouts[set].vk_set_layout;
    set_size.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO_EXT;
    set_size.pNext = NULL;
    set_size.descriptorSetCount = 1;
    set_size.pDescriptorCounts = &variable_binding_size;
    if ((vr = VK_CALL(vkAllocateDescriptorSets(device->vk_device, &set_desc, &descriptor_set->vk_set))) >= 0)
    {
        descriptor_set->vk_type = device->vk_descriptor_heap_layouts[set].type;
        return S_OK;
    }

    ERR("Failed to allocate descriptor set, vr %d.\n", vr);
    return hresult_from_vk_result(vr);
}

static HRESULT d3d12_descriptor_heap_vk_descriptor_sets_init(struct d3d12_descriptor_heap *descriptor_heap,
        struct d3d12_device *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc)
{
    enum vkd3d_vk_descriptor_set_index set;
    HRESULT hr;

    descriptor_heap->vk_descriptor_pool = VK_NULL_HANDLE;
    descriptor_heap->sampled_set = VK_NULL_HANDLE;
    descriptor_heap->sampled_active = NULL;
    descriptor_heap->sampled_count = 0;
    memset(descriptor_heap->vk_descriptor_sets, 0, sizeof(descriptor_heap->vk_descriptor_sets));

    if (!descriptor_heap->use_vk_heaps || (desc->Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && desc->Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER))
        return S_OK;

    if (device->sampled_layout && device->scarlett_descriptor_tables
            && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
    {
        uint32_t sampled_count = min(desc->NumDescriptors,
                max(device->vk_info.descriptor_limits.max_srv_descriptor_count,
                    device->vk_info.descriptor_limits.max_uav_descriptor_count));

        if (sampled_count)
        {
            if (!(descriptor_heap->sampled_active = vkd3d_calloc(sampled_count, 1)))
                return E_OUTOFMEMORY;
            descriptor_heap->sampled_count = sampled_count;
        }
    }

    if (FAILED(hr = d3d12_descriptor_heap_create_descriptor_pool(descriptor_heap, device, desc)))
        return hr;

    for (set = 0; set < ARRAY_SIZE(descriptor_heap->vk_descriptor_sets); ++set)
    {
        if (device->vk_descriptor_heap_layouts[set].applicable_heap_type == desc->Type
                && FAILED(hr = d3d12_descriptor_heap_create_descriptor_set(descriptor_heap, device, set)))
            return hr;
    }

    if (descriptor_heap->sampled_active)
    {
        const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
        const VkDescriptorSetVariableDescriptorCountAllocateInfoEXT size =
                {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO_EXT,
                NULL, 1, &descriptor_heap->sampled_count};
        const VkDescriptorSetAllocateInfo alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                &size, descriptor_heap->vk_descriptor_pool, 1, &device->sampled_layout};
        VkWriteDescriptorSet fill = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, VK_NULL_HANDLE,
                0, 0, 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, null_sampled_images, NULL, NULL};
        VkResult vr;

        if ((vr = VK_CALL(vkAllocateDescriptorSets(device->vk_device, &alloc, &descriptor_heap->sampled_set))) < 0)
            return hresult_from_vk_result(vr);
        fill.dstSet = descriptor_heap->sampled_set;
        while (fill.dstArrayElement < descriptor_heap->sampled_count)
        {
            fill.descriptorCount = min(descriptor_heap->sampled_count - fill.dstArrayElement,
                    (uint32_t)ARRAY_SIZE(null_sampled_images));
            VK_CALL(vkUpdateDescriptorSets(device->vk_device, 1, &fill, 0, NULL));
            fill.dstArrayElement += fill.descriptorCount;
        }
    }

    return S_OK;
}

static HRESULT d3d12_descriptor_heap_init(struct d3d12_descriptor_heap *descriptor_heap,
        struct d3d12_device *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc)
{
    HRESULT hr;

    descriptor_heap->ID3D12DescriptorHeap_iface.lpVtbl = &d3d12_descriptor_heap_vtbl;
    descriptor_heap->refcount = 1;
    descriptor_heap->serial_id = vkd3d_atomic_increment_u64(&object_global_serial_id);

    descriptor_heap->desc = *desc;
    descriptor_heap->dirty_groups = NULL;
    descriptor_heap->displaced_views = NULL;
    descriptor_heap->displaced_views_count = 0;
    descriptor_heap->displaced_views_size = 0;

    if (FAILED(hr = vkd3d_private_store_init(&descriptor_heap->private_store)))
        return hr;

    descriptor_heap->use_vk_heaps = device->use_vk_heaps && (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
    if (FAILED(hr = d3d12_descriptor_heap_vk_descriptor_sets_init(descriptor_heap, device, desc)))
    {
        const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
        VK_CALL(vkDestroyDescriptorPool(device->vk_device, descriptor_heap->vk_descriptor_pool, NULL));
        vkd3d_free(descriptor_heap->sampled_active);
        vkd3d_private_store_destroy(&descriptor_heap->private_store);
        return hr;
    }
    vkd3d_mutex_init(&descriptor_heap->vk_sets_mutex);
    vkd3d_mutex_init(&descriptor_heap->displaced_views_mutex);

    d3d12_device_add_ref(descriptor_heap->device = device);

    return S_OK;
}

HRESULT d3d12_descriptor_heap_create(struct d3d12_device *device,
        const D3D12_DESCRIPTOR_HEAP_DESC *desc, struct d3d12_descriptor_heap **descriptor_heap)
{
    size_t max_descriptor_count, descriptor_size;
    struct d3d12_descriptor_heap *object;
    struct d3d12_desc *dst;
    unsigned int i;
    HRESULT hr;

    if (!(descriptor_size = d3d12_device_get_descriptor_handle_increment_size(device, desc->Type)))
    {
        WARN("No descriptor size for descriptor type %#x.\n", desc->Type);
        return E_INVALIDARG;
    }

    if ((desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV))
    {
        WARN("RTV/DSV descriptor heaps cannot be shader visible.\n");
        return E_INVALIDARG;
    }

    max_descriptor_count = (~(size_t)0 - sizeof(*object)) / descriptor_size;
    if (desc->NumDescriptors > max_descriptor_count)
    {
        WARN("Invalid descriptor count %u (max %zu).\n", desc->NumDescriptors, max_descriptor_count);
        return E_OUTOFMEMORY;
    }

    if (!(object = vkd3d_malloc(offsetof(struct d3d12_descriptor_heap,
            descriptors[descriptor_size * desc->NumDescriptors]))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = d3d12_descriptor_heap_init(object, device, desc)))
    {
        vkd3d_free(object);
        return hr;
    }

    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
    {
        dst = (struct d3d12_desc *)object->descriptors;
        for (i = 0; i < desc->NumDescriptors; ++i)
        {
            memset(&dst[i].s, 0, sizeof(dst[i].s));
            dst[i].index = i;
            dst[i].next = 0;
        }
        object->dirty_list_head = UINT_MAX;
        if (object->use_vk_heaps && desc->NumDescriptors >= 1024)
        {
            size_t count = (desc->NumDescriptors - 1) / VKD3D_DESCRIPTOR_DIRTY_GROUP_SIZE + 1;
            size_t size = offsetof(struct d3d12_descriptor_dirty_table, entries)
                    + count * sizeof(*object->dirty_groups->entries);

            if ((object->dirty_groups = vkd3d_calloc(1, size)))
                for (i = 0; i < ARRAY_SIZE(object->dirty_groups->locks); ++i)
                    vkd3d_mutex_init(&object->dirty_groups->locks[i].mutex);
        }
        if (getenv("WINE_SYNC_PROF"))
            ERR("VKD3D_HEAP_LOCKS heap=%p num=%u vk_sets=%p dirty=%p\n",
                    object, desc->NumDescriptors, &object->vk_sets_mutex, object->dirty_groups);

        if (object->use_vk_heaps && FAILED(hr = d3d12_device_add_descriptor_heap(device, object)))
        {
            d3d12_descriptor_heap_Release(&object->ID3D12DescriptorHeap_iface);
            return hr;
        }
    }
    else
    {
        memset(object->descriptors, 0, descriptor_size * desc->NumDescriptors);
    }

    TRACE("Created descriptor heap %p.\n", object);

    *descriptor_heap = object;

    return S_OK;
}

/* ID3D12QueryHeap */
static inline struct d3d12_query_heap *impl_from_ID3D12QueryHeap(ID3D12QueryHeap *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_query_heap, ID3D12QueryHeap_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_query_heap_QueryInterface(ID3D12QueryHeap *iface,
        REFIID iid, void **out)
{
    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_ID3D12QueryHeap)
            || IsEqualGUID(iid, &IID_ID3D12Pageable)
            || IsEqualGUID(iid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(iid, &IID_ID3D12Object)
            || IsEqualGUID(iid, &IID_IUnknown))
    {
        ID3D12QueryHeap_AddRef(iface);
        *out = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));

    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_query_heap_AddRef(ID3D12QueryHeap *iface)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&heap->refcount);

    TRACE("%p increasing refcount to %u.\n", heap, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d12_query_heap_Release(ID3D12QueryHeap *iface)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&heap->refcount);

    TRACE("%p decreasing refcount to %u.\n", heap, refcount);

    if (!refcount)
    {
        struct d3d12_device *device = heap->device;
        const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

        vkd3d_private_store_destroy(&heap->private_store);

        VK_CALL(vkDestroyQueryPool(device->vk_device, heap->vk_query_pool, NULL));

        vkd3d_free(heap);

        d3d12_device_release(device);
    }

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_query_heap_GetPrivateData(ID3D12QueryHeap *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&heap->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_query_heap_SetPrivateData(ID3D12QueryHeap *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&heap->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_query_heap_SetPrivateDataInterface(ID3D12QueryHeap *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&heap->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_query_heap_SetName(ID3D12QueryHeap *iface, const WCHAR *name)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, heap->device->wchar_size));

    return vkd3d_set_vk_object_name(heap->device, (uint64_t)heap->vk_query_pool,
            VK_DEBUG_REPORT_OBJECT_TYPE_QUERY_POOL_EXT, name);
}

static HRESULT STDMETHODCALLTYPE d3d12_query_heap_GetDevice(ID3D12QueryHeap *iface, REFIID iid, void **device)
{
    struct d3d12_query_heap *heap = impl_from_ID3D12QueryHeap(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(heap->device, iid, device);
}

static const struct ID3D12QueryHeapVtbl d3d12_query_heap_vtbl =
{
    /* IUnknown methods */
    d3d12_query_heap_QueryInterface,
    d3d12_query_heap_AddRef,
    d3d12_query_heap_Release,
    /* ID3D12Object methods */
    d3d12_query_heap_GetPrivateData,
    d3d12_query_heap_SetPrivateData,
    d3d12_query_heap_SetPrivateDataInterface,
    d3d12_query_heap_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_query_heap_GetDevice,
};

struct d3d12_query_heap *unsafe_impl_from_ID3D12QueryHeap(ID3D12QueryHeap *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == &d3d12_query_heap_vtbl);
    return impl_from_ID3D12QueryHeap(iface);
}

HRESULT d3d12_query_heap_create(struct d3d12_device *device, const D3D12_QUERY_HEAP_DESC *desc,
        struct d3d12_query_heap **heap)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct d3d12_query_heap *object;
    VkQueryPoolCreateInfo pool_info;
    unsigned int element_count;
    VkResult vr;
    HRESULT hr;

    element_count = DIV_ROUND_UP(desc->Count, sizeof(*object->availability_mask) * CHAR_BIT);
    if (!(object = vkd3d_malloc(offsetof(struct d3d12_query_heap, availability_mask[element_count]))))
        return E_OUTOFMEMORY;

    object->ID3D12QueryHeap_iface.lpVtbl = &d3d12_query_heap_vtbl;
    object->refcount = 1;
    object->device = device;
    memset(object->availability_mask, 0, element_count * sizeof(*object->availability_mask));

    pool_info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    pool_info.pNext = NULL;
    pool_info.flags = 0;
    pool_info.queryCount = desc->Count;

    switch (desc->Type)
    {
        case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
            pool_info.queryType = VK_QUERY_TYPE_OCCLUSION;
            pool_info.pipelineStatistics = 0;
            break;

        case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
            pool_info.queryType = VK_QUERY_TYPE_TIMESTAMP;
            pool_info.pipelineStatistics = 0;
            break;

        case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
            pool_info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            pool_info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT
                    | VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
            break;

        case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
            if (!device->vk_info.transform_feedback_queries)
            {
                FIXME("Transform feedback queries are not supported by Vulkan implementation.\n");
                vkd3d_free(object);
                return E_NOTIMPL;
            }

            pool_info.queryType = VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT;
            pool_info.pipelineStatistics = 0;
            break;

        default:
            WARN("Invalid query heap type %u.\n", desc->Type);
            vkd3d_free(object);
            return E_INVALIDARG;
    }

    if (FAILED(hr = vkd3d_private_store_init(&object->private_store)))
    {
        vkd3d_free(object);
        return hr;
    }

    if ((vr = VK_CALL(vkCreateQueryPool(device->vk_device, &pool_info, NULL, &object->vk_query_pool))) < 0)
    {
        WARN("Failed to create Vulkan query pool, vr %d.\n", vr);
        vkd3d_private_store_destroy(&object->private_store);
        vkd3d_free(object);
        return hresult_from_vk_result(vr);
    }
    object->count = desc->Count;

    d3d12_device_add_ref(device);

    TRACE("Created query heap %p.\n", object);

    *heap = object;

    return S_OK;
}

static HRESULT vkd3d_init_null_resources_data(struct vkd3d_null_resources *null_resource,
        struct d3d12_device *device)
{
    const bool use_sparse_resources = device->vk_info.sparse_properties.residencyNonResidentStrict;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    static const VkClearColorValue clear_color = {{0}};
    VkCommandBufferAllocateInfo command_buffer_info;
    VkCommandPool vk_command_pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo command_pool_info;
    VkDevice vk_device = device->vk_device;
    VkCommandBufferBeginInfo begin_info;
    VkCommandBuffer vk_command_buffer;
    VkFence vk_fence = VK_NULL_HANDLE;
    VkImageSubresourceRange range;
    VkImageMemoryBarrier barrier;
    VkFenceCreateInfo fence_info;
    struct vkd3d_queue *queue;
    VkSubmitInfo submit_info;
    VkQueue vk_queue;
    VkResult vr;

    queue = d3d12_device_get_vkd3d_queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);

    command_pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    command_pool_info.pNext = NULL;
    command_pool_info.flags = 0;
    command_pool_info.queueFamilyIndex = queue->vk_family_index;

    if ((vr = VK_CALL(vkCreateCommandPool(vk_device, &command_pool_info, NULL, &vk_command_pool))) < 0)
    {
        WARN("Failed to create Vulkan command pool, vr %d.\n", vr);
        goto done;
    }

    command_buffer_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    command_buffer_info.pNext = NULL;
    command_buffer_info.commandPool = vk_command_pool;
    command_buffer_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_buffer_info.commandBufferCount = 1;

    if ((vr = VK_CALL(vkAllocateCommandBuffers(vk_device, &command_buffer_info, &vk_command_buffer))) < 0)
    {
        WARN("Failed to allocate Vulkan command buffer, vr %d.\n", vr);
        goto done;
    }

    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.pNext = NULL;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    begin_info.pInheritanceInfo = NULL;

    if ((vr = VK_CALL(vkBeginCommandBuffer(vk_command_buffer, &begin_info))) < 0)
    {
        WARN("Failed to begin command buffer, vr %d.\n", vr);
        goto done;
    }

    if (null_resource->vk_clear_source)
        VK_CALL(vkCmdFillBuffer(vk_command_buffer, null_resource->vk_clear_source, 0, VK_WHOLE_SIZE, 0));
    if (!null_resource->vk_buffer)
        goto end_recording;

    /* fill buffer */
    VK_CALL(vkCmdFillBuffer(vk_command_buffer, null_resource->vk_buffer, 0, VK_WHOLE_SIZE, 0x00000000));

    if (use_sparse_resources)
    {
        /* transition 2D UAV image */
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.pNext = NULL;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = null_resource->vk_2d_storage_image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

        VK_CALL(vkCmdPipelineBarrier(vk_command_buffer,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                0, NULL, 0, NULL, 1, &barrier));
    }
    else
    {
        /* fill UAV buffer */
        VK_CALL(vkCmdFillBuffer(vk_command_buffer,
                null_resource->vk_storage_buffer, 0, VK_WHOLE_SIZE, 0x00000000));

        /* clear 2D UAV image */
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.pNext = NULL;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = null_resource->vk_2d_storage_image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

        VK_CALL(vkCmdPipelineBarrier(vk_command_buffer,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, NULL, 0, NULL, 1, &barrier));

        range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel = 0;
        range.levelCount = 1;
        range.baseArrayLayer = 0;
        range.layerCount = 1;

        VK_CALL(vkCmdClearColorImage(vk_command_buffer,
                null_resource->vk_2d_storage_image, VK_IMAGE_LAYOUT_GENERAL, &clear_color, 1, &range));
    }

    /* transition 2D SRV image */
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.pNext = NULL;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = null_resource->vk_2d_image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

    VK_CALL(vkCmdPipelineBarrier(vk_command_buffer,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
            0, NULL, 0, NULL, 1, &barrier));

end_recording:
    if (null_resource->vk_clear_source)
    {
        const VkMemoryBarrier memory = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT};

        VK_CALL(vkCmdPipelineBarrier(vk_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memory, 0, NULL, 0, NULL));
    }
    if ((vr = VK_CALL(vkEndCommandBuffer(vk_command_buffer))) < 0)
    {
        WARN("Failed to end command buffer, vr %d.\n", vr);
        goto done;
    }

    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.pNext = NULL;
    fence_info.flags = 0;

    if ((vr = VK_CALL(vkCreateFence(device->vk_device, &fence_info, NULL, &vk_fence))) < 0)
    {
        WARN("Failed to create Vulkan fence, vr %d.\n", vr);
        goto done;
    }

    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.pNext = NULL;
    submit_info.waitSemaphoreCount = 0;
    submit_info.pWaitSemaphores = NULL;
    submit_info.pWaitDstStageMask = NULL;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &vk_command_buffer;
    submit_info.signalSemaphoreCount = 0;
    submit_info.pSignalSemaphores = NULL;

    if (!(vk_queue = vkd3d_queue_acquire(queue)))
    {
        WARN("Failed to acquire queue %p.\n", queue);
        vr = VK_ERROR_DEVICE_LOST;
        goto done;
    }

    vr = VK_CALL(vkQueueSubmit(vk_queue, 1, &submit_info, vk_fence));
    vkd3d_queue_release(queue);
    if (vr < 0)
    {
        ERR("Failed to submit, vr %d.\n", vr);
        goto done;
    }

    vr = VK_CALL(vkWaitForFences(device->vk_device, 1, &vk_fence, VK_FALSE, ~(uint64_t)0));
    if (vr != VK_SUCCESS)
        WARN("Failed to wait for fence, vr %d.\n", vr);

done:
    VK_CALL(vkDestroyCommandPool(vk_device, vk_command_pool, NULL));
    VK_CALL(vkDestroyFence(vk_device, vk_fence, NULL));

    return hresult_from_vk_result(vr);
}

HRESULT vkd3d_init_null_resources(struct vkd3d_null_resources *null_resources,
        struct d3d12_device *device)
{
    const bool use_sparse_resources = device->vk_info.sparse_properties.residencyNonResidentStrict;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    D3D12_HEAP_PROPERTIES heap_properties;
    D3D12_RESOURCE_DESC1 resource_desc;
    HRESULT hr;

    TRACE("Creating resources for NULL views.\n");

    memset(null_resources, 0, sizeof(*null_resources));

    memset(&heap_properties, 0, sizeof(heap_properties));
    heap_properties.Type = D3D12_HEAP_TYPE_DEFAULT;

    /* buffer */
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resource_desc.Alignment = 0;
    resource_desc.Width = VKD3D_NULL_BUFFER_SIZE;
    resource_desc.Height = 1;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = DXGI_FORMAT_UNKNOWN;
    resource_desc.SampleDesc.Count = 1;
    resource_desc.SampleDesc.Quality = 0;
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resource_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    memset(&resource_desc.SamplerFeedbackMipRegion, 0, sizeof(resource_desc.SamplerFeedbackMipRegion));

    if (device->vk_info.indirect_copy_queues)
    {
        VkBufferDeviceAddressInfo info = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};

        resource_desc.Width = VKD3D_VOLATILE_CLEAR_MAX_SPAN;
        if (SUCCEEDED(vkd3d_create_buffer(device, &heap_properties, D3D12_HEAP_FLAG_NONE,
                &resource_desc, &null_resources->vk_clear_source)))
        {
            if (SUCCEEDED(vkd3d_allocate_buffer_memory(device, null_resources->vk_clear_source,
                    &heap_properties, D3D12_HEAP_FLAG_NONE, &null_resources->vk_clear_source_memory, NULL, NULL)))
            {
                info.buffer = null_resources->vk_clear_source;
                null_resources->clear_source_address = VK_CALL(vkGetBufferDeviceAddressKHR(device->vk_device, &info));
            }
            else
            {
                VK_CALL(vkDestroyBuffer(device->vk_device, null_resources->vk_clear_source, NULL));
                null_resources->vk_clear_source = VK_NULL_HANDLE;
            }
        }
        resource_desc.Width = VKD3D_NULL_BUFFER_SIZE;
    }

    if (device->vk_info.EXT_robustness2) goto init_data;

    if (FAILED(hr = vkd3d_create_buffer(device, &heap_properties, D3D12_HEAP_FLAG_NONE,
            &resource_desc, &null_resources->vk_buffer)))
        goto fail;
    if (FAILED(hr = vkd3d_allocate_buffer_memory(device, null_resources->vk_buffer,
            &heap_properties, D3D12_HEAP_FLAG_NONE, &null_resources->vk_buffer_memory, NULL, NULL)))
        goto fail;

    /* buffer UAV */
    resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(hr = vkd3d_create_buffer(device, use_sparse_resources ? NULL : &heap_properties, D3D12_HEAP_FLAG_NONE,
            &resource_desc, &null_resources->vk_storage_buffer)))
        goto fail;
    if (!use_sparse_resources && FAILED(hr = vkd3d_allocate_buffer_memory(device, null_resources->vk_storage_buffer,
            &heap_properties, D3D12_HEAP_FLAG_NONE, &null_resources->vk_storage_buffer_memory, NULL, NULL)))
        goto fail;

    /* 2D SRV */
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource_desc.Alignment = 0;
    resource_desc.Width = 1;
    resource_desc.Height = 1;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = VKD3D_NULL_VIEW_FORMAT;
    resource_desc.SampleDesc.Count = 1;
    resource_desc.SampleDesc.Quality = 0;
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    resource_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    if (FAILED(hr = vkd3d_create_image(device, &heap_properties, D3D12_HEAP_FLAG_NONE,
            &resource_desc, NULL, &null_resources->vk_2d_image)))
        goto fail;
    if (FAILED(hr = vkd3d_allocate_image_memory(device, null_resources->vk_2d_image,
            &heap_properties, D3D12_HEAP_FLAG_NONE, &null_resources->vk_2d_image_memory, NULL, NULL)))
        goto fail;

    /* 2D UAV */
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource_desc.Alignment = 0;
    resource_desc.Width = 1;
    resource_desc.Height = 1;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = VKD3D_NULL_VIEW_FORMAT;
    resource_desc.SampleDesc.Count = 1;
    resource_desc.SampleDesc.Quality = 0;
    resource_desc.Layout = use_sparse_resources
            ? D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(hr = vkd3d_create_image(device, use_sparse_resources ? NULL : &heap_properties, D3D12_HEAP_FLAG_NONE,
            &resource_desc, NULL, &null_resources->vk_2d_storage_image)))
        goto fail;
    if (!use_sparse_resources && FAILED(hr = vkd3d_allocate_image_memory(device, null_resources->vk_2d_storage_image,
            &heap_properties, D3D12_HEAP_FLAG_NONE, &null_resources->vk_2d_storage_image_memory, NULL, NULL)))
        goto fail;

    /* set Vulkan object names */
    vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_buffer,
            VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT, "NULL buffer");
    vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_buffer_memory,
            VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_MEMORY_EXT, "NULL memory");
    vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_storage_buffer,
            VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT, "NULL UAV buffer");
    vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_2d_image,
            VK_DEBUG_REPORT_OBJECT_TYPE_IMAGE_EXT, "NULL 2D SRV image");
    vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_2d_image_memory,
            VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_MEMORY_EXT, "NULL 2D SRV memory");
    vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_2d_storage_image,
            VK_DEBUG_REPORT_OBJECT_TYPE_IMAGE_EXT, "NULL 2D UAV image");
    if (!use_sparse_resources)
    {
        vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_storage_buffer_memory,
                VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_MEMORY_EXT, "NULL UAV buffer memory");
        vkd3d_set_vk_object_name_utf8(device, (uint64_t)null_resources->vk_2d_storage_image_memory,
                VK_DEBUG_REPORT_OBJECT_TYPE_DEVICE_MEMORY_EXT, "NULL 2D UAV memory");
    }

init_data:
    if (!null_resources->vk_buffer && !null_resources->vk_clear_source)
        return S_OK;
    if (SUCCEEDED(hr = vkd3d_init_null_resources_data(null_resources, device)))
        return S_OK;

fail:
    ERR("Failed to initialise NULL resources, hr %s.\n", debugstr_hresult(hr));
    vkd3d_destroy_null_resources(null_resources, device);
    return hr;
}

void vkd3d_destroy_null_resources(struct vkd3d_null_resources *null_resources,
        struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

    VK_CALL(vkDestroyBuffer(device->vk_device, null_resources->vk_clear_source, NULL));
    VK_CALL(vkFreeMemory(device->vk_device, null_resources->vk_clear_source_memory, NULL));
    VK_CALL(vkDestroyBuffer(device->vk_device, null_resources->vk_buffer, NULL));
    VK_CALL(vkFreeMemory(device->vk_device, null_resources->vk_buffer_memory, NULL));

    VK_CALL(vkDestroyBuffer(device->vk_device, null_resources->vk_storage_buffer, NULL));
    VK_CALL(vkFreeMemory(device->vk_device, null_resources->vk_storage_buffer_memory, NULL));

    VK_CALL(vkDestroyImage(device->vk_device, null_resources->vk_2d_image, NULL));
    VK_CALL(vkFreeMemory(device->vk_device, null_resources->vk_2d_image_memory, NULL));

    VK_CALL(vkDestroyImage(device->vk_device, null_resources->vk_2d_storage_image, NULL));
    VK_CALL(vkFreeMemory(device->vk_device, null_resources->vk_2d_storage_image_memory, NULL));

    memset(null_resources, 0, sizeof(*null_resources));
}
