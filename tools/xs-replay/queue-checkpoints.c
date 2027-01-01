/* CPU Vulkan fixture for vkd3d checkpoint recording and device loss reporting.
 * The fake extension and second queue never reach the Vulkan driver. */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>
#include "wine/d3d12_private.h"
#include "vkd3d.h"
#include "../../dlls/d3d12_xs/fence_wait.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d failed: %s\n", __LINE__, #x); return 1; } } while (0)
static PFN_vkGetInstanceProcAddr get_instance_proc;
static PFN_vkd3d_serialize_root_signature serialize;
static PFN_vkCmdDispatch dispatch;
static PFN_vkCmdDispatchIndirect dispatch_indirect;
static PFN_vkGetDeviceProcAddr get_device_proc;
static PFN_vkCreateDevice create_vk_device;
static PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties get_families;
static PFN_vkGetDeviceQueue get_queue;
static PFN_vkQueueSubmit submit;
static PFN_vkCreateBuffer create_buffer;
static PFN_vkDestroyBuffer destroy_buffer;
static BOOL retire_order;
static VkBuffer watched[2];
static VkBuffer *watch;
static LONG destroyed;
static PFN_vkCreateBufferView create_view;
static BOOL view_loss, fail_view;
static unsigned int view_failures;
static PFN_vkWaitSemaphoresKHR wait_semaphores;
static PFN_vkGetSemaphoreCounterValueKHR get_counter;
static VkSemaphore timed_out;
static unsigned int probes;
static LONG fail_wait;
static BOOL wait_loss, probe_loss, probe_retire, probe_async;
static HRESULT (CDECL *create_async)(ID3D12Device *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
static VkQueue primary_queue;
static unsigned int rechecks;
static PFN_vkQueueWaitIdle wait_idle;
static PFN_vkGetPhysicalDeviceProperties get_properties;
static uintptr_t markers[12];
static unsigned int marker_count, queries, faults, errors, extension_requests;
static unsigned int vote_requests, ballot_requests;
static unsigned int queried_queues;
static BOOL fail_submit, extra_queue, operations, wrap, unsupported;
static BOOL work, evict, flooding, grouped, short_group, span;
static unsigned int dispatch_count, indirect_count;
static PFN_vkGetPhysicalDeviceFeatures2KHR get_features;
static BOOL fault_info, fault_only;
static BOOL bindings, no_binding_feature;
static unsigned int binding_requests;
static VkDebugUtilsMessengerCreateInfoEXT messenger;
static PFN_vkBindBufferMemory bind_buffer;
static BOOL placed_bindings;
static unsigned int fault_requests, fault_queries;
static VkDeviceAddress retired_va, live_va;
static char second_queue;
static const GUID watchdog = {0x5853434b, 0x5054, 0x4450, {0x4d, 0x55, 0x43, 0x4b, 0x50, 0x54, 0x30, 0x31}};

static VkResult WINAPI extensions(VkPhysicalDevice physical, const char *layer, uint32_t *count, VkExtensionProperties *props)
{
    VkResult vr;
    uint32_t cap = props ? *count : 0;

    vr = enumerate_extensions(physical, layer, count, props);
    if (vr != VK_SUCCESS || layer || unsupported) return vr;
    if (!fault_only)
    {
        if (props)
        {
            if (*count >= cap) return VK_INCOMPLETE;
            strcpy(props[*count].extensionName, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
            props[*count].specVersion = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_SPEC_VERSION;
        }
        ++*count;
    }
    if (fault_info)
    {
        if (props)
        {
            if (*count >= cap) return VK_INCOMPLETE;
            strcpy(props[*count].extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
            props[*count].specVersion = VK_EXT_DEVICE_FAULT_SPEC_VERSION;
        }
        ++*count;
    }
    if (bindings)
    {
        if (props)
        {
            if (*count >= cap) return VK_INCOMPLETE;
            strcpy(props[*count].extensionName, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
            props[*count].specVersion = VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_SPEC_VERSION;
        }
        ++*count;
    }
    return VK_SUCCESS;
}

/* The test owns the feature chain during each intercepted call. Remove the
 * simulated feature before forwarding to validation and restore it after. */
static VkBaseOutStructure *feature_parent(VkBaseOutStructure *head, VkStructureType type)
{
    while (head && head->pNext && head->pNext->sType != type)
        head = head->pNext;
    return head && head->pNext ? head : NULL;
}

static void WINAPI features(VkPhysicalDevice physical, VkPhysicalDeviceFeatures2KHR *info)
{
    VkBaseOutStructure *parent = feature_parent((VkBaseOutStructure *)info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT);
    VkPhysicalDeviceFaultFeaturesEXT *fault = parent ? (void *)parent->pNext : NULL;
    VkPhysicalDeviceAddressBindingReportFeaturesEXT *binding;
    VkBaseOutStructure *prev;

    if (fault) parent->pNext = fault->pNext;
    prev = feature_parent((VkBaseOutStructure *)info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT);
    binding = prev ? (void *)prev->pNext : NULL;
    if (binding) prev->pNext = binding->pNext;
    get_features(physical, info);
    if (binding)
    {
        prev->pNext = (VkBaseOutStructure *)binding;
        binding->reportAddressBinding = !no_binding_feature;
    }
    if (fault)
    {
        parent->pNext = (VkBaseOutStructure *)fault;
        fault->deviceFault = fault->deviceFaultVendorBinary = VK_TRUE;
    }
}

static VkResult WINAPI create_messenger(VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT *info,
        const VkAllocationCallbacks *allocator, VkDebugUtilsMessengerEXT *out)
{
    if (!instance || messenger.pfnUserCallback || !info->pfnUserCallback || !info->pUserData
            || !(info->messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT)
            || info->messageType != VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) ++errors;
    messenger = *info;
    *out = (VkDebugUtilsMessengerEXT)(uintptr_t)&messenger;
    return VK_SUCCESS;
}

static void WINAPI destroy_messenger(VkInstance instance, VkDebugUtilsMessengerEXT handle,
        const VkAllocationCallbacks *allocator)
{
    if (!instance || handle != (VkDebugUtilsMessengerEXT)(uintptr_t)&messenger || !messenger.pfnUserCallback)
        ++errors;
    messenger.pfnUserCallback = NULL;
}

static void notify_binding(VkObjectType type, uint64_t object, uint64_t address, uint64_t size, BOOL unbind)
{
    VkDeviceAddressBindingCallbackDataEXT binding = {.sType = VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT,
            .baseAddress = address, .size = size, .bindingType = unbind
            ? VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT : VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT};
    VkDebugUtilsObjectNameInfoEXT name = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
            .objectType = type, .objectHandle = object};
    VkDebugUtilsMessengerCallbackDataEXT data = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT,
            .pNext = &binding, .objectCount = 1, .pObjects = &name};

    if (messenger.pfnUserCallback(VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
            VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT, &data, messenger.pUserData)) ++errors;
}

static VkResult WINAPI bind_placed(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    VkResult vr = bind_buffer(device, buffer, memory, offset);

    /* Simulate a driver reporting the entire shared heap for both buffers. */
    if (vr == VK_SUCCESS && placed_bindings)
        notify_binding(VK_OBJECT_TYPE_BUFFER, (uint64_t)buffer, live_va - 65536, 131072, FALSE);
    return vr;
}

static void binding_history(void)
{
    unsigned int i;

    /* A long-lived allocation must survive a full turn of the unbind ring. */
    notify_binding(VK_OBJECT_TYPE_DEVICE_MEMORY, 1, live_va, 64, FALSE);
    notify_binding(VK_OBJECT_TYPE_BUFFER, 2, retired_va, 1, FALSE);
    notify_binding(VK_OBJECT_TYPE_BUFFER, 2, retired_va, 1, TRUE);
    for (i = 0; i < 65536; ++i)
    {
        notify_binding(VK_OBJECT_TYPE_BUFFER, 3, 0x1000, 0x1000, FALSE);
        notify_binding(VK_OBJECT_TYPE_BUFFER, 3, 0x1000, 0x1000, TRUE);
    }
    /* Reuse a handle at another address and leave only a partial overlap
     * with the driver's first precision interval. */
    notify_binding(VK_OBJECT_TYPE_IMAGE, 4, retired_va, 16, FALSE);
    notify_binding(VK_OBJECT_TYPE_IMAGE, 4, retired_va, 16, TRUE);
    notify_binding(VK_OBJECT_TYPE_IMAGE, 4, live_va + 48, 8, FALSE);
    notify_binding(VK_OBJECT_TYPE_BUFFER, 5, UINT64_MAX - 4095, 4096, FALSE);
}

static VkResult WINAPI read_fault(VkDevice device, VkDeviceFaultCountsEXT *counts, VkDeviceFaultInfoEXT *info)
{
    if (!faults || !device || !counts || counts->sType != VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT
            || counts->pNext || fault_queries++ != !!info)
        ++errors;
    if (!info)
    {
        counts->addressInfoCount = fault_only ? 0 : 4;
        counts->vendorInfoCount = fault_only ? 0 : extra_queue ? 10 : 1;
        counts->vendorBinarySize = 0;
        return VK_SUCCESS;
    }
    if (info->sType != VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT || info->pNext || info->pVendorBinaryData
            || counts->vendorBinarySize) ++errors;
    strcpy(info->description, "Synthetic loss");
    if (fault_only) return VK_SUCCESS;
    if (counts->addressInfoCount != 4 || !info->pAddressInfos || !info->pVendorInfos
            || counts->vendorInfoCount != (extra_queue ? 8 : 1))
    {
        ++errors;
        return VK_ERROR_UNKNOWN;
    }
    info->pAddressInfos[0] = (VkDeviceFaultAddressInfoEXT){VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT, live_va + 63, 16};
    info->pAddressInfos[1] = (VkDeviceFaultAddressInfoEXT){VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT, retired_va, 1};
    info->pAddressInfos[2] = (VkDeviceFaultAddressInfoEXT){VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT, UINT64_MAX, 4096};
    info->pAddressInfos[3] = (VkDeviceFaultAddressInfoEXT){VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT, live_va, 1};
    counts->vendorInfoCount = 1;
    strcpy(info->pVendorInfos[0].description, "Test vendor");
    info->pVendorInfos[0].vendorFaultCode = 42;
    info->pVendorInfos[0].vendorFaultData = 17;
    return extra_queue ? VK_INCOMPLETE : VK_SUCCESS;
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
    VkBaseOutStructure *parent = feature_parent((VkBaseOutStructure *)&copy, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT);
    VkPhysicalDeviceFaultFeaturesEXT *fault = parent ? (void *)parent->pNext : NULL;
    VkPhysicalDeviceAddressBindingReportFeaturesEXT *binding;
    VkBaseOutStructure *prev;
    VkResult vr;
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
        else if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_DEVICE_FAULT_EXTENSION_NAME))
            ++fault_requests;
        else if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME))
            ++binding_requests;
        else
        {
            if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_SHADER_SUBGROUP_VOTE_EXTENSION_NAME))
                ++vote_requests;
            if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_SHADER_SUBGROUP_BALLOT_EXTENSION_NAME))
                ++ballot_requests;
            names[copy.enabledExtensionCount++] = info->ppEnabledExtensionNames[i];
        }
    }
    if (!!fault != !!fault_info || (fault && (!fault->deviceFault || fault->deviceFaultVendorBinary))) ++errors;
    if (fault) parent->pNext = fault->pNext;
    prev = feature_parent((VkBaseOutStructure *)&copy, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT);
    binding = prev ? (void *)prev->pNext : NULL;
    if (!!binding != (bindings && !no_binding_feature) || (binding && !binding->reportAddressBinding)) ++errors;
    if (binding) prev->pNext = binding->pNext;
    vr = create_vk_device(physical, &copy, allocator, out);
    if (binding) prev->pNext = (VkBaseOutStructure *)binding;
    if (fault) parent->pNext = (VkBaseOutStructure *)fault;
    return vr;
}

