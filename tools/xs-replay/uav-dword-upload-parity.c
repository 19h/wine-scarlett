/* A GPU write to a placed UAV buffer must survive a later CPU write to another dword of the same 64-byte block.
 *
 * The title's unified memory holds one copy: the GPU's dword stays until something writes it. The upload diff
 * compares title memory with its shadow, which never sees GPU writes; a block upload sends the stale title bytes of
 * every dword in the block. Pass 1 uploads the initial bytes and then writes dword 1 on the host GPU only (what a
 * shader UAV store does). The CPU then writes dword 2. Pass 2 must keep the GPU's dword 1 and carry dword 2.
 * XS_UAV_DWORD_UPLOAD=0 restores block uploads and is expected to fail. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s failed with %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

enum { BUFFER_BYTES = 65536 };

static int submit(struct xs_cmd_queue *queue, struct xs_cmd_list *list, ID3D12Fence *fence, UINT64 value,
        HANDLE finished)
{
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    if (FAILED(METHOD(queue, 16, signal_fn)(queue, fence, value))) return 0;
    if (FAILED(ID3D12Fence_SetEventOnCompletion(fence, value, finished))) return 0;
    return WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0;
}

int main(int argc, char **argv)
{
    static const UINT32 initial = 0xaaaaaaaa, gpu_value = 0xbbbbbbbb, cpu_value = 0xcccccccc;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES read_heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES upload_heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = BUFFER_BYTES, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC staging_desc = desc;
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_resource *buffer;
    ID3D12Resource *readback, *source;
    ID3D12Fence *fence;
    UINT32 *data = VirtualAlloc(NULL, BUFFER_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), *read, *src;
    const char *option = getenv("XS_UAV_DWORD_UPLOAD");
    const bool dword_uploads = !option || strcmp(option, "0");
    void *allocator;
    unsigned int i;

    EXPECT(dll && finished && data);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    for (i = 0; i < BUFFER_BYTES / 4; ++i) data[i] = initial;
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)data, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&buffer));
    EXPECT(buffer->uav_buf_shadow && buffer->host_res && !buffer->mapped_upload_ptr);

    staging_desc.Width = 256;
    staging_desc.Flags = 0;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &read_heap, 0, &staging_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &upload_heap, 0, &staging_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&source));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&read));
    CHECK(ID3D12Resource_Map(source, 0, NULL, (void **)&src));
    src[0] = gpu_value;

    /* Pass 1: the submission uploads the initial bytes, then the list writes dword 1 on the GPU only. */
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
            (void **)&list));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, buffer->host_res, 4, source, 0, 4);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, buffer->host_res, 0, 64);
    CHECK(METHOD(list, 9, close_fn)(list));
    EXPECT(submit(queue, list, fence, 1, finished));
    EXPECT(read[0] == initial && read[1] == gpu_value && read[2] == initial);
    IUnknown_Release((IUnknown *)list);

    /* Pass 2: the CPU writes dword 2 of the same block. */
    data[2] = cpu_value;
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
            (void **)&list));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, buffer->host_res, 0, 64);
    CHECK(METHOD(list, 9, close_fn)(list));
    EXPECT(submit(queue, list, fence, 2, finished));
    printf("dword0 %#x dword1 %#x dword2 %#x dword3 %#x\n", read[0], read[1], read[2], read[3]);
    EXPECT(read[2] == cpu_value);
    EXPECT(read[0] == initial && read[3] == initial);
    if (dword_uploads) EXPECT(read[1] == gpu_value);
    else if (read[1] != initial) printf("block upload kept the GPU dword: the diff did not run as expected\n");
    IUnknown_Release((IUnknown *)list);

    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Unmap(source, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(source);
    IUnknown_Release((IUnknown *)buffer);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    CloseHandle(finished);
    VirtualFree(data, 0, MEM_RELEASE);
    printf("%s\n", dword_uploads ? "GPU-written dword survived a CPU write in its block"
            : "block upload mode completed");
    return 0;
}
