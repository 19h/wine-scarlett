/* Execute the archived clear program with late table updates and fenced readbacks. */
#include "d3d12_xs_private.h"
#include <stdio.h>

#define METHOD(p, i, t) ((t)(*(void ***)(p))[i])
#define GUID(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "line %u, %s: %#lx\n", __LINE__, #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %u: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef HRESULT (WINAPI *compute_fn)(void *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef void (WINAPI *uav_fn)(void *, void *, void *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *set_pso_fn)(void *, void *);
typedef void (WINAPI *dispatch_fn)(void *, UINT, UINT, UINT);

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_descriptor(struct xs_desc_heap *heap, UINT slot)
{
    return (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc};
}

static void transition(ID3D12GraphicsCommandList6 *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, 0, before, after}};

    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &barrier);
}

typedef void (WINAPI *set_constants_fn)(void *, UINT, UINT, const void *, UINT);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef UINT (WINAPI *barrier_fn)(void *, UINT, const D3D12_RESOURCE_BARRIER *);

struct job
{
    UINT run, groups, first, count;
};

static void *load_blob(const char *path, SIZE_T *size)
{
    FILE *file;
    void *data;
    long length;

    if (!(file = fopen(path, "rb"))) return NULL;
    if (fseek(file, 0, SEEK_END) || (length = ftell(file)) <= 0 || fseek(file, 0, SEEK_SET)
            || !(data = malloc(length)))
    {
        fclose(file);
        return NULL;
    }
    if (fread(data, 1, length, file) != length)
    {
        free(data);
        data = NULL;
    }
    fclose(file);
    *size = length;
    return data;
}

