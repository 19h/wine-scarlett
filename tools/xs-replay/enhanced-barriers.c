/* Exercise Scarlett enhanced-barrier translation in the loaded wined3d.
 * Record on a real direct list and inspect the Vulkan dependency before forwarding it.
 * A failing control must never submit the invalid commands. */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>
#include "vkd3d.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; } } while (0)
static PFN_vkGetInstanceProcAddr get_instance_proc;
static PFN_vkGetDeviceProcAddr get_device_proc;
static PFN_vkCmdPipelineBarrier cmd_barrier;
static HRESULT (CDECL *enhanced)(ID3D12GraphicsCommandList *, UINT32, UINT32, UINT32, UINT32,
        UINT32, const struct vkd3d_enhanced_image_barrier *);

struct dependency
{
    VkPipelineStageFlags src, dst;
    VkAccessFlags before, after;
    unsigned int count;
};
static struct dependency dep;
static BOOL recording;

static void WINAPI barrier(VkCommandBuffer buf, VkPipelineStageFlags src, VkPipelineStageFlags dst,
        VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb,
        const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *img)
{
    unsigned int i;

    if (recording)
    {
        dep.count++;
        dep.src = src;
        dep.dst = dst;
        for (i = 0; i < nm; ++i)
        {
            dep.before |= m[i].srcAccessMask;
            dep.after |= m[i].dstAccessMask;
        }
        for (i = 0; i < ni; ++i)
        {
            dep.before |= img[i].srcAccessMask;
            dep.after |= img[i].dstAccessMask;
        }
    }
    cmd_barrier(buf, src, dst, flags, nm, m, nb, b, ni, img);
}

static PFN_vkVoidFunction WINAPI device_proc(VkDevice device, const char *name)
{
    PFN_vkVoidFunction p = get_device_proc(device, name);
    if (p && !strcmp(name, "vkCmdPipelineBarrier"))
    {
        cmd_barrier = (void *)p;
        return (PFN_vkVoidFunction)barrier;
    }
    return p;
}

static PFN_vkVoidFunction WINAPI instance_proc(VkInstance instance, const char *name)
{
    PFN_vkVoidFunction p = get_instance_proc(instance, name);
    if (p && !strcmp(name, "vkGetDeviceProcAddr"))
    {
        get_device_proc = (void *)p;
        return (PFN_vkVoidFunction)device_proc;
    }
    return p;
}

static HRESULT signal_event(HANDLE event)
{
    return SetEvent(event) ? S_OK : E_FAIL;
}

static int verify(const char *name, BOOL ok)
{
    printf("%s %u %x->%x %x->%x %s\n", name, dep.count, dep.src, dep.dst, dep.before, dep.after,
            ok && dep.count == 1 ? "pass" : "FAIL");
    return !ok || dep.count != 1;
}

static int verify_elided(const char *name)
{
    printf("%s %u %s\n", name, dep.count, dep.count ? "FAIL" : "pass");
    return !!dep.count;
}

static HRESULT record(ID3D12GraphicsCommandList *list, UINT32 src, UINT32 dst, UINT32 before, UINT32 after,
        const struct vkd3d_enhanced_image_barrier *image)
{
    HRESULT hr;

    memset(&dep, 0, sizeof(dep));
    recording = TRUE;
    hr = enhanced(list, src, dst, before, after, !!image, image);
    recording = FALSE;
    return hr;
}

