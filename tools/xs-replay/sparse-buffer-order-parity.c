/* Exercise sparse creation and fence-ordered remapping through the Wine D3D12 backend. */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "wine/gameos_memory.h"
#include "vkd3d.h"

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
enum { PAGE = 65536, WINDOW = 1024, PREFIX = PAGE - WINDOW / 2 };

typedef HRESULT (CDECL *create_sparse_buffer)(ID3D12Device *, uint64_t, struct vkd3d_sparse_buffer *, ID3D12Resource **);
typedef HRESULT (CDECL *create_sparse_window)(ID3D12Device *, uint64_t, uint64_t,
        struct vkd3d_sparse_buffer *, ID3D12Resource **);
typedef HRESULT (CDECL *queue_bind_sparse_buffers)(ID3D12CommandQueue *, unsigned int, const VkSparseBufferMemoryBindInfo *);
typedef HRESULT (CDECL *copy_buffer_regions)(ID3D12GraphicsCommandList *, ID3D12Resource *,
        ID3D12Resource *, unsigned int, const VkBufferCopy *);
typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

struct frame_snapshot
{
    struct gameos_physical_alias lease;
    UINT32 map[5];
};

static LONG acquire_snapshot(graphics_call call, BYTE *address, unsigned int size, struct frame_snapshot *snapshot)
{
    snapshot->lease = (struct gameos_physical_alias){.address = (UINT_PTR)address, .size = size};
    return call(GAMEOS_ACQUIRE_PHYSICAL_ALIAS, &snapshot->lease, sizeof(snapshot->lease),
            snapshot->map, sizeof(snapshot->map));
}

static VkDeviceSize physical_offset(const struct frame_snapshot *bank, UINT32 frame)
{
    const struct gameos_physical_frame_map *map = (const void *)bank->map;
    unsigned int i;

    for (i = 0; i < map->frame_count; ++i)
        if (map->frames[i] == frame) return (VkDeviceSize)i * map->frame_size;
    return ~(VkDeviceSize)0;
}

static HRESULT signal_event(HANDLE event)
{
    return SetEvent(event) ? S_OK : E_FAIL;
}

