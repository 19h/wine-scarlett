/* Exercise GPU-written Scarlett constants through root and table CBVs. */
#include "d3d12_xs_private.h"
#include "d3dcompiler.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef HRESULT (WINAPI *compute_fn)(void *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *set_cbv_fn)(void *, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
typedef void (WINAPI *create_cbv_fn)(void *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_desc_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);
typedef void (WINAPI *set_pso_fn)(void *, void *);
typedef void (WINAPI *dispatch_fn)(void *, UINT, UINT, UINT);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *signature_fn)(void *, const D3D12_COMMAND_SIGNATURE_DESC *, void *, REFIID, void **);
typedef void (WINAPI *indirect_fn)(void *, void *, UINT, void *, UINT64, void *, UINT64);
typedef HRESULT (WINAPI *present_fn)(void *, UINT, const void *, const void *);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);

enum { PAGE = 65536, WIDTH = PAGE, PREFIX = 512, ROOT_OFFSET = 64, TABLE_OFFSET = 128, SLOTS = 12, BINDS = 16000 };

static const char code[] =
        "cbuffer A : register(b0) { uint a; };\n"
        "cbuffer B : register(b1) { uint b; };\n"
        "cbuffer C : register(b2) { uint c; };\n"
        "RWByteAddressBuffer dst : register(u0);\n"
        "[numthreads(1,1,1)] void main() { dst.Store(0,a); dst.Store(4,b); dst.Store(8,c); }\n";

static const char host_table_code[] =
        "cbuffer B : register(b1) { uint b; };\n"
        "RWByteAddressBuffer dst : register(u0);\n"
        "[numthreads(1,1,1)] void main() { dst.Store(12,b); }\n";

static void write_cbv(struct xs_desc_heap *heap, unsigned int slot, UINT64 va)
{
    UINT32 view[] = {(UINT32)va, ((va >> 32) & 0xffffu) | (16u << 16), 1, 0x2403c};

    memcpy(heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc, view, sizeof(view));
}

static void transition(ID3D12GraphicsCommandList6 *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, 0, before, after}};

    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &barrier);
}

enum { RECORDS_PER_THREAD = 16384, RECORDING_THREADS = 2 };

struct dispatch_recording
{
    struct xs_cmd_list *list;
    HANDLE ready, start;
    DWORD_PTR affinity;
    LONGLONG ticks;
};

static DWORD WINAPI record_dispatches(void *arg)
{
    struct dispatch_recording *rec = arg;
    dispatch_fn dispatch = METHOD(rec->list, 14, dispatch_fn);
    LARGE_INTEGER before, after;
    UINT i;

    if (rec->affinity && !SetThreadAffinityMask(GetCurrentThread(), rec->affinity)) return 1;
    dispatch(rec->list, 0, 1, 1);
    SetEvent(rec->ready);
    if (WaitForSingleObject(rec->start, 5000) != WAIT_OBJECT_0) return 1;
    QueryPerformanceCounter(&before);
    for (i = 0; i < RECORDS_PER_THREAD; ++i) dispatch(rec->list, 0, 1, 1);
    QueryPerformanceCounter(&after);
    rec->ticks = after.QuadPart - before.QuadPart;
    return 0;
}

static int time_shared_recording(HMODULE dll, struct xs_device *device, struct xs_root_sig *root,
        struct xs_desc_heap *heap, D3D12_GPU_DESCRIPTOR_HANDLE table, ID3D12PipelineState *pso, D3D12_GPU_VIRTUAL_ADDRESS uav)
{
    struct dispatch_recording rec[RECORDING_THREADS];
    struct xs_cmd_list *lists[RECORDING_THREADS];
    void *allocators[RECORDING_THREADS];
    HANDLE threads[RECORDING_THREADS], ready[RECORDING_THREADS], start;
    DWORD_PTR cores, system_cores;
    LARGE_INTEGER frequency;
    LONGLONG ticks = 0;
    UINT i;

