/* CPU Vulkan fixture for vkd3d checkpoint recording and device loss reporting.
 * The fake extension and second queue never reach the Vulkan driver. */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>
#include "vkd3d.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d failed: %s\n", __LINE__, #x); return 1; } } while (0)
static PFN_vkGetInstanceProcAddr get_instance_proc;
static PFN_vkGetDeviceProcAddr get_device_proc;
static PFN_vkCreateDevice create_vk_device;
static PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties get_families;
static PFN_vkGetDeviceQueue get_queue;
static PFN_vkQueueSubmit submit;
static PFN_vkQueueWaitIdle wait_idle;
static PFN_vkGetPhysicalDeviceProperties get_properties;
static uintptr_t markers[8];
static unsigned int marker_count, queries, faults, errors, extension_requests;
static unsigned int queried_queues;
static BOOL fail_submit, extra_queue, operations, wrap, unsupported;
static char second_queue;
static const GUID watchdog = {0x5853434b, 0x5054, 0x4450, {0x4d, 0x55, 0x43, 0x4b, 0x50, 0x54, 0x30, 0x31}};

static VkResult WINAPI extensions(VkPhysicalDevice physical, const char *layer, uint32_t *count, VkExtensionProperties *props)
{
    VkResult vr;
    uint32_t cap = props ? *count : 0;

    vr = enumerate_extensions(physical, layer, count, props);
    if (vr != VK_SUCCESS || layer || unsupported) return vr;
    if (props)
    {
        if (*count >= cap) return VK_INCOMPLETE;
        strcpy(props[*count].extensionName, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        props[*count].specVersion = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_SPEC_VERSION;
    }
    ++*count;
    return VK_SUCCESS;
}

static void WINAPI families(VkPhysicalDevice physical, uint32_t *count, VkQueueFamilyProperties *props)
{
    get_families(physical, count, props);
    if (props && *count == 1 && extra_queue) props[0].queueCount = 2;
}

static VkResult WINAPI make_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkDevice *out)
{
    VkDeviceCreateInfo copy = *info;
    const char *names[256];
    VkDeviceQueueCreateInfo queue;
    VkPhysicalDeviceProperties properties;
    unsigned int i;

    get_properties(physical, &properties);
    if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (info->queueCreateInfoCount != 1 || info->enabledExtensionCount > 256)
        return VK_ERROR_INITIALIZATION_FAILED;
    queue = info->pQueueCreateInfos[0];
    queue.queueCount = 1;
    copy.pQueueCreateInfos = &queue;
    copy.ppEnabledExtensionNames = names;
    copy.enabledExtensionCount = 0;
    for (i = 0; i < info->enabledExtensionCount; ++i)
    {
        if (!strcmp(info->ppEnabledExtensionNames[i], VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME))
            ++extension_requests;
        else
            names[copy.enabledExtensionCount++] = info->ppEnabledExtensionNames[i];
    }
    return create_vk_device(physical, &copy, allocator, out);
}

static void WINAPI lookup_queue(VkDevice device, uint32_t family, uint32_t index, VkQueue *out)
{
    if (index) *out = (VkQueue)&second_queue;
    else get_queue(device, family, index, out);
}

static void WINAPI checkpoint(VkCommandBuffer buffer, const void *value)
{
    if (!buffer || marker_count >= 8) ++errors;
    else markers[marker_count++] = (uintptr_t)value;
}

static void WINAPI read_checkpoints(VkQueue queue, uint32_t *count, VkCheckpointDataNV *data)
{
    if (!faults || !queue) ++errors;
    if (!data) { *count = 1; return; }
    if (*count != 1 || data[0].sType != VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV || data[0].pNext) ++errors;
    ++queries;
    queried_queues |= queue == (VkQueue)&second_queue ? 2 : 1;
    data[0].stage = queue == (VkQueue)&second_queue ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    data[0].pCheckpointMarker = (void *)(queue == (VkQueue)&second_queue ? 0 : markers[operations ? 0 : 1]);
}

static VkResult WINAPI queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence)
{
    if (queue == (VkQueue)&second_queue) { ++errors; return VK_ERROR_INITIALIZATION_FAILED; }
    if (fail_submit) { ++faults; return VK_ERROR_DEVICE_LOST; }
    return submit(queue, count, info, fence);
}

static VkResult WINAPI queue_idle(VkQueue queue)
{
    return queue == (VkQueue)&second_queue ? VK_SUCCESS : wait_idle(queue);
}

static PFN_vkVoidFunction WINAPI device_proc(VkDevice device, const char *name)
{
    PFN_vkVoidFunction orig = get_device_proc(device, name);
    if (!strcmp(name, "vkCmdSetCheckpointNV")) return (PFN_vkVoidFunction)checkpoint;
    if (!strcmp(name, "vkGetQueueCheckpointDataNV")) return (PFN_vkVoidFunction)read_checkpoints;
    if (!strcmp(name, "vkQueueSubmit")) { submit = (void *)orig; return (PFN_vkVoidFunction)queue_submit; }
    if (!strcmp(name, "vkQueueWaitIdle")) { wait_idle = (void *)orig; return (PFN_vkVoidFunction)queue_idle; }
    if (!strcmp(name, "vkGetDeviceQueue")) { get_queue = (void *)orig; return (PFN_vkVoidFunction)lookup_queue; }
    return orig;
}