static void WINAPI lookup_queue(VkDevice device, uint32_t family, uint32_t index, VkQueue *out)
{
    if (index) *out = (VkQueue)&second_queue;
    else
    {
        get_queue(device, family, index, out);
        primary_queue = *out;
    }
}

static void WINAPI checkpoint(VkCommandBuffer buffer, const void *value)
{
    if (flooding) return;
    if (!buffer || marker_count >= sizeof(markers) / sizeof(*markers)) ++errors;
    else markers[marker_count++] = (uintptr_t)value;
}

static void WINAPI record_dispatch(VkCommandBuffer buffer, uint32_t x, uint32_t y, uint32_t z)
{
    unsigned int expected = grouped ? 1 + (dispatch_count + indirect_count) / (span ? 32 : 16) : 2 + 2 * dispatch_count;

    if (flooding) return;
    if (span && dispatch_count >= 35) expected = 4 + 2 * (dispatch_count - 35);
    if (work && (marker_count != expected || x != 3 + dispatch_count || y != 2 || z != 1))
        ++errors;
    ++dispatch_count;
    dispatch(buffer, x, y, z);
}

static void WINAPI record_indirect(VkCommandBuffer buffer, VkBuffer args, VkDeviceSize offset)
{
    if (work && (marker_count != (grouped ? 1 : 6 + 2 * indirect_count) || offset != 8 + 16 * indirect_count))
        ++errors;
    ++indirect_count;
    dispatch_indirect(buffer, args, offset);
}

