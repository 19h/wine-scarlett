/* Exercise inline native SRVs through the XS root table path. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);

enum { PAGE = 4096, WIDTH = 16 * PAGE, SLOTS = 128, PASSES = 16000, RECORD = 16 };

static void write_srv(struct xs_desc_heap *heap, UINT32 slot, UINT64 va, UINT32 size)
{
    UINT32 view[] = {(UINT32)va, va >> 32, size, 0x31014204};

    memcpy(heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc, view, sizeof(view));
}

int main(int argc, char **argv)
{
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    const bool benchmark = argc == 2 && !strcmp(argv[1], "--timing");
    const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SLOTS, 0, 0, 0};
    const D3D12_ROOT_PARAMETER param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            .DescriptorTable = {1, &range}};
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {1, &param};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WIDTH,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device;
    struct xs_desc_heap *heap;
    struct xs_resource *first, *second;
    struct xs_cmd_list *list;
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    LARGE_INTEGER before, after, frequency;
    void *allocator, *root;
    ID3DBlob *blob;
    BYTE *data;
    DWORD old_protection;
    UINT64 va;
    UINT32 generation;
    unsigned int i;
    serialize_fn serialize;
    set_table_fn set_table;

    EXPECT((argc == 1 || benchmark) && dll && QueryPerformanceFrequency(&frequency));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    EXPECT(!device->sparse);
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT((serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature")));
    CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            GUID_EXPORT(IID_ID3D12RootSignature), &root));
    ID3D10Blob_Release(blob);
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    set_table = METHOD(list, 35, set_table_fn);
    table.ptr = (UINT_PTR)heap->shadow_cpu;

    EXPECT((data = VirtualAlloc(NULL, WIDTH + PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    va = (UINT_PTR)data;
    CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    for (i = 0; i < SLOTS; ++i) write_srv(heap, i, va + 64 * i, RECORD);
    set_table(list, 0, table);
    for (i = 0; i < SLOTS; ++i)
        if (heap->entries[i].staged_host_va != first->host_va + 64 * i || heap->entries[i].staged_host_sz != RECORD)
        {
            fprintf(stderr, "slot %u of %u requested has VA %#llx, size %u, expected VA %#llx, size %u\n",
                    i, list->dbg_cmp_tbl_sync[0], (unsigned long long)heap->entries[i].staged_host_va,
                    heap->entries[i].staged_host_sz, (unsigned long long)(first->host_va + 64 * i), RECORD);
            return 2;
        }

    if (benchmark)
    {
        QueryPerformanceCounter(&before);
        for (i = 0; i < PASSES; ++i) set_table(list, 0, table);
        QueryPerformanceCounter(&after);
        printf("%u table binds of %u native SRVs, %.3f ms total\n", PASSES, SLOTS,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
    }
    else
    {
        generation = heap->entries[0].native_buffer_va_generation;
        EXPECT(generation && heap->entries[SLOTS - 1].native_buffer_va_generation == generation);
        CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
        EXPECT(second->host_va && second->host_va != first->host_va);
        set_table(list, 0, table);
        EXPECT(heap->entries[0].staged_host_va == second->host_va
                && heap->entries[0].native_buffer_va_generation != generation);
        IUnknown_Release((IUnknown *)second);
        set_table(list, 0, table);
        EXPECT(heap->entries[0].staged_host_va == first->host_va && heap->entries[0].native_buffer_va_generation);

        write_srv(heap, 0, va + WIDTH - RECORD, 2 * RECORD);
        set_table(list, 0, table);
        EXPECT(!heap->entries[0].native_buffer_va_generation && heap->entries[0].staged_host_sz == 2 * RECORD);
        EXPECT(heap->entries[0].staged_host_va - device->transient_gpu_va < device->transient_size);
        EXPECT(VirtualProtect(data + WIDTH, PAGE, PAGE_NOACCESS, &old_protection));
        set_table(list, 0, table);
        EXPECT(!heap->entries[0].native_buffer_va_generation && heap->entries[0].staged_host_sz == RECORD);
        EXPECT(heap->entries[0].staged_host_va == first->host_va + WIDTH - RECORD);
        EXPECT(VirtualProtect(data + WIDTH, PAGE, old_protection, &old_protection));
        set_table(list, 0, table);
        EXPECT(!heap->entries[0].native_buffer_va_generation && heap->entries[0].staged_host_sz == 2 * RECORD);
        printf("Native SRVs followed resource replacement and readable-tail changes\n");
    }

    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)root);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)first);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(data, 0, MEM_RELEASE);
    return 0;
}
