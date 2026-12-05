/* Exercise sparse R16 view eligibility through the XS descriptor API. */
#include "d3d12_xs_private.h"

#include <stdio.h>
#include <stdlib.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);

enum { PAGE = 65536, REGION = 16 * 1024 * 1024, LARGE = 9 * 1024 * 1024, MAX_RESOURCES = 4096,
        SLOTS = 128, PASSES = 8192, VIEW_BYTES = 64 };

static bool publish(struct xs_desc_heap *heap, UINT32 slot, UINT64 va)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {(UINT_PTR)heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC view = {.Format = DXGI_FORMAT_R16_UINT,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .ResourceLocation = va,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Buffer.NumElements = VIEW_BYTES / 2};

    METHOD(heap->dev, 46, srv_fn)(heap->dev, NULL, &view, handle);
    return heap->entries[slot].res && !!heap->entries[slot].res->sparse;
}

int main(int argc, char **argv)
{
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    const unsigned int num_resources = argc == 2 ? atoi(argv[1]) : 0;
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 64,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    LARGE_INTEGER before, after, frequency;
    struct xs_resource *unrelated[MAX_RESOURCES], *overlap;
    struct xs_device *device;
    struct xs_desc_heap *heap;
    ULONG_PTR count = 2, frames[2];
    BYTE *data, *storage;
    UINT64 va;
    UINT32 i;

    EXPECT(dll && num_resources <= MAX_RESOURCES && QueryPerformanceFrequency(&frequency));
    EXPECT((storage = VirtualAlloc(NULL, 3 * REGION, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    va = (((UINT_PTR)storage + REGION - 1) & ~((UINT64)REGION - 1)) + REGION;
    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 2);
    EXPECT(MapUserPhysicalPages((void *)(UINT_PTR)(va - PAGE), 2, frames));
    data = VirtualAlloc(NULL, MAX_RESOURCES * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(data);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    EXPECT(device->sparse);
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    for (i = 0; i < num_resources; ++i)
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)data + i * 4096, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&unrelated[i]));
    for (i = 0; i < SLOTS; ++i) EXPECT(publish(heap, i, va + VIEW_BYTES * i));
    QueryPerformanceCounter(&before);
    for (i = 0; i < PASSES; ++i)
        EXPECT(publish(heap, i % SLOTS, va + VIEW_BYTES * ((i + 1) % SLOTS)));
    QueryPerformanceCounter(&after);
    printf("%u R16 SRV publications, %u unrelated registered buffers, %.3f ms total\n", PASSES, num_resources,
            1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);

    CHECK(METHOD(device, 44, placed_fn)(device, va + 32, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&overlap));
    EXPECT(overlap->host_res && !overlap->sparse);
    EXPECT(!publish(heap, 0, va) && heap->entries[0].res);
    EXPECT(publish(heap, 1, va + 96));
    device->va_range_incomplete = true;
    EXPECT(!publish(heap, 0, va) && publish(heap, 1, va + 96));
    device->va_range_incomplete = false;
    IUnknown_Release((IUnknown *)overlap);
    EXPECT(publish(heap, 0, va));

    desc.Width = 32;
    CHECK(METHOD(device, 44, placed_fn)(device, va - 16, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&overlap));
    EXPECT(overlap->host_res && !overlap->sparse && !publish(heap, 0, va) && heap->entries[0].res);
    IUnknown_Release((IUnknown *)overlap);

    desc.Width = LARGE + 32;
    CHECK(METHOD(device, 44, placed_fn)(device, va - LARGE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&overlap));
    EXPECT(overlap->host_res && !overlap->sparse && !publish(heap, 0, va) && heap->entries[0].res);
    EXPECT(publish(heap, 1, va + 32));
    IUnknown_Release((IUnknown *)overlap);
    EXPECT(publish(heap, 0, va));
    puts("Overlap, edge contact, cross-bucket placement, removal and incomplete indexes preserved view selection.");

    IUnknown_Release((IUnknown *)heap);
    for (i = 0; i < num_resources; ++i) IUnknown_Release((IUnknown *)unrelated[i]);
    IUnknown_Release((IUnknown *)device);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE) && VirtualFree(storage, 0, MEM_RELEASE));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    return 0;
}