static void WINAPI read_checkpoints(VkQueue queue, uint32_t *count, VkCheckpointDataNV *data)
{
    unsigned int n = span && queue != (VkQueue)&second_queue ? 2 : 1;

    if (!faults || !queue) ++errors;
    if (!data) { *count = n; return; }
    if (*count != n || data[0].sType != VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV || data[0].pNext) ++errors;
    ++queries;
    queried_queues |= queue == (VkQueue)&second_queue ? 2 : 1;
    data[0].stage = queue == (VkQueue)&second_queue ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    data[0].pCheckpointMarker = (void *)(queue == (VkQueue)&second_queue ? 0
            : span ? markers[5]
            : grouped ? markers[short_group ? extra_queue : 1 + extra_queue]
            : markers[fault_info ? (extra_queue ? 9 : 0) : work ? (extra_queue ? 8 : 3) : operations ? 0 : 1]);
    if (n == 2)
    {
        if (data[1].sType != VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV || data[1].pNext) ++errors;
        data[1].stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        data[1].pCheckpointMarker = (void *)markers[1];
    }
}

static VkResult WINAPI queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence)
{
    /* The CPU driver has one real queue. Only the async fixture submits
     * via the second backend queue, then forwards its work to the driver. */
    if (queue == (VkQueue)&second_queue)
    {
        if (!probe_async || !primary_queue) { ++errors; return VK_ERROR_INITIALIZATION_FAILED; }
        queue = primary_queue;
    }
    if (fail_submit) { ++faults; return VK_ERROR_DEVICE_LOST; }
    return submit(queue, count, info, fence);
}

static VkResult WINAPI queue_idle(VkQueue queue)
{
    return queue == (VkQueue)&second_queue ? VK_SUCCESS : wait_idle(queue);
}

static VkResult WINAPI wait_timeline(VkDevice device, const VkSemaphoreWaitInfoKHR *info, uint64_t timeout)
{
    VkResult vr = wait_semaphores(device, info, timeout);

    /* Finish the real software work, then fail only the worker's observation. */
    if (vr == VK_SUCCESS && InterlockedExchange(&fail_wait, 0))
    {
        if (probe_loss)
        {
            timed_out = info->pSemaphores[0];
            return VK_TIMEOUT;
        }
        ++faults;
        return VK_ERROR_DEVICE_LOST;
    }
    return vr;
}

static VkResult WINAPI read_counter(VkDevice device, VkSemaphore semaphore, uint64_t *value)
{
    if (timed_out && semaphore == timed_out)
    {
        timed_out = VK_NULL_HANDLE;
        /* The first wait recovers before the watchdog. In the retirement
         * test, let the second wait reach the independent queue query. */
        if (++probes == 2 && probe_retire) InterlockedExchange(&fail_wait, 1);
        if (probes == (probe_retire ? 3 : 2))
        {
            ++faults;
            return VK_ERROR_DEVICE_LOST;
        }
    }
    else if (probe_retire && probes == 2)
    {
        ++rechecks;
        if (extra_queue)
        {
            /* The output of a failed call must be ignored. */
            *value = UINT64_MAX;
            ++faults;
            return VK_ERROR_DEVICE_LOST;
        }
    }
    return get_counter(device, semaphore, value);
}