static HRESULT create_cpu_buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, UINT64 size, ID3D12Resource **buffer)
{
    D3D12_HEAP_PROPERTIES heap = {.Type = type, .CreationNodeMask = 1, .VisibleNodeMask = 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_RESOURCE_STATES state = type == D3D12_HEAP_TYPE_UPLOAD
            ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
    return ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
            &IID_ID3D12Resource, (void **)buffer);
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

static void execute(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list)
{
    ID3D12CommandList *base = (ID3D12CommandList *)list;

    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &base);
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_RANGE read_range = {0, 2 * WINDOW};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC view_desc = {.Format = DXGI_FORMAT_R32_UINT,
            .ViewDimension = D3D12_UAV_DIMENSION_BUFFER, .Buffer = {WINDOW / 8 + 1, 1}};
    const UINT clear_value[4] = {0x77777777};
    const VkBufferCopy patch = {3 * PAGE, WINDOW / 2 - 4, 4};
    const struct vkd3d_application_info app = {.type = VKD3D_STRUCTURE_TYPE_APPLICATION_INFO,
            .api_version = VKD3D_API_VERSION_1_2};
    struct vkd3d_instance_create_info instance_info = {.type = VKD3D_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .next = &app, .pfn_signal_event = signal_event, .wchar_size = sizeof(WCHAR)};
    const struct vkd3d_device_create_info device_info = {.type = VKD3D_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .minimum_feature_level = D3D_FEATURE_LEVEL_11_0, .instance_create_info = &instance_info};
    struct vkd3d_sparse_buffer canonical, view;
    PFN_vkd3d_create_device create_device;
    PFN_vkd3d_get_vk_device get_device;
    PFN_vkd3d_get_vk_physical_device get_physical;
    PFN_vkd3d_acquire_vk_queue acquire_queue;
    PFN_vkd3d_release_vk_queue release_queue;
    PFN_vkGetDeviceProcAddr device_proc;
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties;
    PFN_vkGetPhysicalDeviceProperties get_properties;
    PFN_vkAllocateMemory allocate_memory;
    PFN_vkFreeMemory free_memory;
    VkPhysicalDeviceMemoryProperties memory_properties;
    VkPhysicalDeviceProperties properties;
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkSparseBufferMemoryBindInfo buffers[2];
    VkSparseMemoryBind pages[3];
    VkDeviceMemory memory;
    VkPhysicalDevice physical;
    VkDevice vk_device;
    LARGE_INTEGER before, submitted, frequency;
    ID3D12Device *device;
    ID3D12CommandQueue *queue, *consumer;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list, *middle = NULL, *after;
    ID3D12Resource *source, *alias, *upload, *readback, *whole;
    D3D12_RESOURCE_BARRIER aliasing = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
    ID3D12DescriptorHeap *heap;
    D3D12_RESOURCE_DESC desc;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = {0};
    ID3D12Fence *fence, *gate, *mapped = NULL;
    HANDLE event;
    HMODULE backend, vulkan;
    create_sparse_buffer create;
    create_sparse_window create_window;
    queue_bind_sparse_buffers bind_sparse;
    copy_buffer_regions batch_copy;
    graphics_call gameos;
    struct frame_snapshot bank_frames, before_frames, after_frames;
    struct gameos_physical_frame_map *bank_map = (void *)bank_frames.map;
    struct gameos_physical_frame_map *before_map = (void *)before_frames.map;
    struct gameos_physical_frame_map *after_map = (void *)after_frames.map;
    struct
    {
        UINT64 epoch;
        UINT32 frame_count;
        struct gameos_physical_write frames[1];
    } cpu_write = {.frame_count = 1};
    const ULONG cpu_write_size = offsetof(struct gameos_physical_writes, frames) + sizeof(*cpu_write.frames);
    ULONG_PTR pfns[3], frame_count = 3;
    ULONG_PTR dirty_count = 1;
    void *dirty;
    DWORD granularity;
    BYTE *data, *guest_bank, *guest_alias, *writer;
    unsigned int i, pass;
    BOOL cross = argc == 2 && !strcmp(argv[1], "--cross-queue");
    BOOL consecutive = argc == 2 && !strcmp(argv[1], "--consecutive");
    BOOL external = argc == 2 && !strcmp(argv[1], "--external-queue");
    BOOL intervening = argc == 2 && !strcmp(argv[1], "--intervening-work");
    const unsigned int extra_binds = consecutive ? 1 : argc == 2 && !strcmp(argv[1], "--bind-burst") ? 256 : 0;
    HRESULT hr;

    CHECK(argc == 1 || cross || extra_binds || external || intervening);
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK((backend = LoadLibraryA("wined3d.dll")) && (vulkan = LoadLibraryA("vulkan-1.dll")));
    create_device = (void *)GetProcAddress(backend, "vkd3d_create_device");
    instance_info.pfn_vkGetInstanceProcAddr = (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr");
    CHECK(create_device && instance_info.pfn_vkGetInstanceProcAddr);
    hr = create_device(&device_info, &IID_ID3D12Device, (void **)&device);
    if (FAILED(hr)) fprintf(stderr, "Windowless D3D12 device creation returned %#lx\n", (unsigned long)hr);
    CHECK(SUCCEEDED(hr));
    create = (void *)GetProcAddress(backend, "vkd3d_create_sparse_buffer");
    create_window = (void *)GetProcAddress(backend, "vkd3d_create_sparse_buffer_window");
    bind_sparse = (void *)GetProcAddress(backend, "vkd3d_queue_bind_sparse_buffers");
    batch_copy = (void *)GetProcAddress(backend, "vkd3d_copy_buffer_regions");
    get_device = (void *)GetProcAddress(backend, "vkd3d_get_vk_device");
    get_physical = (void *)GetProcAddress(backend, "vkd3d_get_vk_physical_device");
    acquire_queue = (void *)GetProcAddress(backend, "vkd3d_acquire_vk_queue");
    release_queue = (void *)GetProcAddress(backend, "vkd3d_release_vk_queue");
    CHECK(!external || (acquire_queue && release_queue));
    device_proc = (void *)GetProcAddress(vulkan, "vkGetDeviceProcAddr");
    get_memory_properties = (void *)GetProcAddress(vulkan, "vkGetPhysicalDeviceMemoryProperties");
    get_properties = (void *)GetProcAddress(vulkan, "vkGetPhysicalDeviceProperties");
    CHECK(create && create_window && bind_sparse && batch_copy
            && get_device && get_physical && device_proc && get_memory_properties && get_properties);
    vk_device = get_device(device);
    physical = get_physical(device);
    get_properties(physical, &properties);
    CHECK(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    printf("D3D12 device on %s\n", properties.deviceName);
    allocate_memory = (void *)device_proc(vk_device, "vkAllocateMemory");
    free_memory = (void *)device_proc(vk_device, "vkFreeMemory");
    CHECK(allocate_memory && free_memory);

    CHECK(create(device, PAGE + 1, &view, &alias) == E_INVALIDARG && !alias && !view.buffer);
    CHECK(create_window(device, UINT64_MAX, PREFIX, &view, &alias) == E_INVALIDARG && !alias && !view.buffer);
    CHECK(create_window(device, WINDOW, PREFIX + 1, &view, &alias) == DXGI_ERROR_UNSUPPORTED && !alias && !view.buffer);
    hr = create(device, 3 * PAGE, &canonical, &source);
    if (FAILED(hr)) fprintf(stderr, "Sparse resource creation returned %#lx\n", (unsigned long)hr);
    CHECK(SUCCEEDED(hr));
    CHECK(SUCCEEDED(create_window(device, WINDOW, PREFIX, &view, &alias)));
    desc = ID3D12Resource_GetDesc(alias);
    CHECK(desc.Width == WINDOW && view.requirements.size == 2 * PAGE);
    CHECK(canonical.buffer != view.buffer && ID3D12Resource_GetGPUVirtualAddress(source)
            && ID3D12Resource_GetGPUVirtualAddress(source) != ID3D12Resource_GetGPUVirtualAddress(alias));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue)));
    consumer = queue;
    if (cross)
    {
        CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&consumer)));
        CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&mapped)));
    }
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator)));
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&list)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence)));
    CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&gate)));
    CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heap)));
    cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
    ID3D12Device_CreateUnorderedAccessView(device, alias, NULL, &view_desc, cpu);
    CHECK((event = CreateEventA(NULL, FALSE, FALSE, NULL)));
    get_memory_properties(physical, &memory_properties);
    for (i = 0; i < memory_properties.memoryTypeCount; ++i)
        if ((canonical.requirements.memoryTypeBits & view.requirements.memoryTypeBits & (1u << i))
                && (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
    CHECK(i < memory_properties.memoryTypeCount);
    allocation.allocationSize = canonical.requirements.size;
    allocation.memoryTypeIndex = i;
    CHECK(allocate_memory(vk_device, &allocation, NULL, &memory) == VK_SUCCESS);

    gameos = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    CHECK(gameos);
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &frame_count, pfns) && frame_count == 3);
    CHECK((guest_bank = VirtualAlloc(NULL, 3 * PAGE, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((guest_alias = VirtualAlloc(NULL, 2 * PAGE, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((writer = VirtualAlloc(NULL, PAGE, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    CHECK(MapUserPhysicalPages(guest_bank, 3, pfns) && MapUserPhysicalPages(guest_alias, 2, pfns));
    CHECK(MapUserPhysicalPages(writer, 1, pfns) && !ResetWriteWatch(writer, PAGE));
    for (i = 0; i < 3; ++i) memset(guest_bank + i * PAGE, 0x11 * (1 + i), PAGE);
    CHECK(!acquire_snapshot(gameos, guest_bank, 3 * PAGE, &bank_frames));
    CHECK(!acquire_snapshot(gameos, guest_alias + PREFIX, WINDOW, &before_frames));
    CHECK(bank_map->frame_size == PAGE && bank_map->frame_count == 3);
    CHECK(before_map->frame_size == PAGE && before_map->frame_count == 2 && before_frames.lease.offset == PREFIX);
    cpu_write.frames[0].frame = bank_map->frames[0];
    CHECK(!gameos(GAMEOS_QUERY_PHYSICAL_WRITES, &cpu_write, cpu_write_size, NULL, 0)
            && cpu_write.frames[0].pages == 0xffff);

    pages[0] = (VkSparseMemoryBind){.size = 3 * PAGE, .memory = memory};
    for (i = 0; i < 2; ++i)
    {
        VkDeviceSize offset = physical_offset(&bank_frames, before_map->frames[i]);

        CHECK(offset < 3 * PAGE);
        pages[1 + i] = (VkSparseMemoryBind){.resourceOffset = i * PAGE, .size = PAGE, .memory = memory, .memoryOffset = offset};
    }
    buffers[0] = (VkSparseBufferMemoryBindInfo){canonical.buffer, 1, pages};
    buffers[1] = (VkSparseBufferMemoryBindInfo){view.buffer, 2, pages + 1};
    CHECK(SUCCEEDED(create_cpu_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 3 * PAGE + 8, &upload)));
    CHECK(SUCCEEDED(create_cpu_buffer(device, D3D12_HEAP_TYPE_READBACK, 2 * WINDOW, &readback)));
    CHECK(SUCCEEDED(create_cpu_buffer(device, D3D12_HEAP_TYPE_READBACK, WINDOW, &whole)));
    CHECK(SUCCEEDED(ID3D12Resource_Map(upload, 0, NULL, (void **)&data)));
    memcpy(data, (const void *)(UINT_PTR)bank_frames.lease.base, 3 * PAGE);
    memset(data + 3 * PAGE, 0xa5, 4);
    ID3D12Resource_Unmap(upload, 0, NULL);
    transition(list, source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, source, 0, upload, 0, 3 * PAGE);
    aliasing.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){source, alias};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &aliasing);
    transition(list, alias, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(SUCCEEDED(batch_copy(list, alias, upload, 1, &patch)));
    transition(list, alias, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint(list, gpu, cpu, alias, clear_value, 0, NULL);
    transition(list, alias, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, alias, 0, WINDOW);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
    if (intervening)
    {
        CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
                &IID_ID3D12GraphicsCommandList, (void **)&middle)));
        transition(middle, alias, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList_CopyBufferRegion(middle, alias, WINDOW / 2 + 12, upload, 3 * PAGE, 4);
        transition(middle, alias, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(middle)));
    }
    CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&after)));
    aliasing.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){alias, source};
    ID3D12GraphicsCommandList_ResourceBarrier(after, 1, &aliasing);
    ID3D12GraphicsCommandList_CopyBufferRegion(after, source, PAGE - 8, upload, 3 * PAGE + 4, 4);
    aliasing.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){source, alias};
    ID3D12GraphicsCommandList_ResourceBarrier(after, 1, &aliasing);
    ID3D12GraphicsCommandList_CopyBufferRegion(after, readback, WINDOW, alias, 0, WINDOW);
    ID3D12GraphicsCommandList_CopyResource(after, whole, alias);
    CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(after)));

    CHECK(bind_sparse(queue, 1, NULL) == E_INVALIDARG);
    CHECK(SUCCEEDED(ID3D12CommandQueue_Wait(queue, gate, 1)));
    CHECK(SUCCEEDED(bind_sparse(queue, 2, buffers)));
    execute(queue, list);
    if (middle) execute(queue, middle);
    CHECK(MapUserPhysicalPages(guest_alias + PAGE, 1, pfns + 2));
    CHECK(gameos(GAMEOS_CHECK_PHYSICAL_ALIAS, &before_frames.lease, sizeof(before_frames.lease), NULL, 0));
    CHECK(!acquire_snapshot(gameos, guest_alias + PREFIX, WINDOW, &after_frames));
    CHECK(after_map->frame_count == 2 && after_map->frames[0] == before_map->frames[0]);
    CHECK(after_map->frames[1] != before_map->frames[1]);
    pages[1] = (VkSparseMemoryBind){.resourceOffset = PAGE, .size = PAGE, .memory = memory,
            .memoryOffset = physical_offset(&bank_frames, after_map->frames[1])};
    CHECK(pages[1].memoryOffset < 3 * PAGE);
    buffers[1].bindCount = 1;
    if (extra_binds)
    {
        VkDeviceSize final_offset = pages[1].memoryOffset;
        VkDeviceSize prior_offset = physical_offset(&bank_frames, before_map->frames[1]);

        CHECK(prior_offset < 3 * PAGE && prior_offset != final_offset);
        for (i = 0; i < extra_binds; ++i)
        {
            pages[1].memoryOffset = (i ^ extra_binds) & 1 ? prior_offset : final_offset;
            CHECK(SUCCEEDED(bind_sparse(queue, 1, buffers + 1)));
        }
        pages[1].memoryOffset = final_offset;
    }
    CHECK(SUCCEEDED(bind_sparse(queue, 1, buffers + 1)));
    memset(pages, 0, sizeof(pages));
    memset(buffers, 0, sizeof(buffers));
    if (cross)
    {
        CHECK(SUCCEEDED(ID3D12CommandQueue_Wait(consumer, mapped, 1)));
        CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, mapped, 1)));
    }
    if (!external)
    {
        execute(consumer, after);
        CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(consumer, fence, 1)));
    }
    CHECK(ID3D12Fence_GetCompletedValue(fence) == 0);
    CHECK(SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, 1, event)));
    CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    memset(writer + PAGE - 8, 0x4e, 4);
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, writer, PAGE, &dirty, &dirty_count, &granularity));
    CHECK(dirty_count == 1 && dirty == writer + PAGE - 4096 && granularity == 4096);
    CHECK(!gameos(GAMEOS_QUERY_PHYSICAL_WRITES, &cpu_write, cpu_write_size, NULL, 0)
            && cpu_write.frames[0].pages == (1 << 15));
    CHECK(SUCCEEDED(ID3D12Resource_Map(upload, 0, NULL, (void **)&data)));
    memcpy(data + 3 * PAGE + 4, (const BYTE *)(UINT_PTR)after_frames.lease.base + PAGE - 8, 4);
    ID3D12Resource_Unmap(upload, 0, NULL);
    CHECK(QueryPerformanceCounter(&before));
    CHECK(SUCCEEDED(ID3D12Fence_Signal(gate, 1)));
    CHECK(QueryPerformanceCounter(&submitted));
    if (external)
    {
        CHECK(acquire_queue(queue));
        release_queue(queue);
        execute(consumer, after);
        CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(consumer, fence, 1)));
    }
    CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    CHECK(SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(device)));

    CHECK(SUCCEEDED(ID3D12Resource_Map(readback, 0, &read_range, (void **)&data)));
    for (pass = 0; pass < 2; ++pass)
        for (i = 0; i < WINDOW; ++i)
        {
            BYTE expected = i < WINDOW / 2 ? 0x11 : pass ? 0x33 : 0x22;

            if (i >= WINDOW / 2 - 4 && i < WINDOW / 2) expected = 0xa5;
            if (pass && i >= WINDOW / 2 - 8 && i < WINDOW / 2 - 4) expected = 0x4e;
            if (!pass && i >= WINDOW / 2 + 4 && i < WINDOW / 2 + 8) expected = 0x77;
            CHECK(data[pass * WINDOW + i] == expected);
        }
    {
        const D3D12_RANGE range = {0, WINDOW};
        BYTE *whole_data;

        CHECK(SUCCEEDED(ID3D12Resource_Map(whole, 0, &range, (void **)&whole_data)));
        CHECK(!memcmp(whole_data, data + WINDOW, WINDOW));
        ID3D12Resource_Unmap(whole, 0, NULL);
    }
    ID3D12Resource_Unmap(readback, 0, NULL);
    printf("%u D3D12 bytes matched across the sparse window remap, typed clear and partial upload using %s\n",
            3 * WINDOW, cross ? "a second command queue" : "one command queue");
    if (extra_binds > 1)
    {
        CHECK(QueryPerformanceFrequency(&frequency));
        printf("%u consecutive rebinds completed host submission in %.3f ms\n", extra_binds + 1,
                1000.0 * (submitted.QuadPart - before.QuadPart) / frequency.QuadPart);
    }

    ID3D12DescriptorHeap_Release(heap);
    ID3D12Resource_Release(whole);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    ID3D12Resource_Release(alias);
    ID3D12Resource_Release(source);
    free_memory(vk_device, memory, NULL);
    CHECK(!gameos(GAMEOS_RELEASE_PHYSICAL_ALIAS, &before_frames.lease, sizeof(before_frames.lease), NULL, 0));
    CHECK(!gameos(GAMEOS_RELEASE_PHYSICAL_ALIAS, &after_frames.lease, sizeof(after_frames.lease), NULL, 0));
    CHECK(!gameos(GAMEOS_RELEASE_PHYSICAL_ALIAS, &bank_frames.lease, sizeof(bank_frames.lease), NULL, 0));
    CHECK(MapUserPhysicalPages(writer, 1, NULL) && VirtualFree(writer, 0, MEM_RELEASE));
    CHECK(MapUserPhysicalPages(guest_alias, 2, NULL) && MapUserPhysicalPages(guest_bank, 3, NULL));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &frame_count, pfns) && frame_count == 3);
    CHECK(VirtualFree(guest_alias, 0, MEM_RELEASE) && VirtualFree(guest_bank, 0, MEM_RELEASE));
    CloseHandle(event);
    ID3D12Fence_Release(gate);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(after);
    if (middle) ID3D12GraphicsCommandList_Release(middle);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    if (cross)
    {
        ID3D12Fence_Release(mapped);
        ID3D12CommandQueue_Release(consumer);
    }
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    return 0;
}
