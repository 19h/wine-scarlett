/* Check the native lifetime of Scarlett descriptors at the Vulkan boundary. */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>
#include "wine/d3d12_private.h"
#include "vkd3d.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d failed: %s\n", __LINE__, #x); return 1; } } while (0)
enum { LEVELS = 7, VIEWS = LEVELS * 2, SLOT = 7 };
static PFN_vkGetInstanceProcAddr get_instance_proc;
static PFN_vkGetDeviceProcAddr get_device_proc;
static PFN_vkCreateSemaphore create_semaphore_fn;
static PFN_vkGetSemaphoreCounterValueKHR get_counter_fn;
static BOOL fail_timeline;
static volatile LONG fail_counter, timeline_errors, counter_errors;
static PFN_vkCreateImage create_image_fn;
static PFN_vkDestroyImage destroy_image_fn;
static PFN_vkAllocateMemory allocate_memory_fn;
static PFN_vkFreeMemory free_memory_fn;
static PFN_vkCreateImageView create_view;
static PFN_vkDestroyImageView destroy_view;
static PFN_vkUpdateDescriptorSets update_sets;
static PFN_vkCreateBufferView create_buffer_view_fn;
static PFN_vkDestroyBufferView destroy_buffer_view_fn;
static PFN_vkDestroyBuffer destroy_buffer_fn;
static VkBufferView uav_counter_view;
static VkBuffer uav_counter_buffer;
static volatile LONG track_uav, uav_seq, counter_view_destroyed, counter_buffer_destroyed;

static VkImageView views[VIEWS], current, sampled_current, placed_vk_view;
static VkImage placed_vk_image;
static VkDeviceMemory placed_vk_memory;
static VkBufferView texel_current;
static VkDescriptorSet sampled_set;
static volatile LONG tracking, creating_heap, created, destroyed, early, published, errors;
static volatile LONG creating_placed, placed_tracking, placed_seq;
static volatile LONG placed_view_destroy_seq, placed_image_destroy_seq, placed_mem_free_seq;
static HANDLE changed;
static HANDLE resume_update;
static volatile LONG cbv_phase;
static VkDescriptorBufferInfo first_cbv, last_cbv;

static VkResult WINAPI create_buffer_view(VkDevice device, const VkBufferViewCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkBufferView *view)
{
    VkResult vr = create_buffer_view_fn(device, info, allocator, view);

    if (vr == VK_SUCCESS && InterlockedCompareExchange(&track_uav, 0, 0)
            && info->format == VK_FORMAT_R32_UINT && info->range == sizeof(UINT))
    {
        uav_counter_view = *view;
        uav_counter_buffer = info->buffer;
    }
    return vr;
}

static void WINAPI destroy_buffer_view(VkDevice device, VkBufferView view, const VkAllocationCallbacks *allocator)
{
    if (InterlockedCompareExchange(&track_uav, 0, 0) && view && view == uav_counter_view)
        InterlockedExchange(&counter_view_destroyed, InterlockedIncrement(&uav_seq));
    destroy_buffer_view_fn(device, view, allocator);
}

static void WINAPI destroy_buffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator)
{
    if (InterlockedCompareExchange(&track_uav, 0, 0) && buffer && buffer == uav_counter_buffer)
        InterlockedExchange(&counter_buffer_destroyed, InterlockedIncrement(&uav_seq));
    destroy_buffer_fn(device, buffer, allocator);
}