static VkResult WINAPI create_buffer_view(VkDevice device, const VkBufferViewCreateInfo *info,
        const VkAllocationCallbacks *alloc, VkBufferView *view)
{
    if (fail_view)
    {
        ++view_failures;
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    return create_view(device, info, alloc, view);
}

static VkResult WINAPI watch_create_buffer(VkDevice device, const VkBufferCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkBuffer *buffer)
{
    VkResult vr = create_buffer(device, info, allocator, buffer);

    if (vr == VK_SUCCESS && watch)
    {
        if (*watch) ++errors;
        *watch = *buffer;
    }
    return vr;
}

static void WINAPI watch_destroy_buffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator)
{
    unsigned int i;

    for (i = 0; buffer && i < 2; ++i)
        if (buffer == watched[i]) InterlockedOr(&destroyed, 1u << i);
    destroy_buffer(device, buffer, allocator);
}

static PFN_vkVoidFunction WINAPI device_proc(VkDevice device, const char *name)
{
    PFN_vkVoidFunction orig = get_device_proc(device, name);
    if (retire_order && !strcmp(name, "vkCreateBuffer"))
    {
        create_buffer = (void *)orig;
        return (PFN_vkVoidFunction)watch_create_buffer;
    }
    if (retire_order && !strcmp(name, "vkDestroyBuffer"))
    {
        destroy_buffer = (void *)orig;
        return (PFN_vkVoidFunction)watch_destroy_buffer;
    }
    if (retire_order) return orig;
    if (view_loss && !strcmp(name, "vkCreateBufferView"))
    {
        create_view = (void *)orig;
        return (PFN_vkVoidFunction)create_buffer_view;
    }
    if (bindings && !strcmp(name, "vkBindBufferMemory"))
    {
        bind_buffer = (void *)orig;
        return (PFN_vkVoidFunction)bind_placed;
    }
    if (fault_info && !strcmp(name, "vkGetDeviceFaultInfoEXT")) return (PFN_vkVoidFunction)read_fault;
    if (probe_loss && orig && (!strcmp(name, "vkGetSemaphoreCounterValueKHR") || !strcmp(name, "vkGetSemaphoreCounterValue")))
    {
        get_counter = (void *)orig;
        return (PFN_vkVoidFunction)read_counter;
    }
    if (wait_loss && orig && (!strcmp(name, "vkWaitSemaphoresKHR") || !strcmp(name, "vkWaitSemaphores")))
    {
        wait_semaphores = (void *)orig;
        return (PFN_vkVoidFunction)wait_timeline;
    }
    if (!strcmp(name, "vkCmdDispatch")) { dispatch = (void *)orig; return (PFN_vkVoidFunction)record_dispatch; }
    if (!strcmp(name, "vkCmdDispatchIndirect"))
    {
        dispatch_indirect = (void *)orig;
        return (PFN_vkVoidFunction)record_indirect;
    }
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
    if (bindings && !strcmp(name, "vkCreateDebugUtilsMessengerEXT")) return (PFN_vkVoidFunction)create_messenger;
    if (bindings && !strcmp(name, "vkDestroyDebugUtilsMessengerEXT")) return (PFN_vkVoidFunction)destroy_messenger;
    if (fault_info && orig && (!strcmp(name, "vkGetPhysicalDeviceFeatures2KHR") || !strcmp(name, "vkGetPhysicalDeviceFeatures2")))
    {
        get_features = (void *)orig;
        return (PFN_vkVoidFunction)features;
    }
    if (!strcmp(name, "vkGetDeviceProcAddr")) { get_device_proc = (void *)orig; return (PFN_vkVoidFunction)device_proc; }
    if (retire_order) return orig;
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

static int failed_root_binding(ID3D12Device *device, ID3D12CommandQueue *queue,
        ID3D12CommandAllocator *allocator, ID3D12GraphicsCommandList *first, BOOL compute)
{
    D3D12_ROOT_PARAMETER param = {.ParameterType = compute
            ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_SRV};
    D3D12_ROOT_SIGNATURE_DESC desc = {.NumParameters = 1, .pParameters = &param};
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 4096,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ID3D12GraphicsCommandList *second;
    ID3D12CommandList *batch[2];
    ID3D12RootSignature *root;
    ID3D12Resource *resource;
    D3D12_GPU_VIRTUAL_ADDRESS va;
    ID3DBlob *blob;

    CHECK(SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL)));
    CHECK(SUCCEEDED(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&root)));
    ID3D10Blob_Release(blob);
    CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, 0, &buffer, D3D12_RESOURCE_STATE_COMMON,
            NULL, &IID_ID3D12Resource, (void **)&resource)));
    va = ID3D12Resource_GetGPUVirtualAddress(resource);
    CHECK(va && create_view);
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
            NULL, &IID_ID3D12GraphicsCommandList, (void **)&second)));
    if (compute)
    {
        ID3D12GraphicsCommandList_SetComputeRootSignature(second, root);
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(second, 0, va);
    }
    else
    {
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(second, root);
        ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(second, 0, va);
    }
    /* A failed replacement must not leave the original binding executable.
     * Simulate an application that ignores the Close failure. */
    view_failures = 0;
    fail_view = TRUE;
    if (compute)
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(second, 0, va + 256);
    else
        ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(second, 0, va + 256);
    fail_view = FALSE;
    CHECK(view_failures == 1);
    CHECK(ID3D12GraphicsCommandList_Close(second) == E_INVALIDARG);
    CHECK(ID3D12Device_GetDeviceRemovedReason(device) == S_OK);
    batch[0] = (ID3D12CommandList *)first;
    batch[1] = (ID3D12CommandList *)second;
    fail_submit = TRUE;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 2, batch);
    fail_submit = FALSE;
    CHECK(!faults && ID3D12Device_GetDeviceRemovedReason(device) == DXGI_ERROR_INVALID_CALL);
    ID3D12GraphicsCommandList_Release(second);
    ID3D12Resource_Release(resource);
    ID3D12RootSignature_Release(root);
    return 0;
}

