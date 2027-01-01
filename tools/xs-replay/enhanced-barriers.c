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
#ifdef TEST_XS_BARRIERS
#include "d3d12_xs_private.h"
#endif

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
    unsigned int count, indirect, indirect_read, legacy_read;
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
            if ((dst & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
                    && (m[i].srcAccessMask & VK_ACCESS_SHADER_WRITE_BIT)
                    && (m[i].dstAccessMask & VK_ACCESS_INDIRECT_COMMAND_READ_BIT))
                ++dep.indirect;
            if ((src & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT)
                    && (dst & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
                    && !m[i].srcAccessMask && (m[i].dstAccessMask & VK_ACCESS_INDIRECT_COMMAND_READ_BIT))
                ++dep.indirect_read;
        }
        for (i = 0; i < nb; ++i)
        {
            if ((src & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT)
                    && (dst & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
                    && (b[i].srcAccessMask & VK_ACCESS_SHADER_READ_BIT)
                    && (b[i].dstAccessMask & VK_ACCESS_INDIRECT_COMMAND_READ_BIT))
                ++dep.legacy_read;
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

#ifdef TEST_XS_BARRIERS
#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))

/* Use the instrumented list for the barrier calls only. The unrelated
 * transfer forces a legacy barrier and then drains the deferred XS call. */
static int check_xs_barriers(ID3D12Device *host, ID3D12GraphicsCommandList *list, ID3D12Resource **buffer)
{
    typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
    typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
    typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
    typedef void (WINAPI *barrier_fn)(void *, UINT, const D3D12_BARRIER_GROUP *);
    typedef UINT (WINAPI *legacy_fn)(void *, UINT, const D3D12_RESOURCE_BARRIER *);
    const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    struct xs_resource other = {.desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 4096,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR}};
    D3D12_RESOURCE_BARRIER legacy[2] = {
            {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV},
            {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                    .Transition = {(ID3D12Resource *)&other, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE}}};
    D3D12_GLOBAL_BARRIER g = {D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
            D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT};
    D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_GLOBAL, 1, {.pGlobalBarriers = &g}};
    D3D12_BUFFER_BARRIER bb = {D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT,
            (ID3D12Resource *)&other, 0, ~(UINT64)0};
    D3D12_BARRIER_GROUP buffers = {D3D12_BARRIER_TYPE_BUFFER, 1, {.pBufferBarriers = &bb}};
    const char *defer = getenv("XS_DEFER_BARRIERS"), *merge = getenv("XS_BARRIER_COALESCE");
    ID3D12GraphicsCommandList6 *orig;
    struct xs_cmd_alloc *alloc;
    struct xs_cmd_list *cl;
    struct xs_device *d;
    device_fn create;
    HMODULE dll;
    int errors = 0;

    CHECK((dll = LoadLibraryA("d3d12_xs.dll")));
    CHECK((create = (void *)GetProcAddress(dll, "D3D12XboxCreateDevice")));
    CHECK(SUCCEEDED(create(NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&d)));
    CHECK(SUCCEEDED(METHOD(d, 9, allocator_fn)(d, D3D12_COMMAND_LIST_TYPE_DIRECT,
            GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&alloc)));
    CHECK(SUCCEEDED(METHOD(d, 12, list_fn)(d, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&cl)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(host, &heap, 0, &other.desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)buffer)));
    other.host_res = *buffer;
    orig = cl->host_cl;
    cl->host_cl = (ID3D12GraphicsCommandList6 *)list;
    METHOD(cl, 26, legacy_fn)(cl, 2, legacy);
    memset(&dep, 0, sizeof(dep));
    recording = TRUE;
    METHOD(cl, 146, barrier_fn)(cl, 1, &group);
    legacy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    legacy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    METHOD(cl, 26, legacy_fn)(cl, 1, legacy + 1);
    recording = FALSE;
    printf("xs-legacy-to-indirect %u %s\n", dep.indirect, dep.indirect == 1 ? "pass" : "FAIL");
    errors += dep.indirect != 1;

    /* A preceding list may have made the writes visible only to compute.
     * Exercise both entry points with an unrelated legacy call to drain deferred work. */
    g.AccessBefore = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
    legacy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    legacy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    memset(&dep, 0, sizeof(dep));
    recording = TRUE;
    METHOD(cl, 146, barrier_fn)(cl, 1, &group);
    METHOD(cl, 26, legacy_fn)(cl, 1, legacy + 1);
    recording = FALSE;
    printf("xs-global-read-indirect %u %s\n", dep.indirect_read, dep.indirect_read == 1 ? "pass" : "FAIL");
    errors += dep.indirect_read != 1;

    legacy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    legacy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    memset(&dep, 0, sizeof(dep));
    recording = TRUE;
    METHOD(cl, 146, barrier_fn)(cl, 1, &buffers);
    METHOD(cl, 26, legacy_fn)(cl, 1, legacy + 1);
    recording = FALSE;
    printf("xs-buffer-read-indirect %u %s\n", dep.indirect_read, dep.indirect_read == 1 ? "pass" : "FAIL");
    errors += dep.indirect_read != 1;
    g.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;

    legacy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    legacy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    METHOD(cl, 26, legacy_fn)(cl, 1, legacy + 1);
    legacy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    legacy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    memset(&dep, 0, sizeof(dep));
    recording = TRUE;
    METHOD(cl, 26, legacy_fn)(cl, 1, legacy + 1);
    recording = FALSE;
    printf("xs-legacy-read-indirect %u %s\n", dep.legacy_read, dep.legacy_read == 1 ? "pass" : "FAIL");
    errors += dep.legacy_read != 1;

    /* With immediate calls, two independent dependencies must not suppress
     * the first cross-stage dependency. Only its duplicate can be skipped. */
    if (defer && defer[0] == '0')
    {
        unsigned int expected = merge && merge[0] == '0' ? 4 : 3;

        memset(&dep, 0, sizeof(dep));
        recording = TRUE;
        g.AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        g.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        METHOD(cl, 146, barrier_fn)(cl, 1, &group);
        g.SyncBefore = g.SyncAfter = D3D12_BARRIER_SYNC_PIXEL_SHADING;
        METHOD(cl, 146, barrier_fn)(cl, 1, &group);
        g.SyncBefore = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        METHOD(cl, 146, barrier_fn)(cl, 1, &group);
        METHOD(cl, 146, barrier_fn)(cl, 1, &group);
        recording = FALSE;
        printf("xs-uav-pairs %u %x->%x\n", dep.count, dep.src, dep.dst);
        errors += dep.count != expected || dep.src != VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                || dep.dst != VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    cl->host_cl = orig;
    IUnknown_Release((IUnknown *)cl);
    IUnknown_Release((IUnknown *)alloc);
    IUnknown_Release((IUnknown *)d);
    return errors;
}
#endif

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
    ID3D12Resource *ds, *buffer = NULL;
    struct vkd3d_enhanced_image_barrier im = {0};
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Device *device;
    HMODULE backend, vulkan;
    PFN_vkd3d_create_device create;
    unsigned int errors = 0;
    BOOL compute_indirect = argc == 2 && (!strcmp(argv[1], "--clamp") || !strcmp(argv[1], "--domain"));

    CHECK(argc == 1 || compute_indirect);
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
            && !!(dep.dst & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) == compute_indirect
            && !!(dep.after & VK_ACCESS_SHADER_READ_BIT) == compute_indirect
            && (!(dep.dst & VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT)
            || (dep.after & VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT)));

    CHECK(SUCCEEDED(record(list, compute, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, indirect, NULL)));
    errors += verify("read-indirect", dep.indirect_read == 1
            && !!(dep.after & VK_ACCESS_SHADER_READ_BIT) == compute_indirect);

    CHECK(SUCCEEDED(record(list, compute, D3D12_BARRIER_SYNC_COPY,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE, NULL)));
    errors += verify("read-copy", dep.src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
            && dep.dst == VK_PIPELINE_STAGE_TRANSFER_BIT && !dep.before && dep.after == VK_ACCESS_TRANSFER_READ_BIT);

    CHECK(SUCCEEDED(record(list, compute, D3D12_BARRIER_SYNC_COPY | D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, indirect | D3D12_BARRIER_ACCESS_COPY_DEST, NULL)));
    errors += verify("read-indirect-and-reuse", dep.indirect_read == 1
            && (dep.dst & VK_PIPELINE_STAGE_TRANSFER_BIT) && !(dep.after & VK_ACCESS_TRANSFER_WRITE_BIT));

    CHECK(SUCCEEDED(record(list, compute | D3D12_BARRIER_SYNC_VERTEX_SHADING,
            D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, NULL)));
    errors += verify("read-expand", (dep.src & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT)
            && !(dep.src & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
            && (dep.dst & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
            && !dep.before && dep.after == VK_ACCESS_SHADER_READ_BIT);

    CHECK(SUCCEEDED(record(list, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT, compute, indirect, uav, NULL)));
    errors += verify("indirect-reuse", (dep.src & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
            && !!(dep.src & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) == compute_indirect
            && dep.dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && !dep.before && !dep.after);

    CHECK(SUCCEEDED(record(list, compute, VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY, uav, indirect, NULL)));
    errors += verify("internal-indirect", dep.dst == VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT
            && dep.after == VK_ACCESS_INDIRECT_COMMAND_READ_BIT);

    CHECK(SUCCEEDED(record(list, VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY, compute,
            D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_NO_ACCESS, NULL)));
    errors += verify("internal-reuse", dep.src == VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT
            && dep.dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && !dep.before && !dep.after);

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

#ifdef TEST_XS_BARRIERS
    errors += check_xs_barriers(device, list, &buffer);
#endif
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Resource_Release(im.resource);
    ID3D12Resource_Release(ds);
    if (buffer) ID3D12Resource_Release(buffer);
    ID3D12Device_Release(device);
    printf("enhanced barrier failures %u\n", errors);
    return !!errors;
}