    EXPECT((start = CreateEventW(NULL, TRUE, FALSE, NULL)));
    EXPECT(QueryPerformanceFrequency(&frequency));
    EXPECT(GetProcessAffinityMask(GetCurrentProcess(), &cores, &system_cores));
    for (i = 0; i < RECORDING_THREADS; ++i)
    {
        ID3D12GraphicsCommandList6 *host;
        DWORD_PTR core = cores & -cores;

        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocators[i]));
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocators[i], NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&lists[i]));
        host = lists[i]->host_cl;
        METHOD(lists[i], 32, set_heaps_fn)(lists[i], 1, (void *const *)&heap);
        METHOD(lists[i], 33, set_root_fn)(lists[i], root);
        METHOD(lists[i], 35, set_table_fn)(lists[i], 1, table);
        ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(host, 2, uav);
        METHOD(lists[i], 25, set_pso_fn)(lists[i], pso);
        EXPECT((ready[i] = CreateEventW(NULL, TRUE, FALSE, NULL)));
        rec[i] = (struct dispatch_recording){lists[i], ready[i], start, core};
        cores &= ~core;
        EXPECT((threads[i] = CreateThread(NULL, 0, record_dispatches, &rec[i], 0, NULL)));
    }
    EXPECT(WaitForMultipleObjects(RECORDING_THREADS, ready, TRUE, 5000) == WAIT_OBJECT_0);
    SetEvent(start);
    EXPECT(WaitForMultipleObjects(RECORDING_THREADS, threads, TRUE, 5000) == WAIT_OBJECT_0);
    for (i = 0; i < RECORDING_THREADS; ++i)
    {
        DWORD status;

        EXPECT(GetExitCodeThread(threads[i], &status) && !status);
        ticks = max(ticks, rec[i].ticks);
        CHECK(METHOD(lists[i], 9, close_fn)(lists[i]));
        IUnknown_Release((IUnknown *)lists[i]);
        IUnknown_Release((IUnknown *)allocators[i]);
        CloseHandle(ready[i]);
        CloseHandle(threads[i]);
    }
    CloseHandle(start);
    printf("%u threads, %u XS dispatch recordings each, %.3f ms total\n", RECORDING_THREADS, RECORDS_PER_THREAD,
            1000.0 * ticks / frequency.QuadPart);
    return 0;
}