int main(int argc, char **argv)
{
    const struct vkd3d_application_info app = {.type = VKD3D_STRUCTURE_TYPE_APPLICATION_INFO,
            .api_version = VKD3D_API_VERSION_1_2};
    const struct vkd3d_instance_create_info instance = {.type = VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .next = &app, .pfn_signal_event = signal_event, .wchar_size = sizeof(WCHAR),
            .pfn_vkGetInstanceProcAddr = instance_proc};
    const struct vkd3d_device_create_info info = {.type = VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .minimum_feature_level = D3D_FEATURE_LEVEL_11_0, .instance_create_info = &instance};
    const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 32, .Height = 32,
            .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_D32_FLOAT, .SampleDesc = {1},
            .Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    const unsigned int compute = D3D12_BARRIER_SYNC_COMPUTE_SHADING, uav = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
    const unsigned int clear = D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW;
    const unsigned int indirect = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
    const unsigned int depth = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const unsigned int both = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    const unsigned int writes = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    const unsigned int build = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE;
    const unsigned int as_read = D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
    const unsigned int as_write = D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
    D3D12_RESOURCE_DESC color = desc;
    ID3D12Resource *ds;
    struct vkd3d_enhanced_image_barrier im = {0};
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Device *device;
    HMODULE backend, vulkan;
    PFN_vkd3d_create_device create;
    unsigned int errors = 0;
    BOOL clamp = argc == 2 && !strcmp(argv[1], "--clamp");

    CHECK(argc == 1 || clamp);
    CHECK((backend = LoadLibraryA("wined3d.dll")) && (vulkan = LoadLibraryA("vulkan-1.dll")));
    CHECK((create = (void *)GetProcAddress(backend, "vkd3d_create_device")));
    CHECK((enhanced = (void *)GetProcAddress(backend, "vkd3d_enhanced_barrier")));
    CHECK((get_instance_proc = (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr")));
    CHECK(SUCCEEDED(create(&info, &IID_ID3D12Device, (void **)&device)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&list)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&im.resource)));
    ds = im.resource;

    CHECK(SUCCEEDED(record(list, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
            uav, indirect, NULL)));
    errors += verify("indirect", (dep.dst & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
            && (dep.after & VK_ACCESS_INDIRECT_COMMAND_READ_BIT)
            && !!(dep.dst & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) == clamp
            && !!(dep.after & VK_ACCESS_SHADER_READ_BIT) == clamp
            && (!(dep.dst & VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT)
            || (dep.after & VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT)));

    CHECK(SUCCEEDED(record(list, compute, VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY, uav, indirect, NULL)));
    errors += verify("internal-indirect", dep.dst == VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT
            && dep.after == VK_ACCESS_INDIRECT_COMMAND_READ_BIT);

    CHECK(SUCCEEDED(record(list, clear, compute, uav, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, NULL)));
    errors += verify("clear-source", dep.src == both && (dep.before & writes) == writes
            && dep.dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && dep.after == VK_ACCESS_SHADER_READ_BIT);

    CHECK(SUCCEEDED(record(list, compute, clear, uav, uav, NULL)));
    errors += verify("clear-destination", dep.dst == both && (dep.after & writes) == writes);

    CHECK(SUCCEEDED(record(list, build, compute, as_write, as_read, NULL)));
    errors += verify("build-to-query", (dep.src & (VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR
            | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) && (dep.before & (VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR
            | VK_ACCESS_MEMORY_WRITE_BIT)) && (dep.after & (VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR
            | VK_ACCESS_MEMORY_READ_BIT)));

    CHECK(SUCCEEDED(record(list, build, D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE,
            as_write, as_read, NULL)));
    errors += verify("build-to-copy", dep.dst == dep.src && dep.before && dep.after);

    CHECK(SUCCEEDED(record(list, compute, build, as_read, as_write, NULL)));
    errors += verify("query-to-build", dep.src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && dep.dst
            && !dep.before && !dep.after);

    CHECK(SUCCEEDED(record(list, D3D12_BARRIER_SYNC_DRAW, D3D12_BARRIER_SYNC_COPY,
            D3D12_BARRIER_ACCESS_STREAM_OUTPUT, D3D12_BARRIER_ACCESS_COPY_SOURCE, NULL)));
    errors += verify("stream-out", (dep.before & VK_ACCESS_MEMORY_WRITE_BIT)
            && (dep.after & VK_ACCESS_TRANSFER_READ_BIT));

    CHECK(SUCCEEDED(record(list, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, uav, indirect, NULL)));
    errors += verify("all-indirect", (dep.before & writes) == writes && (dep.after & VK_ACCESS_MEMORY_READ_BIT));

    CHECK(SUCCEEDED(record(list, compute, compute, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, uav, NULL)));
    errors += verify("read-before-write", dep.src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
            && dep.dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && !dep.before && !dep.after);

    im.subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    /* First use can include the resource's separate initial transition. */
    im.layout_state_before = D3D12_RESOURCE_STATE_COPY_DEST;
    im.layout_state_after = D3D12_RESOURCE_STATE_COPY_SOURCE;
    im.sync_before = im.sync_after = D3D12_BARRIER_SYNC_COPY;
    im.access_before = D3D12_BARRIER_ACCESS_COPY_DEST;
    im.access_after = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    CHECK(SUCCEEDED(enhanced(list, 0, 0, 0, 0, 1, &im)));
    im.layout_state_before = im.layout_state_after;
    im.layout_state_after = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    im.sync_before = D3D12_BARRIER_SYNC_COPY;
    im.sync_after = D3D12_BARRIER_SYNC_ALL_SHADING;
    im.access_before = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    im.access_after = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
    CHECK(SUCCEEDED(record(list, 0, 0, 0, 0, &im)));
    errors += verify("depth-read", (dep.dst & depth) == depth
            && (dep.after & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT) && (dep.after & VK_ACCESS_SHADER_READ_BIT));

    CHECK(SUCCEEDED(record(list, compute, D3D12_BARRIER_SYNC_ALL_SHADING, uav, im.access_after, NULL)));
    errors += verify("depth-read-global", (dep.dst & depth) == depth
            && (dep.after & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT) && (dep.after & VK_ACCESS_SHADER_READ_BIT));

    color.Format = DXGI_FORMAT_R32_UINT;
    color.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, 0, &color, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&im.resource)));
    im.layout_state_before = D3D12_RESOURCE_STATE_COPY_DEST;
    im.layout_state_after = D3D12_RESOURCE_STATE_COMMON;
    im.sync_before = D3D12_BARRIER_SYNC_COPY;
    im.sync_after = compute;
    im.access_before = D3D12_BARRIER_ACCESS_COPY_DEST;
    im.access_after = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
    CHECK(SUCCEEDED(enhanced(list, 0, 0, 0, 0, 1, &im)));
    im.layout_state_before = im.layout_state_after;
    im.sync_before = compute;
    im.access_before = im.access_after;
    CHECK(SUCCEEDED(record(list, 0, 0, 0, 0, &im)));
    errors += verify_elided("same-layout-read");
    im.access_after = uav;
    CHECK(SUCCEEDED(record(list, 0, 0, 0, 0, &im)));
    errors += verify("same-layout-read-before-write", dep.src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
            && dep.dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && !dep.before && !dep.after);
    im.sync_before = D3D12_BARRIER_SYNC_NONE;
    im.access_before = D3D12_BARRIER_ACCESS_NO_ACCESS;
    CHECK(SUCCEEDED(record(list, 0, 0, 0, 0, &im)));
    errors += verify_elided("same-layout-no-access");

    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Resource_Release(im.resource);
    ID3D12Resource_Release(ds);
    ID3D12Device_Release(device);
    printf("enhanced barrier failures %u\n", errors);
    return !!errors;
}