static VkResult WINAPI create_semaphore(VkDevice device, const VkSemaphoreCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkSemaphore *semaphore)
{
    const VkSemaphoreTypeCreateInfoKHR *type = info->pNext;

    if (fail_timeline && type && type->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_KHR
            && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE_KHR)
    {
        InterlockedIncrement(&timeline_errors);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return create_semaphore_fn(device, info, allocator, semaphore);
}

static VkResult WINAPI get_counter(VkDevice device, VkSemaphore semaphore, uint64_t *value)
{
    if (InterlockedCompareExchange(&fail_counter, 0, 0))
    {
        *value = UINT64_MAX;
        InterlockedIncrement(&counter_errors);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return get_counter_fn(device, semaphore, value);
}

static VkResult WINAPI create_image(VkDevice device, const VkImageCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkImage *out)
{
    VkResult vr = create_image_fn(device, info, allocator, out);

    if (vr == VK_SUCCESS && InterlockedCompareExchange(&creating_placed, 0, 0) == 1)
        placed_vk_image = *out;
    return vr;
}

static void WINAPI destroy_image(VkDevice device, VkImage image, const VkAllocationCallbacks *allocator)
{
    if (image && InterlockedCompareExchange(&placed_tracking, 0, 0) && image == placed_vk_image)
        placed_image_destroy_seq = InterlockedIncrement(&placed_seq);
    destroy_image_fn(device, image, allocator);
}

static VkResult WINAPI allocate_memory(VkDevice device, const VkMemoryAllocateInfo *info,
        const VkAllocationCallbacks *allocator, VkDeviceMemory *out)
{
    VkResult vr = allocate_memory_fn(device, info, allocator, out);

    if (vr == VK_SUCCESS && InterlockedCompareExchange(&creating_placed, 0, 0) == 1)
        placed_vk_memory = *out;
    return vr;
}

static void WINAPI free_memory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator)
{
    if (memory && InterlockedCompareExchange(&placed_tracking, 0, 0) && memory == placed_vk_memory)
        placed_mem_free_seq = InterlockedIncrement(&placed_seq);
    free_memory_fn(device, memory, allocator);
}

static VkResult WINAPI create_image_view(VkDevice device, const VkImageViewCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkImageView *out)
{
    VkResult vr = create_view(device, info, allocator, out);

    if (vr == VK_SUCCESS)
    {
        if (InterlockedCompareExchange(&tracking, 0, 0))
            InterlockedIncrement(&created);
        if (InterlockedCompareExchange(&creating_placed, 0, 0) == 2)
            placed_vk_view = *out;
    }
    return vr;
}

static void WINAPI destroy_image_view(VkDevice device, VkImageView view, const VkAllocationCallbacks *allocator)
{
    unsigned int i;

    if (view && InterlockedCompareExchange(&placed_tracking, 0, 0) && view == placed_vk_view)
        placed_view_destroy_seq = InterlockedIncrement(&placed_seq);
    if (view && InterlockedCompareExchange(&tracking, 0, 0))
    {
        for (i = 0; i < VIEWS; ++i)
        {
            if (views[i] != view) continue;
            views[i] = VK_NULL_HANDLE;
            if (InterlockedCompareExchange(&tracking, 0, 0) == 1) InterlockedIncrement(&early);
            InterlockedIncrement(&destroyed);
            break;
        }
    }
    destroy_view(device, view, allocator);
}

static void WINAPI update_descriptors(VkDevice device, uint32_t count, const VkWriteDescriptorSet *writes,
        uint32_t copy_count, const VkCopyDescriptorSet *copies)
{
    unsigned int i;
    BOOL found = FALSE, sampled_found = FALSE;
    BOOL finish_cbv = FALSE;

    if (InterlockedCompareExchange(&cbv_phase, 0, 0))
    {
        for (i = 0; i < count; ++i)
        {
            const VkWriteDescriptorSet *w = &writes[i];
            const VkDescriptorBufferInfo *info;

            if (w->descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || w->dstArrayElement > SLOT
                    || SLOT - w->dstArrayElement >= w->descriptorCount)
                continue;
            info = &w->pBufferInfo[SLOT - w->dstArrayElement];
            if (InterlockedCompareExchange(&cbv_phase, 2, 1) == 1)
            {
                /* The worker has read the live pointer but has not yet
                 * passed it to Vulkan. Let the producer overwrite it. */
                first_cbv = *info;
                SetEvent(changed);
                if (WaitForSingleObject(resume_update, 5000) != WAIT_OBJECT_0
                        || info->buffer != first_cbv.buffer || info->offset != first_cbv.offset
                        || info->range != first_cbv.range)
                    InterlockedIncrement(&errors);
            }
            else
            {
                last_cbv = *info;
                finish_cbv = TRUE;
            }
        }
    }

    update_sets(device, count, writes, copy_count, copies);
    if (InterlockedCompareExchange(&track_uav, 0, 0))
    {
        for (i = 0; i < count; ++i)
        {
            const VkWriteDescriptorSet *w = &writes[i];

            if (w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && w->dstArrayElement <= SLOT
                    && SLOT - w->dstArrayElement < w->descriptorCount
                    && w->pTexelBufferView[SLOT - w->dstArrayElement] == uav_counter_view)
                SetEvent(changed);
        }
    }
    if (finish_cbv)
    {
        InterlockedExchange(&cbv_phase, 0);
        SetEvent(changed);
    }
    if (InterlockedCompareExchange(&creating_heap, 0, 0))
    {
        if (count && writes[0].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)
            sampled_set = writes[0].dstSet;
        return;
    }
    if (!InterlockedCompareExchange(&tracking, 0, 0))
        return;
    for (i = 0; i < count; ++i)
    {
        const VkWriteDescriptorSet *w = &writes[i];

        if (w->dstArrayElement > SLOT || SLOT - w->dstArrayElement >= w->descriptorCount) continue;
        if (sampled_set && w->dstSet == sampled_set)
        {
            if (sampled_found)
                InterlockedIncrement(&errors);
            else if (w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                    || w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
            {
                sampled_current = w->pImageInfo[SLOT - w->dstArrayElement].imageView;
                texel_current = VK_NULL_HANDLE;
                sampled_found = TRUE;
            }
            else if (w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                    || w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
            {
                texel_current = w->pTexelBufferView[SLOT - w->dstArrayElement];
                sampled_current = VK_NULL_HANDLE;
                sampled_found = TRUE;
            }
            else
            {
                InterlockedIncrement(&errors);
            }
            continue;
        }
        if (w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                || w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                || w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                || w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
        {
            if (found) InterlockedIncrement(&errors);
            current = VK_NULL_HANDLE;
            found = TRUE;
            continue;
        }
        if (w->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && w->descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
            continue;
        if (found) InterlockedIncrement(&errors);
        current = w->pImageInfo[SLOT - w->dstArrayElement].imageView;
        found = TRUE;
    }
    if (found)
    {
        InterlockedIncrement(&published);
        SetEvent(changed);
    }
}

static PFN_vkVoidFunction WINAPI device_proc(VkDevice device, const char *name)
{
    PFN_vkVoidFunction orig = get_device_proc(device, name);

    if (orig && !strcmp(name, "vkCreateBufferView"))
    {
        create_buffer_view_fn = (void *)orig;
        return (PFN_vkVoidFunction)create_buffer_view;
    }
    if (orig && !strcmp(name, "vkDestroyBufferView"))
    {
        destroy_buffer_view_fn = (void *)orig;
        return (PFN_vkVoidFunction)destroy_buffer_view;
    }
    if (orig && !strcmp(name, "vkDestroyBuffer"))
    {
        destroy_buffer_fn = (void *)orig;
        return (PFN_vkVoidFunction)destroy_buffer;
    }
    if (orig && !strcmp(name, "vkCreateSemaphore"))
    {
        create_semaphore_fn = (void *)orig;
        return (PFN_vkVoidFunction)create_semaphore;
    }
    if (orig && !strcmp(name, "vkGetSemaphoreCounterValueKHR"))
    {
        get_counter_fn = (void *)orig;
        return (PFN_vkVoidFunction)get_counter;
    }
    if (!strcmp(name, "vkCreateImage"))
    {
        create_image_fn = (void *)orig;
        return (PFN_vkVoidFunction)create_image;
    }
    if (!strcmp(name, "vkDestroyImage"))
    {
        destroy_image_fn = (void *)orig;
        return (PFN_vkVoidFunction)destroy_image;
    }
    if (!strcmp(name, "vkAllocateMemory"))
    {
        allocate_memory_fn = (void *)orig;
        return (PFN_vkVoidFunction)allocate_memory;
    }
    if (!strcmp(name, "vkFreeMemory"))
    {
        free_memory_fn = (void *)orig;
        return (PFN_vkVoidFunction)free_memory;
    }
    if (!strcmp(name, "vkCreateImageView"))
    {
        create_view = (void *)orig;
        return (PFN_vkVoidFunction)create_image_view;
    }
    if (!strcmp(name, "vkDestroyImageView"))
    {
        destroy_view = (void *)orig;
        return (PFN_vkVoidFunction)destroy_image_view;
    }
    if (!strcmp(name, "vkUpdateDescriptorSets"))
    {
        update_sets = (void *)orig;
        return (PFN_vkVoidFunction)update_descriptors;
    }
    return orig;
}

static PFN_vkVoidFunction WINAPI instance_proc(VkInstance instance, const char *name)
{
    PFN_vkVoidFunction orig = get_instance_proc(instance, name);

    if (!strcmp(name, "vkGetDeviceProcAddr"))
    {
        get_device_proc = (void *)orig;
        return (PFN_vkVoidFunction)device_proc;
    }
    return orig;
}

static int prepare_uav_counter(ID3D12Device *device, ID3D12DescriptorHeap **out)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, .NumDescriptors = SLOT + 1};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 8192,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
            .Buffer = {.NumElements = 64, .StructureByteStride = 16, .CounterOffsetInBytes = 4096}};
    D3D12_CPU_DESCRIPTOR_HANDLE src, dst;
    ID3D12DescriptorHeap *cpu, *gpu;
    ID3D12Resource *data, *counter;

    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &hp, 0, &rd,
            D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&data)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &hp, 0, &rd,
            D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&counter)));
    CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&cpu)));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&gpu)));
    src = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(cpu);
    dst = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(gpu);
    dst.ptr += SLOT * ID3D12Device_GetDescriptorHandleIncrementSize(device, hd.Type);
    ResetEvent(changed);
    InterlockedExchange(&track_uav, 1);
    ID3D12Device_CreateUnorderedAccessView(device, data, counter, &uav, src);
    CHECK(uav_counter_view && uav_counter_buffer);
    ID3D12Device_CopyDescriptorsSimple(device, 1, dst, src, hd.Type);
    CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
    CHECK(!ID3D12DescriptorHeap_Release(cpu));
    CHECK(!ID3D12Resource_Release(counter));
    CHECK(!counter_buffer_destroyed);
    CHECK(!counter_view_destroyed);
    CHECK(!ID3D12Resource_Release(data));
    CHECK(!counter_view_destroyed && !counter_buffer_destroyed);
    *out = gpu;
    return 0;
}