static PFN_vkVoidFunction WINAPI instance_proc(VkInstance instance, const char *name)
{
    PFN_vkVoidFunction orig = get_instance_proc(instance, name);
    if (!strcmp(name, "vkGetDeviceProcAddr")) { get_device_proc = (void *)orig; return (PFN_vkVoidFunction)device_proc; }
    if (!strcmp(name, "vkCreateDevice")) { create_vk_device = (void *)orig; return (PFN_vkVoidFunction)make_device; }
    if (!strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties"))
    {
        get_families = (void *)orig;
        return (PFN_vkVoidFunction)families;
    }
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties"))
    {
        enumerate_extensions = (void *)orig;
        return (PFN_vkVoidFunction)extensions;
    }
    return orig;
}

static HRESULT signal_event(HANDLE event)
{
    return SetEvent(event) ? S_OK : E_FAIL;
}

static int exercise(PFN_vkd3d_create_device create, BOOL enabled)
{
    const struct vkd3d_application_info app = {.type = VKD3D_STRUCTURE_TYPE_APPLICATION_INFO,
            .api_version = VKD3D_API_VERSION_1_2};
    const struct vkd3d_instance_create_info instance_info = {.type = VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .next = &app, .pfn_signal_event = signal_event, .wchar_size = sizeof(WCHAR),
            .pfn_vkGetInstanceProcAddr = instance_proc};
    const struct vkd3d_device_create_info info = {.type = VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .minimum_feature_level = D3D_FEATURE_LEVEL_11_0, .instance_create_info = &instance_info};
    D3D12_COMMAND_QUEUE_DESC desc = {0};
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12CommandList *lists[1025];
    unsigned int i, count = wrap ? 1025 : 1 + extra_queue;
    uint32_t marker = 0xabc;
    ID3D12CommandQueue *queue;
    ID3D12Device *device;
    ID3D12Fence *fence;
    HANDLE event;

    fail_submit = FALSE;
    marker_count = queries = queried_queues = faults = errors = extension_requests = 0;
    CHECK(SUCCEEDED(create(&info, &IID_ID3D12Device, (void **)&device)));
    CHECK(extension_requests == (enabled || operations));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&queue)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, desc.Type, &IID_ID3D12CommandAllocator, (void **)&allocator)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, desc.Type, allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list)));
    ID3D12GraphicsCommandList_SetMarker(list, 0, &marker, sizeof(marker));
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    for (i = 0; i < count; ++i) lists[i] = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue, count, lists);
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence)));
    CHECK((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, 1)));
    CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, 1, event)));
    CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    CHECK(SUCCEEDED(ID3D12Device_SetPrivateData(device, &watchdog, 0, NULL)));
    CHECK(SUCCEEDED(ID3D12Device_SetPrivateData(device, &watchdog, 0, NULL)));
    CHECK(!queries && !errors);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, allocator, NULL)));
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    CHECK(marker_count == (enabled ? 4 : operations ? 1 : 0));
    if (operations) CHECK(markers[0] == marker);
    if (enabled)
        CHECK(markers[0] && markers[0] != markers[2] && markers[1] == markers[0]+1 && markers[3] == markers[2]+1);
    fail_submit = TRUE;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    fail_submit = FALSE;
    printf("extra=%d requested=%u markers=%u faults=%u queries=%u errors=%u\n",
            extra_queue, extension_requests, marker_count, faults, queries, errors);
    CHECK(faults == 2 && queries == (enabled || operations ? 1 + extra_queue : 0) && !errors);
    CHECK(queried_queues == (enabled || operations ? (extra_queue ? 3 : 1) : 0));
    CloseHandle(event);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE backend, vulkan;
    PFN_vkd3d_create_device create;
    BOOL enabled;

    operations = argc == 2 && !strcmp(argv[1], "--ops");
    unsupported = argc == 2 && !strcmp(argv[1], "--unsupported");
    wrap = argc == 2 && !strcmp(argv[1], "--wrap");
    enabled = wrap || (argc == 2 && !strcmp(argv[1], "--enabled"));
    CHECK(argc == 1 || enabled || operations || unsupported);

    CHECK((backend = LoadLibraryA("wined3d.dll")) && (vulkan = LoadLibraryA("vulkan-1.dll")));
    CHECK((create = (void *)GetProcAddress(backend, "vkd3d_create_device")));
    CHECK((get_instance_proc = (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr")));
    CHECK((get_properties = (void *)GetProcAddress(vulkan, "vkGetPhysicalDeviceProperties")));
    extra_queue = FALSE;
    CHECK(!exercise(create, enabled));
    extra_queue = TRUE;
    CHECK(!exercise(create, enabled));
    puts("Queue checkpoint checks passed.");
    return 0;
}