/* Two logical DIRECT queues wait on different gates. A third queue
 * sharing their VkQueue repeatedly passes both. Use unreferenced buffers
 * as retirement witnesses so a failure never submits invalid GPU work. */
static int check_retire_order(ID3D12Device *device, BOOL reverse)
{
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 4096,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue *queues[3];
    ID3D12GraphicsCommandList *lists[3];
    ID3D12CommandAllocator *allocator;
    ID3D12Fence *gate, *done[3];
    ID3D12Resource *resource;
    unsigned int i, phase, j, serial = 0;
    LONG observed[3];
    HANDLE event;

    CHECK((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&gate)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, desc.Type,
            &IID_ID3D12CommandAllocator, (void **)&allocator)));
    for (i = 0; i < 3; ++i)
    {
        CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&queues[i])));
        CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&done[i])));
        CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, desc.Type, allocator,
                NULL, &IID_ID3D12GraphicsCommandList, (void **)&lists[i])));
        CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(lists[i])));
    }
    destroyed = 0;
    memset(watched, 0, sizeof(watched));
    for (i = 0; i < 2; ++i)
    {
        CHECK(SUCCEEDED(ID3D12CommandQueue_Wait(queues[i], gate, reverse ? 2 - i : i + 1)));
        ID3D12CommandQueue_ExecuteCommandLists(queues[i], 1, (ID3D12CommandList *const *)&lists[i]);
        CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queues[i], done[i], 1)));
        watch = &watched[i];
        CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, 0, &buffer,
                D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&resource)));
        watch = NULL;
        CHECK(watched[i] && !errors);
        ID3D12Resource_Release(resource);
    }
    for (phase = 0; phase < 3; ++phase)
    {
        if (phase)
        {
            CHECK(SUCCEEDED(ID3D12Fence_Signal(gate, phase)));
            CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(done[reverse ? 2 - phase : phase - 1], 1, event)));
            CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        }
        for (j = 0; j < 8; ++j)
        {
            ID3D12CommandQueue_ExecuteCommandLists(queues[2], 1, (ID3D12CommandList *const *)&lists[2]);
            ++serial;
            CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queues[2], done[2], serial)));
            CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(done[2], serial, event)));
            CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        }
        for (i = 0; i < 2; ++i)
            CHECK(ID3D12Fence_GetCompletedValue(done[i]) == ((reverse ? 2 - i : i + 1) <= phase));
        observed[phase] = InterlockedCompareExchange(&destroyed, 0, 0);
    }
    printf("Retired buffer masks %ld %ld %ld.\n", observed[0], observed[1], observed[2]);
    CHECK(SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(device)) && !errors);
    for (i = 0; i < 3; ++i)
    {
        ID3D12GraphicsCommandList_Release(lists[i]);
        ID3D12Fence_Release(done[i]);
        ID3D12CommandQueue_Release(queues[i]);
    }
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Fence_Release(gate);
    CloseHandle(event);
    CHECK(!observed[0] && observed[1] == (reverse ? 0 : 1) && observed[2] == 3);
    return 0;
}

static PFN_vkd3d_fence_set_completion_callback fence_notify;
static HANDLE armed;
static LONG wakes;

static HRESULT count_wake(HANDLE data)
{
    InterlockedIncrement(&wakes);
    return xs_wake_fence_waiter(data);
}

static HRESULT track_wait(ID3D12Fence *fence, UINT64 value, HANDLE data, PFN_vkd3d_signal_event fn, BOOL enable)
{
    HRESULT hr;

    if (fn != xs_wake_fence_waiter) return E_INVALIDARG;
    hr = fence_notify(fence, value, data, count_wake, enable);

    if (enable && hr == S_OK && value == 65) SetEvent(armed);
    return hr;
}

static DWORD WINAPI wait_later(void *arg)
{
    return xs_wait_timed_fence(arg, 65, 5000, track_wait);
}

static int start_timed_wait(ID3D12Fence *fence, HANDLE *thread)
{
    CHECK((armed = CreateEventW(NULL, FALSE, FALSE, NULL)));
    wakes = 0;
    CHECK((*thread = CreateThread(NULL, 0, wait_later, fence, 0, NULL)));
    CHECK(WaitForSingleObject(armed, 2000) == WAIT_OBJECT_0);
    return 0;
}

static int finish_timed_wait(HANDLE thread, DWORD expected)
{
    DWORD result;

    CHECK(WaitForSingleObject(thread, 2000) == WAIT_OBJECT_0);
    CHECK(GetExitCodeThread(thread, &result) && result == expected);
    CHECK(wakes == 1);
    CloseHandle(thread);
    CloseHandle(armed);
    return 0;
}

