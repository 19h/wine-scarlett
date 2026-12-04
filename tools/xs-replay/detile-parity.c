#include "d3d12_xs_private.h"
#include "../xg_xs/xg_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { if (FAILED(hr = (call))) { \
    fprintf(stderr, "%s failed with %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *copy_fn)(void *, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT,
        const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void *const *);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, ID3D12Fence *, UINT64);
typedef HRESULT (__cdecl *create_comp_fn)(const void *, void **);
typedef ULONG (__cdecl *release_comp_fn)(void *);
typedef HRESULT (__cdecl *layout_fn)(void *, XG_RESOURCE_LAYOUT *);
typedef HRESULT (__cdecl *tile_fn)(void *, void *, UINT32, UINT32, const void *, UINT32, UINT32);

int main(int argc, char **argv)
{
    HMODULE dll = LoadLibraryA("d3d12_xs.dll"), xg = LoadLibraryA("xg_xs.dll");
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_resource *texture;
    void *allocator, *computer;
    ID3D12Fence *fence;
    struct xs_resource *readback;
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
    D3D12_RESOURCE_DESC guest = {0}, host, buffer = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    XG_RESOURCE_LAYOUT layout;
    struct xg_detile_params params;
    BOOL (__cdecl *get_params)(void *, struct xg_detile_params *);
    UINT rows, i, j;
    UINT64 row_size, size;
    BYTE *tiled, *linear, *output;
    BOOL expect_gpu;
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    HRESULT hr;

    if (!dll || !xg || !finished || argc != 4) return 2;
    expect_gpu = atoi(argv[3]) != 0;
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));

    guest.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    guest.Width = 511;
    guest.Height = 257;
    guest.DepthOrArraySize = guest.MipLevels = guest.SampleDesc.Count = 1;
    guest.Format = strtoul(argv[1], NULL, 0);
    guest.Layout = strtoul(argv[2], NULL, 0);
    host = guest;
    host.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    CHECK(((create_comp_fn)GetProcAddress(xg, "XGCreateTextureComputer"))(&guest, &computer));
    CHECK(METHOD(computer, 2, layout_fn)(computer, &layout));
    get_params = (void *)GetProcAddress(xg, "XGWineGetDetileParams");
    printf("computed swizzle %#x, export %p, eligible %d.\n", layout.Plane[0].MipLayout[0].SwizzleMode,
            get_params, get_params ? get_params(computer, &params) : -1);
    tiled = VirtualAlloc(NULL, layout.SizeBytes + 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!tiled) return 3;
    ID3D12Device2_GetCopyableFootprints(device->host_dev, &host, 0, 1, 0, &dst.PlacedFootprint, &rows, &row_size, &size);
    if (!size) return 4;
    linear = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!linear) return 5;
    for (i = 0; i < rows; ++i)
        for (j = 0; j < row_size; ++j)
            linear[i * dst.PlacedFootprint.Footprint.RowPitch + j] = ((i * 13 + j * 7) ^ (j >> 3) ^ (i >> 2)) & 0xff;
    CHECK(METHOD(computer, 8, tile_fn)(computer, tiled, 0, 0, linear, dst.PlacedFootprint.Footprint.RowPitch, 0));
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)tiled, &guest, D3D12_RESOURCE_STATE_COPY_SOURCE,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&texture));
    if (!texture->host_res || !texture->is_tiled) return 6;

    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = size;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(METHOD(device, 27, committed_fn)(device, &heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    src.pResource = (ID3D12Resource *)texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = (ID3D12Resource *)readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    METHOD(list, 16, copy_fn)(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(METHOD(list, 9, close_fn)(list));
    printf("guest size %llu, resource size %llu, VA count %u, dirty %d, queue type %u\n",
            (unsigned long long)layout.SizeBytes, (unsigned long long)texture->size_bytes,
            device->va_count, texture->cpu_dirty, queue->m_Type);
    if (getenv("XS_TEST_DETILE_RETRY")) queue->detile_failed_recording = true;
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE,
            GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
    if (WaitForSingleObject(finished, 15000) != WAIT_OBJECT_0) return 7;
    CHECK(ID3D12Resource_Map(readback->host_res, 0, NULL, (void **)&output));
    for (i = 0; i < rows; ++i)
    {
        j = i * dst.PlacedFootprint.Footprint.RowPitch;
        if (memcmp(linear + j, output + j, row_size))
        {
            fprintf(stderr, "Readback row %u differs, scratch %p, uploaded %u, subresources %u, dirty %d.\n",
                    i, queue->detile_scratch, texture->uploaded_subres_count,
                    texture->xg_sub_count, texture->cpu_dirty);
            return 8;
        }
    }
    CHECK(METHOD(texture->xg_comp, 2, layout_fn)(texture->xg_comp, &layout));
    printf("resource swizzle %#x, eligible %d, dev pso %p, scratch %p.\n", layout.Plane[0].MipLayout[0].SwizzleMode,
            get_params ? get_params(texture->xg_comp, &params) : -1, device->detile_pso, queue->detile_scratch);
    printf("format %u layout %#x, %llu matching bytes, detiled by %s\n", guest.Format, guest.Layout,
            (unsigned long long)rows * row_size, queue->detile_scratch ? "GPU" : "CPU");
    hr = !!queue->detile_scratch == expect_gpu ? 0 : 9;
    ID3D12Resource_Unmap(readback->host_res, 0, NULL);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)readback);
    IUnknown_Release((IUnknown *)texture);
    METHOD(computer, 1, release_comp_fn)(computer);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(linear, 0, MEM_RELEASE);
    VirtualFree(tiled, 0, MEM_RELEASE);
    CloseHandle(finished);
    return hr;
}