int main(int argc, char **argv)
{
    const bool timing = argc == 2 && !strcmp(argv[1], "--timing");
    const bool legacy = argc == 2 && !strcmp(argv[1], "--legacy");
    const bool dispatch_timing = argc == 3 && !strcmp(argv[1], "--dispatch-timing");
    const bool indirect_timing = argc == 3 && !strcmp(argv[1], "--indirect-timing");
    const bool late_paged = argc == 3 && !strcmp(argv[1], "--late-paged-api");
    const bool late_identity_copy = argc == 2 && !strcmp(argv[1], "--late-identity-copy-api");
    const bool late_copy = late_identity_copy || (argc == 2 && !strcmp(argv[1], "--late-copy-api"));
    const bool late_identity = late_identity_copy || (argc == 2 && !strcmp(argv[1], "--late-identity-api"));
    const bool late_api = late_paged || late_identity || late_copy || (argc == 2 && !strcmp(argv[1], "--late-api"));
    const bool paged = late_paged || indirect_timing || dispatch_timing || (argc == 3 && !strcmp(argv[1], "--paged-fssm"));
    const bool fssm = paged || (argc == 3 && !strcmp(argv[1], "--fssm"));
    const UINT32 base = paged ? XS_DESC_RING_BASE + (1u << XS_DESC_PAGE_SHIFT) - 1 : 0;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll"), compiler = LoadLibraryA("d3dcompiler_47.dll");
    const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, SLOTS, 1, 0, 0};
    const D3D12_ROOT_PARAMETER params[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {0, 0}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, .Descriptor = {0, 0}},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {ARRAYSIZE(params), params};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            paged || late_identity ? XS_DESC_HEAP_HOST_MAX + 1u : SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WIDTH,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {0};
    ID3D12Resource *upload, *readback, *result;
    struct xs_resource *indirect_args = NULL, *xs_result = NULL;
    ID3D12PipelineState *pso;
    ID3D12PipelineState *host_table_pso = NULL;
    ID3D12Fence *fence;
    struct xs_root_sig *root;
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list, *warmup;
    struct xs_desc_heap *heap;
    struct xs_desc_entry *entries;
    struct xs_resource *placed, *replacement;
    ID3D12GraphicsCommandList6 *host;
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    LARGE_INTEGER before, after, frequency;
    void *allocator, *warmup_allocator;
    ID3DBlob *blob, *shader;
    HANDLE finished;
    BYTE *guest, *data;
    ULONG_PTR count = 2, frames[2];
    UINT32 *values;
    UINT64 va;
    UINT32 generation;
    unsigned int i;
    serialize_fn serialize;
    pD3DCompile compile;
    set_table_fn set_table;

    EXPECT((argc == 1 || timing || legacy || fssm || late_api) && dll && ((fssm && !paged) || compiler));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT(!(paged || late_identity) || heap->ring_pt);
    entries = heap->entries + base;
    EXPECT((serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature")));
    CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            GUID_EXPORT(IID_ID3D12RootSignature), (void **)&root));
    ID3D10Blob_Release(blob);
    if (device->sparse)
    {
        EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 2);
        EXPECT((guest = VirtualAlloc(NULL, count * PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
        EXPECT(MapUserPhysicalPages(guest, count, frames));
        data = guest + PREFIX;
        memset(data, 0, WIDTH);
    }
    else
    {
        EXPECT((guest = VirtualAlloc(NULL, WIDTH + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
        data = guest;
    }
    va = (UINT_PTR)data;
    CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed));
    EXPECT(placed->host_va && !placed->mapped_upload_ptr && (device->sparse ? !!placed->sparse : !!placed->uav_buf_shadow));
    host = list->host_cl;
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    set_table = METHOD(list, 35, set_table_fn);
    table.ptr = (UINT_PTR)(heap->shadow_cpu + (SIZE_T)base * heap->xbox_inc);

    if (timing)
    {
        for (i = 0; i < SLOTS; ++i) write_cbv(heap, i, va + 256 * i);
        set_table(list, 1, table);
        EXPECT(list->dbg_cmp_tbl_sync[1] >= SLOTS);
        for (i = 0; i < SLOTS; ++i) EXPECT(heap->entries[i].staged_host_va == placed->host_va + 256 * i);
        EXPECT(QueryPerformanceFrequency(&frequency));
        QueryPerformanceCounter(&before);
        for (i = 0; i < BINDS; ++i) set_table(list, 1, table);
        QueryPerformanceCounter(&after);
        printf("%u table binds of %u CBVs, %.3f ms total\n", BINDS, SLOTS,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
    }
    else
    {
        EXPECT((finished = CreateEventW(NULL, FALSE, FALSE, NULL)));
        CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
        CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
        if (fssm)
        {
            FILE *file;
            void *bytecode;
            long size;

            EXPECT((file = fopen(argv[2], "rb")) && !fseek(file, 0, SEEK_END));
            EXPECT((size = ftell(file)) > 0 && !fseek(file, 0, SEEK_SET) && (bytecode = malloc(size)));
            EXPECT(fread(bytecode, 1, size, file) == size);
            fclose(file);
            pso_desc.pRootSignature = (ID3D12RootSignature *)root;
            pso_desc.CS = (D3D12_SHADER_BYTECODE){bytecode, size};
            CHECK(METHOD(device, 11, compute_fn)(device, &pso_desc, GUID_EXPORT(IID_ID3D12PipelineState), (void **)&pso));
            free(bytecode);
        }
        else
        {
            EXPECT((compile = (pD3DCompile)GetProcAddress(compiler, "D3DCompile")));
            CHECK(compile(code, sizeof(code) - 1, NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
            pso_desc.pRootSignature = root->host_rs;
            pso_desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(shader), ID3D10Blob_GetBufferSize(shader)};
            CHECK(ID3D12Device2_CreateComputePipelineState(device->host_dev, &pso_desc,
                    GUID_EXPORT(IID_ID3D12PipelineState), (void **)&pso));
            ID3D10Blob_Release(shader);
        }
        if (paged)
        {
            EXPECT((compile = (pD3DCompile)GetProcAddress(compiler, "D3DCompile")));
            CHECK(compile(host_table_code, sizeof(host_table_code) - 1, NULL, NULL, NULL, "main", "cs_5_0",
                    0, 0, &shader, NULL));
            pso_desc.pRootSignature = root->host_rs;
            pso_desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(shader), ID3D10Blob_GetBufferSize(shader)};
            CHECK(ID3D12Device2_CreateComputePipelineState(device->host_dev, &pso_desc,
                    GUID_EXPORT(IID_ID3D12PipelineState), (void **)&host_table_pso));
            ID3D10Blob_Release(shader);
        }

        desc.Width = 3 * sizeof(*values);
        CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &up, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&upload));
        CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&values));
        values[0] = 0x10203040;
        values[1] = 0x50607080;
        values[2] = 0x778899aa;
        ID3D12Resource_Unmap(upload, 0, NULL);
        desc.Width = (paged ? 4 : 3) * sizeof(*values);
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (indirect_timing)
        {
            CHECK(METHOD(device, 27, committed_fn)(device, &gpu, 0, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&xs_result));
            result = xs_result->host_res;
        }
        else CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &gpu, 0, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
        desc.Flags = 0;
        CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
        CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&values));

        transition(host, placed->host_res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList6_CopyBufferRegion(host, placed->host_res, ROOT_OFFSET, upload, 0, sizeof(*values));
        ID3D12GraphicsCommandList6_CopyBufferRegion(host, placed->host_res, TABLE_OFFSET,
                upload, sizeof(*values), sizeof(*values));
        if (late_api) ID3D12GraphicsCommandList6_CopyBufferRegion(host, placed->host_res, TABLE_OFFSET + 64,
                upload, 2 * sizeof(*values), sizeof(*values));
        transition(host, placed->host_res, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        if (fssm) METHOD(list, 25, set_pso_fn)(list, pso);
        else ID3D12GraphicsCommandList6_SetPipelineState(host, pso);
        METHOD(list, 41, set_cbv_fn)(list, 0, va + ROOT_OFFSET);
        if (paged)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE second = {table.ptr + heap->xbox_inc};
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {va + TABLE_OFFSET, 256};

            /* Map the second guest page first so base + 1 cannot be treated
             * as a contiguous host descriptor after crossing the boundary. */
            METHOD(device, 17, create_cbv_fn)(device, &cbv, second);
            set_table(list, 1, (D3D12_GPU_DESCRIPTOR_HANDLE){second.ptr});
        }
        write_cbv(heap, base, va + TABLE_OFFSET);
        /* The guest value fits, but the host CBV's padded size crosses the resource end. */
        *(UINT32 *)(data + WIDTH - ROOT_OFFSET) = 0x90a0b0c0;
        write_cbv(heap, base + 1, va + WIDTH - ROOT_OFFSET);
        /* Warm an identical mixed table on another list. The submitted list
         * still needs its own reference to the live CBV's staging slot. */
        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &warmup_allocator));
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, warmup_allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&warmup));
        METHOD(warmup, 32, set_heaps_fn)(warmup, 1, (void *const *)&heap);
        METHOD(warmup, 33, set_root_fn)(warmup, root);
        set_table(warmup, 1, table);
        CHECK(METHOD(warmup, 9, close_fn)(warmup));
        IUnknown_Release((IUnknown *)warmup);
        IUnknown_Release((IUnknown *)warmup_allocator);
        set_table(list, 1, table);
        EXPECT(!paged || entries[0].staged_host_idx + 1 != entries[1].staged_host_idx);
        if (legacy)
        {
            EXPECT(list->cmp_root_val[0] != placed->host_va + ROOT_OFFSET);
            EXPECT(entries[0].staged_host_va != placed->host_va + TABLE_OFFSET);
        }
        else
        {
            EXPECT(device->host_uniform_buffer_limits.offset_alignment <= ROOT_OFFSET);
            EXPECT(list->cmp_root_val[0] == placed->host_va + ROOT_OFFSET);
            EXPECT(entries[0].staged_host_va == placed->host_va + TABLE_OFFSET);
            EXPECT(entries[0].native_buffer_va_generation && !entries[1].native_buffer_va_generation);
        }
        EXPECT(entries[1].staged_host_va != placed->host_va + WIDTH - ROOT_OFFSET);

        if (indirect_timing) METHOD(list, 45, set_cbv_fn)(list, 2, xs_result->xbox_va);
        else ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(host, 2, ID3D12Resource_GetGPUVirtualAddress(result));
        if (dispatch_timing)
        {
            enum { DISPATCHES = 16384 };
            dispatch_fn dispatch = METHOD(list, 14, dispatch_fn);

            /* Record through the normal XS and host paths, without adding
             * shader writes that would affect the fenced parity check. */
            dispatch(list, 0, 1, 1);
            EXPECT(QueryPerformanceFrequency(&frequency));
            QueryPerformanceCounter(&before);
            for (i = 0; i < DISPATCHES; ++i) dispatch(list, 0, 1, 1);
            QueryPerformanceCounter(&after);
            printf("%u XS compute dispatch recordings, %.3f ms total\n", DISPATCHES,
                    1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
        }
        if (!fssm) ID3D12GraphicsCommandList6_Dispatch(host, 1, 1, 1);
        else if (!indirect_timing) METHOD(list, 14, dispatch_fn)(list, 1, 1, 1);
        if (host_table_pso)
        {
            const GUID signature_iid = {0xc36a797c, 0xec80, 0x4f0a, {0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1}};
            const D3D12_INDIRECT_ARGUMENT_DESC arg = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
            const D3D12_COMMAND_SIGNATURE_DESC sig = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &arg};
            D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = {result}};

            /* Switch the pipeline twice without rebinding the descriptor table. */
            ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
            ID3D12GraphicsCommandList6_SetPipelineState(host, host_table_pso);
            ID3D12GraphicsCommandList6_Dispatch(host, 1, 1, 1);
            ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
            METHOD(list, 25, set_pso_fn)(list, pso);
            if (indirect_timing)
            {
                D3D12_RESOURCE_DESC arg_desc = desc;
                D3D12_DISPATCH_ARGUMENTS *args;
                struct xs_cmd_sig *signature;

                arg_desc.Width = 2 * sizeof(*args);
                CHECK(METHOD(device, 27, committed_fn)(device, &up, 0, &arg_desc,
                        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&indirect_args));
                CHECK(ID3D12Resource_Map(indirect_args->host_res, 0, NULL, (void **)&args));
                args[0] = (D3D12_DISPATCH_ARGUMENTS){0, 1, 1};
                args[1] = (D3D12_DISPATCH_ARGUMENTS){1, 1, 1};
                ID3D12Resource_Unmap(indirect_args->host_res, 0, NULL);
                device->in_3d_world = 2;
                CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
                if (time_shared_recording(dll, device, root, heap, table, pso, xs_result->host_va)) return 2;
                CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
                CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
                CHECK(METHOD(device, 41, signature_fn)(device, &sig, NULL, &signature_iid, (void **)&signature));
                METHOD(list, 61, indirect_fn)(list, signature, 1, indirect_args, sizeof(D3D12_DISPATCH_ARGUMENTS), NULL, 0);
                EXPECT(!IUnknown_Release((IUnknown *)signature));
            }
            else METHOD(list, 14, dispatch_fn)(list, 1, 1, 1);
        }
        transition(host, result, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList6_CopyBufferRegion(host, readback, 0, result, 0, desc.Width);
        CHECK(METHOD(list, 9, close_fn)(list));
        if (late_api)
        {
            D3D12_CONSTANT_BUFFER_VIEW_DESC late = {va + TABLE_OFFSET + 64, 16};
            D3D12_CPU_DESCRIPTOR_HANDLE dst = {table.ptr};

            if (late_copy)
            {
                UINT32 standalone[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)] = {0};
                D3D12_CPU_DESCRIPTOR_HANDLE source = {(UINT_PTR)standalone};
                D3D12_CPU_DESCRIPTOR_HANDLE intermediate = {dst.ptr + 2 * heap->xbox_inc};
                copy_desc_fn copy = METHOD(device, 24, copy_desc_fn);

                METHOD(device, 17, create_cbv_fn)(device, &late, source);
                copy(device, 1, intermediate, source, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                copy(device, 1, dst, intermediate, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                late.BufferLocation = va + TABLE_OFFSET;
                METHOD(device, 17, create_cbv_fn)(device, &late, intermediate);
                EXPECT(!memcmp((const void *)dst.ptr, standalone, sizeof(standalone)));
                EXPECT(memcmp((const void *)intermediate.ptr, standalone, sizeof(standalone)));
            }
            else METHOD(device, 17, create_cbv_fn)(device, &late, dst);
        }
        *(UINT32 *)(data + WIDTH - ROOT_OFFSET) = 0xa1b2c3d4;
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
        EXPECT(WaitForSingleObject(finished, 5000) == WAIT_OBJECT_0);
        printf("root, table, crossing tail: %08x %08x %08x\n", values[0], values[1], values[2]);
        EXPECT(values[0] == (legacy ? 0 : 0x10203040) && values[1] == (legacy ? 0 : late_api ? 0x778899aa : 0x50607080));
        EXPECT(values[2] == 0xa1b2c3d4);
        if (paged)
        {
            EXPECT(values[3] == (late_api ? 0x778899aa : 0x50607080));
            printf("host table after translated dispatch: %08x\n", values[3]);
        }
        EXPECT(!*(UINT32 *)(data + ROOT_OFFSET) && !*(UINT32 *)(data + TABLE_OFFSET));
        if (late_api) write_cbv(heap, base, va + TABLE_OFFSET);

        if (!legacy)
        {
            IUnknown_Release((IUnknown *)list);
            CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                    GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
            METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
            METHOD(list, 33, set_root_fn)(list, root);
            generation = entries[0].native_buffer_va_generation;
            desc.Width = WIDTH;
            CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&replacement));
            set_table(list, 1, table);
            EXPECT(replacement->host_va != placed->host_va && entries[0].res == replacement);
            EXPECT(entries[0].staged_host_va == replacement->host_va + TABLE_OFFSET);
            EXPECT(entries[0].native_buffer_va_generation != generation);
            IUnknown_Release((IUnknown *)replacement);
            set_table(list, 1, table);
            EXPECT(entries[0].res == placed && entries[0].staged_host_va == placed->host_va + TABLE_OFFSET);
            puts("native table followed replacement at the same guest VA");
        }

        ID3D12Resource_Unmap(readback, 0, NULL);
        ID3D12Resource_Release(readback);
        if (xs_result) IUnknown_Release((IUnknown *)xs_result);
        else ID3D12Resource_Release(result);
        ID3D12Resource_Release(upload);
        if (indirect_args) IUnknown_Release((IUnknown *)indirect_args);
        IUnknown_Release((IUnknown *)pso);
        if (host_table_pso) ID3D12PipelineState_Release(host_table_pso);
        IUnknown_Release((IUnknown *)fence);
        IUnknown_Release((IUnknown *)queue);
        CloseHandle(finished);
    }

    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)root);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)placed);
    if (device->sparse)
    {
        EXPECT(MapUserPhysicalPages(guest, count, NULL));
        EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 2);
    }
    IUnknown_Release((IUnknown *)device);
    VirtualFree(guest, 0, MEM_RELEASE);
    return 0;
}