static int check_concurrent_cbvs(HMODULE backend, ID3D12Device *device)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 1024,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    void (CDECL *set_group_batch)(ID3D12DescriptorHeap *);
    void (CDECL *enable_transient)(ID3D12Resource *);
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    ID3D12DescriptorHeap *heap;
    ID3D12Resource *buffer;
    unsigned int pass, i;

    CHECK((set_group_batch = (void *)GetProcAddress(backend, "vkd3d_set_descriptor_group_batch")));
    CHECK((enable_transient = (void *)GetProcAddress(backend, "vkd3d_enable_transient_buffer_srv_cache")));
    CHECK((resume_update = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &hp, 0, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&buffer)));
    /* A transient descriptor has no backing owner. Its CPU payload still
     * has to outlive the update, even on a small ungrouped heap. */
    enable_transient(buffer);
    for (pass = 0; pass < 2; ++pass)
    {
        hd.NumDescriptors = pass ? 2048 : SLOT + 1;
        CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap)));
        dst = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
        dst.ptr += SLOT * ID3D12Device_GetDescriptorHandleIncrementSize(device, hd.Type);
        cbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buffer);
        cbv.SizeInBytes = 256;
        ResetEvent(changed);
        InterlockedExchange(&cbv_phase, 1);
        ID3D12Device_CreateConstantBufferView(device, &cbv, dst);
        CHECK(WaitForSingleObject(changed, 5000) == WAIT_OBJECT_0);
        if (pass) set_group_batch(heap);
        for (i = 0; i < 4096; ++i)
        {
            cbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buffer) + 256 * (1 + (i & 1));
            ID3D12Device_CreateConstantBufferView(device, &cbv, dst);
        }
        if (pass) set_group_batch(NULL);
        SetEvent(resume_update);
        CHECK(WaitForSingleObject(changed, 5000) == WAIT_OBJECT_0);
        CHECK(!errors && !cbv_phase && first_cbv.buffer && first_cbv.buffer == last_cbv.buffer
                && first_cbv.range == 256 && last_cbv.range == 256 && last_cbv.offset == first_cbv.offset + 512);
        CHECK(!ID3D12DescriptorHeap_Release(heap));
    }
    CHECK(!ID3D12Resource_Release(buffer));
    CloseHandle(resume_update);
    return 0;
}