static int check_timed_waits(ID3D12Device *device)
{
    ID3D12Fence *fence;
    HANDLE thread;
    UINT i;

    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence)));
    CHECK(!start_timed_wait(fence, &thread));
    for (i = 1; i <= 64; ++i)
    {
        CHECK(xs_wait_timed_fence(fence, i, 1, track_wait) == WAIT_TIMEOUT);
        CHECK(SUCCEEDED(ID3D12Fence_Signal(fence, i)));
        CHECK(!ReadAcquire(&wakes));
        CHECK(xs_wait_timed_fence(fence, i, 1, track_wait) == WAIT_OBJECT_0);
    }
    CHECK(WaitForSingleObject(thread, 0) == WAIT_TIMEOUT);
    CHECK(xs_wait_timed_fence(fence, 65, 1, NULL) == WAIT_TIMEOUT);
    CHECK(SUCCEEDED(ID3D12Fence_Signal(fence, 65)));
    CHECK(!finish_timed_wait(thread, WAIT_OBJECT_0));
    CHECK(xs_wait_timed_fence(fence, 65, 1, NULL) == WAIT_OBJECT_0);
    ID3D12Fence_Release(fence);
    return 0;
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
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3D12CommandSignature *signature = NULL;
    ID3D12Resource *arguments = NULL, *live = NULL;
    ID3D12Resource *placed[2] = {NULL, NULL};
    ID3D12CommandQueue *queue;
    ID3D12Device *device;
    ID3D12Fence *fence, *idle;
    HANDLE event, idle_event, waiting = NULL;
    BOOL vote = -1, ballot = -1;

    fail_submit = FALSE;
    marker_count = queries = queried_queues = faults = errors = extension_requests = 0;
    vote_requests = ballot_requests = 0;
    dispatch_count = indirect_count = 0;
    binding_requests = fault_requests = fault_queries = 0;
    CHECK(SUCCEEDED(create(&info, &IID_ID3D12Device, (void **)&device)));
    if (probe_loss) CHECK(!check_timed_waits(device));
    if (retire_order)
    {
        int rc = check_retire_order(device, extra_queue);
        ID3D12Device_Release(device);
        return rc;
    }
    CHECK(ID3D12Device_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SHADER_SUBGROUP_VOTE,
            NULL, sizeof(vote)) == E_INVALIDARG);
    CHECK(ID3D12Device_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SHADER_SUBGROUP_BALLOT,
            &ballot, 1) == E_INVALIDARG && ballot == -1);
    CHECK(ID3D12Device_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SHADER_SUBGROUP_VOTE,
            &vote, sizeof(vote)) == S_OK && vote_requests <= 1 && vote == (BOOL)vote_requests);
    CHECK(ID3D12Device_CheckFeatureSupport(device, WINE_D3D12_FEATURE_SHADER_SUBGROUP_BALLOT,
            &ballot, sizeof(ballot)) == S_OK && ballot_requests <= 1 && ballot == (BOOL)ballot_requests);
    CHECK(extension_requests == (enabled || operations));
    CHECK(fault_requests == !!fault_info);
    CHECK(binding_requests == (bindings && !no_binding_feature));
    CHECK(!!messenger.pfnUserCallback == !!bindings);
    if (probe_async)
        CHECK(SUCCEEDED(create_async(device, &desc, &IID_ID3D12CommandQueue, (void **)&queue)));
    else
        CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&queue)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, desc.Type, &IID_ID3D12CommandAllocator, (void **)&allocator)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, desc.Type, allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list)));
    ID3D12GraphicsCommandList_SetMarker(list, 0, &marker, sizeof(marker));
    if (work)
    {
        /* GLCompute main, local size 1x1x1, empty body. */
        static const uint32_t cs[] =
        {
            0x07230203, 0x00010000, 0, 5, 0,
            0x00020011, 1, 0x0003000e, 0, 1,
            0x0005000f, 5, 3, 0x6e69616d, 0,
            0x00060010, 3, 17, 1, 1, 1,
            0x00020013, 1, 0x00030021, 2, 1,
            0x00050036, 1, 3, 0, 2, 0x000200f8, 4,
            0x000100fd, 0x00010038,
        };
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {0};
        D3D12_ROOT_SIGNATURE_DESC rs = {0};
        D3D12_INDIRECT_ARGUMENT_DESC arg = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
        D3D12_COMMAND_SIGNATURE_DESC sig = {.ByteStride = 16, .NumArgumentDescs = 1, .pArgumentDescs = &arg};
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC resource = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 64,
                .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        uint32_t *words;
        ID3DBlob *blob;

        CHECK(SUCCEEDED(serialize(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL)));
        CHECK(SUCCEEDED(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
                ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&root)));
        ID3D10Blob_Release(blob);
        pso.pRootSignature = root;
        pso.CS.pShaderBytecode = cs;
        pso.CS.BytecodeLength = sizeof(cs);
        CHECK(SUCCEEDED(ID3D12Device_CreateComputePipelineState(device, &pso,
                &IID_ID3D12PipelineState, (void **)&pipeline)));
        ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
        ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
        ID3D12GraphicsCommandList_Dispatch(list, 3, 2, 1);
        ID3D12GraphicsCommandList_Dispatch(list, 4, 2, 1);
        CHECK(dispatch_count == 2 && !errors);
        CHECK(SUCCEEDED(ID3D12Device_CreateCommandSignature(device, &sig, NULL,
                &IID_ID3D12CommandSignature, (void **)&signature)));
        CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, 0, &resource,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&arguments)));
        CHECK(SUCCEEDED(ID3D12Resource_Map(arguments, 0, NULL, (void **)&words)));
        words[2] = words[3] = words[4] = words[6] = words[7] = words[8] = 1;
        ID3D12Resource_Unmap(arguments, 0, NULL);
        ID3D12GraphicsCommandList_ExecuteIndirect(list, signature, 2, arguments, 8, NULL, 0);
        CHECK(indirect_count == 2 && !errors);
        if (grouped && !short_group)
        {
            for (i = 0; i < 33; ++i)
                ID3D12GraphicsCommandList_Dispatch(list, 5 + i, 2, 1);
            CHECK(dispatch_count == 35 && !errors);
        }
        if (fault_info)
        {
            CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, 0, &resource,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&live)));
            live_va = ID3D12Resource_GetGPUVirtualAddress(live);
            retired_va = ID3D12Resource_GetGPUVirtualAddress(arguments);
            CHECK(live_va && retired_va && live_va != retired_va);
            if (binding_requests)
            {
                D3D12_HEAP_DESC hd = {.SizeInBytes = 131072, .Properties = heap, .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
                ID3D12Heap *pool;

                CHECK(live_va > 65536);
                CHECK(SUCCEEDED(ID3D12Device_CreateHeap(device, &hd, &IID_ID3D12Heap, (void **)&pool)));
                placed_bindings = TRUE;
                for (i = 0; i < 2; ++i)
                    CHECK(SUCCEEDED(ID3D12Device_CreatePlacedResource(device, pool, i * 65536, &resource,
                            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&placed[i])));
                placed_bindings = FALSE;
                ID3D12Heap_Release(pool);
            }
        }
    }
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    for (i = 0; i < count; ++i) lists[i] = (ID3D12CommandList *)list;
    if (span)
    {
        /* Submit in reverse recording order. Repeat the top endpoint on
         * the second device to exercise ambiguous submission detection. */
        for (i = 0; i < 2; ++i)
        {
            ID3D12GraphicsCommandList *other;

            CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, desc.Type, allocator, pipeline,
                    &IID_ID3D12GraphicsCommandList, (void **)&other)));
            ID3D12GraphicsCommandList_SetComputeRootSignature(other, root);
            ID3D12GraphicsCommandList_Dispatch(other, 38 + i, 2, 1);
            CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(other)));
            lists[1 - i] = (ID3D12CommandList *)other;
        }
        lists[2] = lists[3] = (ID3D12CommandList *)list;
        count += 2;
    }
    ID3D12CommandQueue_ExecuteCommandLists(queue, count, lists);
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence)));
    CHECK((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    if (probe_loss)
    {
        probes = rechecks = 0;
        InterlockedExchange(&fail_wait, 1);
    }
    CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, 1)));
    CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, 1, event)));
    CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    if (probe_loss) CHECK(probes == 1 && !faults && ID3D12Device_GetDeviceRemovedReason(device) == S_OK);
    CHECK(SUCCEEDED(ID3D12Device_SetPrivateData(device, &watchdog, 0, NULL)));
    CHECK(SUCCEEDED(ID3D12Device_SetPrivateData(device, &watchdog, 0, NULL)));
    CHECK(!queries && !fault_queries && !errors);
    if (span)
    {
        ID3D12CommandList_Release(lists[0]);
        ID3D12CommandList_Release(lists[1]);
        lists[0] = (ID3D12CommandList *)list;
    }
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, allocator, NULL)));
    if (evict)
    {
        /* Discard the extra driver commands while exercising the real bounded
         * checkpoint store. The reset recording is never successfully submitted. */
        ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
        ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
        flooding = TRUE;
        for (i = 0; i < 131072; ++i)
            ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
        flooding = FALSE;
    }
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    CHECK(marker_count == (span ? 9 : grouped ? (short_group ? 4 : 6) : work ? 12 : enabled ? 4 : operations ? 1 : 0));
    if (operations) CHECK(markers[0] == marker);
    if (work)
    {
        unsigned int next = marker_count - 2;

        CHECK(markers[0] && markers[0] != markers[next] && markers[span ? 2 : next - 1] == markers[0] + 1
                && markers[next + 1] == markers[next] + 1);
        if (!grouped)
        {
            CHECK(markers[1] != markers[3] && markers[2] == markers[1]+1 && markers[4] == markers[3]+1);
            CHECK(markers[5] != markers[7] && markers[6] == markers[5]+1 && markers[8] == markers[7]+1);
        }
        else if (span)
            CHECK(markers[1] == markers[0] + 2 * 32 + 1 && markers[4] == markers[3] + 1 && markers[6] == markers[5] + 1);
        else if (!short_group)
            CHECK(markers[1] == markers[0] + 2 * 16 + 1 && markers[2] == markers[0] + 2 * 32 + 1);
        ID3D12CommandSignature_Release(signature);
        ID3D12Resource_Release(arguments);
        ID3D12PipelineState_Release(pipeline);
        ID3D12RootSignature_Release(root);
    }
    else if (enabled)
        CHECK(markers[0] && markers[0] != markers[2] && markers[1] == markers[0]+1 && markers[3] == markers[2]+1);
    if (binding_requests) binding_history();
    /* A failed execute has no attached signal. Waiters, including those on
     * other fences, must still see removal without another submission. */
    CHECK(ID3D12Device_GetDeviceRemovedReason(device) == S_OK);
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&idle)));
    CHECK((idle_event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, 2, event)));
    CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(idle, UINT64_MAX, idle_event)));
    CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    CHECK(WaitForSingleObject(idle_event, 0) == WAIT_TIMEOUT);
    if (probe_loss) CHECK(!start_timed_wait(idle, &waiting));
    if (view_loss)
    {
        CHECK(!failed_root_binding(device, queue, allocator, list, extra_queue));
    }
    else if (wait_loss)
    {
        CHECK(wait_semaphores);
        InterlockedExchange(&fail_wait, 1);
        CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, 2)));
    }
    else
    {
        fail_submit = TRUE;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
        fail_submit = FALSE;
    }
    CHECK(WaitForSingleObject(event, 1000) == WAIT_OBJECT_0);
    CHECK(WaitForSingleObject(idle_event, 1000) == WAIT_OBJECT_0);
    for (i = 0; i < 2; ++i)
        if (placed[i]) ID3D12Resource_Release(placed[i]);
    if (live) ID3D12Resource_Release(live);
    CHECK(ID3D12Device_GetDeviceRemovedReason(device) == (view_loss ? DXGI_ERROR_INVALID_CALL : DXGI_ERROR_DEVICE_REMOVED));
    CHECK(ID3D12Fence_GetCompletedValue(fence) == UINT64_MAX);
    CHECK(ID3D12Fence_GetCompletedValue(idle) == UINT64_MAX);
    if (probe_loss)
    {
        CHECK(!finish_timed_wait(waiting, WAIT_FAILED));
        CHECK(xs_wait_timed_fence(idle, 1, 500, fence_notify) == WAIT_FAILED);
    }
    CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(idle, 1, idle_event)));
    CHECK(WaitForSingleObject(idle_event, 0) == WAIT_OBJECT_0);
    ID3D12Fence_Release(idle);
    CloseHandle(idle_event);
    CloseHandle(event);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    /* Removal wakes fence waiters before the worker finishes querying
     * checkpoints. Queue destruction joins that worker. */
    if (probe_retire) CHECK(probes == (extra_queue ? 2 : 3) && rechecks == 1);
    else if (probe_loss) CHECK(probes == 2);
    printf("extra=%d requested=%u markers=%u faults=%u queries=%u errors=%u\n",
            extra_queue, extension_requests, marker_count, faults, queries, errors);
    CHECK(faults == (view_loss ? 0 : wait_loss ? 1 : 2) && queries == (enabled || operations ? 1 + extra_queue : 0) && !errors);
    CHECK(queried_queues == (enabled || operations ? (extra_queue ? 3 : 1) : 0));
    CHECK(fault_queries == (fault_info ? 2 : 0));
    CHECK(!messenger.pfnUserCallback && !errors);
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
    short_group = argc == 2 && !strcmp(argv[1], "--group-short");
    span = argc == 2 && (!strcmp(argv[1], "--span") || !strcmp(argv[1], "--span-evict"));
    grouped = span || short_group || (argc == 2 && (!strcmp(argv[1], "--group") || !strcmp(argv[1], "--group-evict")));
    evict = argc == 2 && (!strcmp(argv[1], "--evict") || !strcmp(argv[1], "--group-evict") || !strcmp(argv[1], "--span-evict"));
    fault_only = argc == 2 && !strcmp(argv[1], "--fault-only");
    no_binding_feature = argc == 2 && !strcmp(argv[1], "--bindings-unsupported");
    bindings = no_binding_feature || (argc == 2 && !strcmp(argv[1], "--bindings"));
    fault_info = bindings || fault_only || (argc == 2 && !strcmp(argv[1], "--fault"));
    probe_async = argc == 2 && !strcmp(argv[1], "--probe-async");
    probe_retire = probe_async || (argc == 2 && !strcmp(argv[1], "--probe-retire"));
    work = probe_retire || grouped || evict || (fault_info && !fault_only) || (argc == 2 && !strcmp(argv[1], "--work"));
    probe_loss = probe_retire || (argc == 2 && !strcmp(argv[1], "--probe-loss"));
    enabled = wrap || work || probe_loss || (argc == 2 && !strcmp(argv[1], "--enabled"));
    wait_loss = probe_loss || (argc == 2 && !strcmp(argv[1], "--wait-loss"));
    view_loss = argc == 2 && !strcmp(argv[1], "--view-loss");
    retire_order = argc == 2 && !strcmp(argv[1], "--retire-order");
    CHECK(argc == 1 || enabled || operations || unsupported || wait_loss || view_loss || fault_only || retire_order);

    CHECK((backend = LoadLibraryA("wined3d.dll")) && (vulkan = LoadLibraryA("vulkan-1.dll")));
    CHECK((create = (void *)GetProcAddress(backend, "vkd3d_create_device")));
    if (probe_loss) CHECK((fence_notify = (void *)GetProcAddress(backend, "vkd3d_fence_set_completion_callback")));
    if (probe_async) CHECK((create_async = (void *)GetProcAddress(backend, "vkd3d_create_async_direct_queue")));
    CHECK((serialize = (void *)GetProcAddress(backend, "vkd3d_serialize_root_signature")));
    CHECK((get_instance_proc = (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr")));
    CHECK((get_properties = (void *)GetProcAddress(vulkan, "vkGetPhysicalDeviceProperties")));
    extra_queue = FALSE;
    CHECK(!exercise(create, enabled));
    extra_queue = TRUE;
    CHECK(!exercise(create, enabled));
    puts("Queue checkpoint checks passed.");
    return 0;
}