int main(int argc, char **argv)
{
    enum { MAX_JOBS = 1024, SIZE = 1024 * 1024, PASSES = 36, WARMUP = 3 };
    const bool late = argc == 5 && !strcmp(argv[4], "late");
    const UINT slot = XS_DESC_RING_BASE + 255;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            XS_DESC_HEAP_HOST_MAX + 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_UNORDERED_ACCESS_VIEW_DESC view = {.ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
            .Format = DXGI_FORMAT_R16G16B16A16_UINT, .Buffer.NumElements = SIZE / 8};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = SIZE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    struct xs_device *device;
    struct xs_desc_heap *heap;
    struct xs_resource *arena, *other = NULL;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_root_sig *root;
    ID3D12Resource *readback, *seed = NULL;
    ID3D12Fence *fence;
    struct xs_pso *pso = NULL;
    D3D12_COMPUTE_PIPELINE_STATE_DESC ps = {0};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
    struct job jobs[MAX_JOBS];
    unsigned int job_count = 0, i, start, end, pass, event, y, z, table;
    LARGE_INTEGER before, after, frequency;
    UINT64 ticks = 0;
    SIZE_T length;
    void *allocator, *blob, *bytes;
    BYTE *guest, *expected;
    HANDLE finish;
    FILE *schedule;

    EXPECT((argc == 4 || late) && dll && (finish = CreateEventW(NULL, FALSE, FALSE, NULL)));
    EXPECT((schedule = fopen(argv[3], "r")));
    while (job_count < MAX_JOBS)
    {
        struct job *job = &jobs[job_count];

        if (fscanf(schedule, "%u %u %u %u %u %u %u %u", &event, &job->run, &job->groups,
                &y, &z, &job->first, &job->count, &table) != 8) break;
        EXPECT(y == 1 && z == 1 && job->count && job->count <= job->groups * 64
                && job->first * 2 + job->count <= SIZE / 8);
        ++job_count;
    }
    EXPECT(feof(schedule) && job_count);
    fclose(schedule);

    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID(IID_ID3D12GraphicsCommandList), (void **)&list));
    EXPECT((guest = VirtualAlloc(NULL, SIZE * (1 + late), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    EXPECT((expected = malloc(SIZE * (1 + late))));
    memset(guest, 0x7d, SIZE * (1 + late));
    memset(expected, 0x7d, SIZE * (1 + late));
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID(IID_ID3D12Resource), (void **)&arena));
    if (late)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest + SIZE, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID(IID_ID3D12Resource), (void **)&other));
        desc.Flags = 0;
        CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &upload, 0, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, GUID(IID_ID3D12Resource), (void **)&seed));
        CHECK(ID3D12Resource_Map(seed, 0, NULL, &bytes));
        memset(bytes, 0x7d, SIZE);
        ID3D12Resource_Unmap(seed, 0, NULL);
    }
    desc.Flags = 0;
    desc.Width = SIZE * (1 + late);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID(IID_ID3D12Resource), (void **)&readback));
    transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, arena->host_res, 0, SIZE);
    transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finish));
    EXPECT(WaitForSingleObject(finish, 10000) == WAIT_OBJECT_0);
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));

    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT((blob = load_blob(argv[2], &length)));
    CHECK(METHOD(device, 16, root_fn)(device, 0, blob, length, GUID(IID_ID3D12RootSignature), (void **)&root));
    free(blob);
    EXPECT((blob = load_blob(argv[1], &length)));
    ps.pRootSignature = (ID3D12RootSignature *)root;
    ps.CS = (D3D12_SHADER_BYTECODE){blob, length};
    CHECK(METHOD(device, 11, compute_fn)(device, &ps, GUID(IID_ID3D12PipelineState), (void **)&pso));
    free(blob);
    METHOD(device, 19, uav_fn)(device, arena, NULL, &view, cpu_descriptor(heap, slot));
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){cpu_descriptor(heap, slot).ptr});
    METHOD(list, 25, set_pso_fn)(list, pso);
    if (late)
    {
        transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(list->host_cl, other->host_res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, arena->host_res, 0, seed, 0, SIZE);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, other->host_res, 0, seed, 0, SIZE);
        transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(list->host_cl, other->host_res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    else
        transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    METHOD(list, 14, dispatch_fn)(list, 0, 1, 1);
    if (device->compute_batch_enabled)
    {
        for (i = 0; i < 250 && !ReadPointerAcquire((void *const volatile *)&pso->compute_batch_pso); ++i) Sleep(4);
        EXPECT(pso->compute_batch_pso);
    }
    barrier.UAV.pResource = late ? NULL : (ID3D12Resource *)arena;
    for (start = 0; start < job_count; start = end)
    {
        for (end = start; end < job_count && jobs[start].run == jobs[end].run; ++end)
        {
            const struct job *job = &jobs[end];
            const UINT params[] = {job->first, job->count};

            if (!late) memset(expected + job->first * 16, 0, job->count * 8);
            METHOD(list, 39, set_constants_fn)(list, 1, ARRAYSIZE(params), params, 0);
            METHOD(list, 14, dispatch_fn)(list, job->groups, 1, 1);
        }
        METHOD(list, 26, barrier_fn)(list, 1, &barrier);
    }
    transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, arena->host_res, 0, SIZE);
    transition(list->host_cl, arena->host_res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (late)
    {
        transition(list->host_cl, other->host_res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, SIZE, other->host_res, 0, SIZE);
        transition(list->host_cl, other->host_res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    CHECK(METHOD(list, 9, close_fn)(list));

    EXPECT(QueryPerformanceFrequency(&frequency));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, &bytes));
    for (pass = 0; pass < PASSES; ++pass)
    {
        if (late)
        {
            unsigned int arena_offset = (pass % 2) * SIZE, first = (pass % 3) * 32;
            unsigned int count = pass % 3 == 2 ? 1 : SIZE / 8 - first;

            view.Buffer.FirstElement = first;
            view.Buffer.NumElements = count;
            METHOD(device, 19, uav_fn)(device, pass % 2 ? other : arena, NULL, &view, cpu_descriptor(heap, slot));
            memset(expected, 0x7d, 2 * SIZE);
            for (i = 0; i < job_count; ++i)
            {
                unsigned int start_element = jobs[i].first * 2;

                if (start_element < count)
                    memset(expected + arena_offset + (first + start_element) * 8, 0,
                            min(jobs[i].count, count - start_element) * 8);
            }
        }
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 2));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 2, finish));
        EXPECT(WaitForSingleObject(finish, 10000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&after);
        if (pass >= WARMUP) ticks += after.QuadPart - before.QuadPart;
        if (memcmp(bytes, expected, SIZE * (1 + late)))
        {
            for (i = 0; i < SIZE * (1 + late); ++i)
                if (((BYTE *)bytes)[i] != expected[i])
                {
                    fprintf(stderr, "pass %u byte %u read %#x expected %#x\n", pass, i, ((BYTE *)bytes)[i], expected[i]);
                    return 2;
                }
        }
    }
    if (late)
    {
        ID3D12Resource_Release(seed);
        IUnknown_Release((IUnknown *)other);
    }
    printf("%u jobs, %u fenced readbacks, %.3f ms through fence\n", job_count, PASSES,
            1000.0 * ticks / frequency.QuadPart / (PASSES - WARMUP));
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)pso);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)root);
    IUnknown_Release((IUnknown *)arena);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    ID3D12Fence_Release(fence);
    VirtualFree(guest, 0, MEM_RELEASE);
    free(expected);
    CloseHandle(finish);
    return 0;
}