static HRESULT signal_event(HANDLE event)
{
    return SetEvent(event) ? S_OK : E_FAIL;
}

int main(int argc, char **argv)
{
    const struct vkd3d_application_info app = {.type = VKD3D_STRUCTURE_TYPE_APPLICATION_INFO,
            .api_version = VKD3D_API_VERSION_1_2};
    const struct vkd3d_instance_create_info instance_info = {.type = VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .next = &app, .pfn_signal_event = signal_event, .wchar_size = sizeof(WCHAR),
            .pfn_vkGetInstanceProcAddr = instance_proc};
    const struct vkd3d_device_create_info info = {.type = VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .minimum_feature_level = D3D_FEATURE_LEVEL_11_0, .instance_create_info = &instance_info};
    D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            .NumDescriptors = SLOT + 1, .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 128,
            .Height = 128, .DepthOrArraySize = 1, .MipLevels = LEVELS, .SampleDesc = {1, 0},
            .Format = DXGI_FORMAT_R32_UINT, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {.Format = rd.Format, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D = {.MipLevels = 1}};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.Format = rd.Format, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
    void *(CDECL *prepare)(ID3D12Device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *);
    void (CDECL *publish)(ID3D12Device *, void *, uintptr_t);
    wine_d3d12_set_scarlett_descriptor_table set_table;
    PFN_vkd3d_create_device create;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    ID3D12DescriptorHeap *heap;
    ID3D12Resource *image;
    ID3D12Device *device;
    HMODULE backend, vulkan;
    BOOL test_counter = argc == 2 && !strcmp(argv[1], "--counter-failure");
    unsigned int pass, i, j;
    void *view;

    CHECK((changed = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK((backend = LoadLibraryA("wined3d.dll")) && (vulkan = LoadLibraryA("vulkan-1.dll")));
    CHECK((get_instance_proc = (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr")));
    CHECK((create = (void *)GetProcAddress(backend, "vkd3d_create_device")));
    CHECK((prepare = (void *)GetProcAddress(backend, "vkd3d_prepare_cached_texture_srv")));
    CHECK((publish = (void *)GetProcAddress(backend, "vkd3d_publish_texture_srv")));
    if ((fail_timeline = argc == 2 && !strcmp(argv[1], "--timeline-failure")))
    {
        CHECK(FAILED(create(&info, &IID_ID3D12Device, (void **)&device)));
        CHECK(timeline_errors);
        CloseHandle(changed);
        puts("Missing retirement timeline rejected.");
        return 0;
    }
    CHECK(SUCCEEDED(create(&info, &IID_ID3D12Device, (void **)&device)));
    CHECK(SUCCEEDED(ID3D12Device_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SCARLETT_DESCRIPTOR_TABLES,
            &set_table, sizeof(set_table))) && set_table);
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &hp, 0, &rd, D3D12_RESOURCE_STATE_COMMON,
            NULL, &IID_ID3D12Resource, (void **)&image)));
    InterlockedExchange(&creating_heap, 1);
    CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap)));
    InterlockedExchange(&creating_heap, 0);
    dst = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
    dst.ptr += SLOT * ID3D12Device_GetDescriptorHandleIncrementSize(device, hd.Type);

    /* Each publication displaces the previous CPU descriptor. No CPU copy
     * keeps it alive. Go past the old four-entry cache, then revisit the
     * same views via both the ordinary and prepared SRV paths. */
    InterlockedExchange(&tracking, 1);
    for (pass = 0; pass < 3; ++pass)
    {
        for (i = 0; i < VIEWS; ++i)
        {
            if (i & 1)
            {
                uav.Texture2D.MipSlice = i / 2;
                ID3D12Device_CreateUnorderedAccessView(device, image, NULL, &uav, dst);
            }
            else
            {
                srv.Texture2D.MostDetailedMip = i / 2;
                if (pass == 1) ID3D12Device_CreateShaderResourceView(device, image, &srv, dst);
                else
                {
                    CHECK((view = prepare(device, image, &srv)));
                    publish(device, view, dst.ptr);
                }
            }
            CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
            CHECK(current && !errors);
            if (sampled_set) CHECK(sampled_current == current && !texel_current);
            if (pass) CHECK(views[i] == current);
            else
            {
                for (j = 0; j < i; ++j) CHECK(current != views[j]);
                views[i] = current;
            }
            CHECK(!early);
        }
    }
    if (sampled_set)
    {
        D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 256,
                .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        D3D12_SHADER_RESOURCE_VIEW_DESC bsrv = {.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
                .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
                .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                .Buffer = {.NumElements = 4}};
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {.SizeInBytes = 256};
        ID3D12Resource *buf;

        CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &hp, 0, &bd,
                D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&buf)));
        cbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buf);
        ID3D12Device_CreateShaderResourceView(device, buf, &bsrv, dst);
        CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
        CHECK(texel_current != VK_NULL_HANDLE && !sampled_current && !errors);
        ID3D12Device_CreateConstantBufferView(device, &cbv, dst);
        CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
        CHECK(!texel_current && !sampled_current && !errors);
        CHECK(!ID3D12Resource_Release(buf));
        published -= 2;
    }
    ID3D12Device_CreateShaderResourceView(device, NULL, &srv, dst);
    CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
    CHECK(!current && (!sampled_set || !sampled_current) && published == VIEWS * 3 + 1 && created == VIEWS && !early);
    CHECK(!ID3D12DescriptorHeap_Release(heap));
    CHECK(!destroyed);
    InterlockedExchange(&tracking, 2);
    CHECK(!ID3D12Resource_Release(image));
    CHECK(destroyed == VIEWS);
    InterlockedExchange(&tracking, 0);

    /* A placed texture view surviving in a shader-visible descriptor heap past
     * both ID3D12Resource::Release and ID3D12Heap::Release must retain the
     * underlying VkImage and VkDeviceMemory until the view itself is destroyed,
     * then tear down in strict Vulkan order: view -> image -> memory. */
    {
        D3D12_HEAP_DESC phd = {.SizeInBytes = 1u << 20, .Properties = hp,
                .Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
        D3D12_RESOURCE_DESC prd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64,
                .Height = 64, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
                .Format = DXGI_FORMAT_R8G8B8A8_UNORM};
        D3D12_SHADER_RESOURCE_VIEW_DESC psrv = {.Format = prd.Format,
                .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
                .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                .Texture2D = {.MipLevels = 1}};
        ID3D12DescriptorHeap *placed_dh, *counter_dh;
        ID3D12Resource *placed_image;
        ID3D12Heap *placed_heap;
        ID3D12CommandQueue *queue = NULL;
        ID3D12CommandAllocator *allocator = NULL;
        ID3D12GraphicsCommandList *list = NULL;

        CHECK(!prepare_uav_counter(device, &counter_dh));
        InterlockedExchange(&creating_heap, 1);
        CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap,
                (void **)&placed_dh)));
        InterlockedExchange(&creating_heap, 0);

        InterlockedExchange(&placed_tracking, 1);
        InterlockedExchange(&creating_placed, 1);
        CHECK(SUCCEEDED(ID3D12Device_CreateHeap(device, &phd, &IID_ID3D12Heap, (void **)&placed_heap)));
        CHECK(SUCCEEDED(ID3D12Device_CreatePlacedResource(device, placed_heap, 0, &prd,
                D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&placed_image)));
        InterlockedExchange(&creating_placed, 2);
        dst = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(placed_dh);
        dst.ptr += SLOT * ID3D12Device_GetDescriptorHandleIncrementSize(device, hd.Type);
        InterlockedExchange(&tracking, 2);
        ID3D12Device_CreateShaderResourceView(device, placed_image, &psrv, dst);
        InterlockedExchange(&creating_placed, 0);
        CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
        InterlockedExchange(&tracking, 0);

        CHECK(placed_vk_memory && placed_vk_image && placed_vk_view);
        CHECK(current == placed_vk_view && (!sampled_set || sampled_current == placed_vk_view));

        if (test_counter)
        {
            const D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
            ID3D12CommandList *commands[1];

            /* Submit a real buffer to advance the retirement timeline without
             * giving the command list a reference to the tracked objects. */
            CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &desc,
                    &IID_ID3D12CommandQueue, (void **)&queue)));
            CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, desc.Type,
                    &IID_ID3D12CommandAllocator, (void **)&allocator)));
            CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, desc.Type, allocator,
                    NULL, &IID_ID3D12GraphicsCommandList, (void **)&list)));
            CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
            commands[0] = (ID3D12CommandList *)list;
            InterlockedExchange(&fail_counter, 1);
            ID3D12CommandQueue_ExecuteCommandLists(queue, 1, commands);
        }
        CHECK(!ID3D12Resource_Release(placed_image));
        CHECK(!ID3D12Heap_Release(placed_heap));
        CHECK(!placed_view_destroy_seq && !placed_image_destroy_seq && !placed_mem_free_seq);

        CHECK(!ID3D12DescriptorHeap_Release(placed_dh));
        CHECK(!ID3D12DescriptorHeap_Release(counter_dh));
        if (test_counter)
        {
            CHECK(counter_errors && !placed_view_destroy_seq && !placed_image_destroy_seq && !placed_mem_free_seq);
            CHECK(!counter_view_destroyed && !counter_buffer_destroyed);
            InterlockedExchange(&fail_counter, 0);
            CHECK(!ID3D12CommandQueue_Release(queue));
            ID3D12GraphicsCommandList_Release(list);
            ID3D12CommandAllocator_Release(allocator);
            printf("%ld failed counter reads kept the allocation live.\n", counter_errors);
        }
        CHECK(placed_view_destroy_seq == 1 && placed_image_destroy_seq == 2 && placed_mem_free_seq == 3);
        InterlockedExchange(&placed_tracking, 0);
        CHECK(counter_view_destroyed == 1 && counter_buffer_destroyed == 2);
        InterlockedExchange(&track_uav, 0);
        puts("Copied UAV retained its counter buffer until view retirement.");
    }

    CHECK(!check_concurrent_cbvs(backend, device));
    CHECK(!ID3D12Device_Release(device));
    CloseHandle(changed);
    printf("%ld texture view publications, %ld distinct views, %ld released with image, placed order %ld->%ld->%ld.\n",
            published, created, destroyed, placed_view_destroy_seq, placed_image_destroy_seq, placed_mem_free_seq);
    return 0;
}
