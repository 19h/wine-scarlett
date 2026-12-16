/* Check the native lifetime of Scarlett texture descriptors at the Vulkan boundary. */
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
static PFN_vkCreateImageView create_view;
static PFN_vkDestroyImageView destroy_view;
static PFN_vkUpdateDescriptorSets update_sets;

static VkImageView views[VIEWS], current;
static volatile LONG tracking, created, destroyed, early, published, errors;
static HANDLE changed;

static VkResult WINAPI create_image_view(VkDevice device, const VkImageViewCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkImageView *out)
{
    VkResult vr = create_view(device, info, allocator, out);

    if (vr == VK_SUCCESS && InterlockedCompareExchange(&tracking, 0, 0))
        InterlockedIncrement(&created);
    return vr;
}

static void WINAPI destroy_image_view(VkDevice device, VkImageView view, const VkAllocationCallbacks *allocator)
{
    unsigned int i;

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
    BOOL found = FALSE;

    update_sets(device, count, writes, copy_count, copies);
    for (i = 0; i < count; ++i)
    {
        const VkWriteDescriptorSet *w = &writes[i];

        if (w->dstArrayElement > SLOT || SLOT - w->dstArrayElement >= w->descriptorCount) continue;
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

static HRESULT signal_event(HANDLE event)
{
    return SetEvent(event) ? S_OK : E_FAIL;
}

int main(void)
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
    unsigned int pass, i, j;
    void *view;

    CHECK((changed = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK((backend = LoadLibraryA("wined3d.dll")) && (vulkan = LoadLibraryA("vulkan-1.dll")));
    CHECK((get_instance_proc = (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr")));
    CHECK((create = (void *)GetProcAddress(backend, "vkd3d_create_device")));
    CHECK((prepare = (void *)GetProcAddress(backend, "vkd3d_prepare_cached_texture_srv")));
    CHECK((publish = (void *)GetProcAddress(backend, "vkd3d_publish_texture_srv")));
    CHECK(SUCCEEDED(create(&info, &IID_ID3D12Device, (void **)&device)));
    CHECK(SUCCEEDED(ID3D12Device_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SCARLETT_DESCRIPTOR_TABLES,
            &set_table, sizeof(set_table))) && set_table);
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &hp, 0, &rd, D3D12_RESOURCE_STATE_COMMON,
            NULL, &IID_ID3D12Resource, (void **)&image)));
    CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap)));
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
            if (pass) CHECK(views[i] == current);
            else
            {
                for (j = 0; j < i; ++j) CHECK(current != views[j]);
                views[i] = current;
            }
            CHECK(!early);
        }
    }
    ID3D12Device_CreateShaderResourceView(device, NULL, &srv, dst);
    CHECK(WaitForSingleObject(changed, 2000) == WAIT_OBJECT_0);
    CHECK(!current && published == VIEWS * 3 + 1 && created == VIEWS && !early);
    CHECK(!ID3D12DescriptorHeap_Release(heap));
    CHECK(!destroyed);
    InterlockedExchange(&tracking, 2);
    CHECK(!ID3D12Resource_Release(image));
    CHECK(destroyed == VIEWS);
    InterlockedExchange(&tracking, 0);
    CHECK(!ID3D12Device_Release(device));
    CloseHandle(changed);
    printf("%ld texture view publications, %ld distinct views, %ld released with image.\n", published, created, destroyed);
    return 0;
}
