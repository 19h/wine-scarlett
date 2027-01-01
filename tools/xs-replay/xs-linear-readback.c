/* A guest fence must not outrun writes to a CPU-visible placed image. */
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include "d3d12_xs_private.h"
#include "vkd3d.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define METHOD(o, n, t) ((t)(*(void ***)(o))[n])
#define IID_XS(name) ((const GUID *)GetProcAddress(dll, "IID_ID3D12" #name))
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { fprintf(stderr, "%s: %#lx\n", #x, hr_); return 1; } } while (0)
#define EXPECT(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *alloc_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *copy_fn)(void *, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT,
        const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef HRESULT (WINAPI *multi_fn)(void *, ID3D12Fence *const *, const UINT64 *, UINT,
        D3D12_MULTIPLE_FENCE_WAIT_FLAGS, HANDLE);
typedef void (WINAPI *barrier_fn)(void *, UINT, const D3D12_BARRIER_GROUP *);
typedef UINT (WINAPI *legacy_fn)(void *, UINT, const D3D12_RESOURCE_BARRIER *);

enum { WIDTH = 77, HEIGHT = 349, PITCH = 512, BYTES = HEIGHT * PITCH, ALLOC = 3 * 65536 };

static int run(HMODULE dll, struct xs_device *device, void *queue, ID3D12Fence *fence, UINT pass)
{
    D3D12_RESOURCE_DESC image = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, WIDTH, HEIGHT, 1, 1,
            DXGI_FORMAT_R32_UINT, {1, 0}, (D3D12_TEXTURE_LAYOUT)0x100, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC buf = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, BYTES, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    struct xs_cmd_list *list;
    struct xs_cmd_queue *other = NULL, *producer = queue;
    ID3D12Fence *gate = NULL, *consumer = NULL;
    struct xs_resource *texture, *alias = NULL;
    D3D12_RESOURCE_DESC alias_desc = image;
    ID3D12Resource *upload;
    void *allocator;
    BYTE *data, *guest;
    UINT i;
    HANDLE event;
    BOOL replaced = pass == 3 || pass == 4;

    guest = VirtualAlloc(NULL, ALLOC, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(guest);
    memset(guest, 0xa5, ALLOC);
    alias_desc.Height = 64;
    if (pass == 7)
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest + 65536, &alias_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, IID_XS(Resource), (void **)&alias));
    CHECK(METHOD(device, 9, alloc_fn)(device, 0, IID_XS(CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, IID_XS(GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest, &image, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, IID_XS(Resource), (void **)&texture));
    CHECK(METHOD(device, 27, committed_fn)(device, &heap, 0, &buf, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, IID_XS(Resource), (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
    for (i = 0; i < BYTES; ++i) data[i] = (BYTE)(7 * i + pass);
    ID3D12Resource_Unmap(upload, 0, NULL);
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){image.Format, WIDTH, HEIGHT, 1, PITCH};
    dst.pResource = (ID3D12Resource *)texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    METHOD(list, 16, copy_fn)(list, &dst, 0, 0, 0, &src, NULL);
    if (pass == 5)
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest + 65536, &alias_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, IID_XS(Resource), (void **)&alias));
    if (pass & 1)
    {
        D3D12_TEXTURE_BARRIER barrier = {D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
                D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE,
                (ID3D12Resource *)texture, {D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}};
        D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_TEXTURE, 1, {.pTextureBarriers = &barrier}};
        METHOD(list, 146, barrier_fn)(list, 1, &group);
    }
    else
    {
        D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                .Transition = {(ID3D12Resource *)texture, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE}};
        METHOD(list, 26, legacy_fn)(list, 1, &barrier);
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    if (pass == 6 || pass == 8)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest + 65536, &alias_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, IID_XS(Resource), (void **)&alias));
        if (pass == 8)
        {
            IUnknown_Release((IUnknown *)alias);
            alias = NULL;
        }
    }
    if (replaced)
    {
        EXPECT(VirtualFree(guest, 0, MEM_RELEASE));
        EXPECT(VirtualAlloc(guest, ALLOC, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == guest);
        memset(guest, 0xa5, ALLOC);
    }
    event = CreateEventW(NULL, FALSE, FALSE, NULL);
    EXPECT(event);
    if (pass == 9)
    {
        D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE};
        const char *mode = getenv("XS_ASYNC_COMPUTE_Q");

        CHECK(METHOD(device, 8, queue_fn)(device, &desc, IID_XS(CommandQueue), (void **)&other));
        EXPECT(other->host_queue != producer->host_queue);
        if (mode && !strcmp(mode, "paired"))
        {
            HMODULE w3d = GetModuleHandleW(L"wined3d.dll");
            PFN_vkd3d_acquire_vk_queue acquire;
            PFN_vkd3d_release_vk_queue release;
            uintptr_t graphics, compute;

            EXPECT(w3d && other->is_async_compute_host && device->cmp_sync_fence && device->gfx_sync_fence);
            EXPECT(device->cmp_sync_fence != device->gfx_sync_fence);
            acquire = (void *)GetProcAddress(w3d, "vkd3d_acquire_vk_queue");
            release = (void *)GetProcAddress(w3d, "vkd3d_release_vk_queue");
            EXPECT(acquire && release);
            /* The two handles may use the same non-recursive queue lock. */
            graphics = (uintptr_t)acquire(producer->host_queue);
            EXPECT(graphics);
            release(producer->host_queue);
            compute = (uintptr_t)acquire(other->host_queue);
            EXPECT(compute);
            release(other->host_queue);
            EXPECT(graphics == compute);
            puts("Paired DIRECT queues share one Vulkan queue and keep separate fences.");
        }
        CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, IID_XS(Fence), (void **)&consumer));
        CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, 0, &IID_ID3D12Fence, (void **)&gate));
        CHECK(ID3D12CommandQueue_Wait(producer->host_queue, gate, 1));
    }
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass));
    IUnknown_Release((IUnknown *)list);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass, event));
    if (other)
    {
        HANDLE host = CreateEventW(NULL, FALSE, FALSE, NULL);
        HANDLE published = CreateEventW(NULL, FALSE, FALSE, NULL);
        HANDLE any = CreateEventW(NULL, FALSE, FALSE, NULL);
        HANDLE all = CreateEventW(NULL, FALSE, FALSE, NULL);
        ID3D12Fence *group[2] = {fence, consumer};
        UINT64 values[2] = {pass, 2};
        DWORD observed, early;

        EXPECT(host && published && any && all);
        /* Hold CPU publication after GPU completion. The dependent queue's
         * GPU signal can run, but its guest event must wait for the bytes. */
        EnterCriticalSection(&device->lock);
        CHECK(ID3D12Fence_SetEventOnCompletion(((struct xs_fence *)fence)->host_fence, pass, host));
        CHECK(ID3D12Fence_Signal(gate, 1));
        EXPECT(WaitForSingleObject(host, 5000) == WAIT_OBJECT_0);
        CHECK(METHOD(other, 17, signal_fn)(other, fence, pass));
        CHECK(METHOD(other, 16, signal_fn)(other, consumer, 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(consumer, 1, published));
        CHECK(ID3D12Fence_SetEventOnCompletion(((struct xs_fence *)consumer)->host_fence, 1, host));
        EXPECT(WaitForSingleObject(host, 5000) == WAIT_OBJECT_0);
        CHECK(METHOD(device, 84, multi_fn)(device, group, values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY, any));
        CHECK(METHOD(device, 84, multi_fn)(device, group, values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, all));
        observed = WaitForSingleObject(published, 50);
        early = WaitForSingleObject(any, 0);
        LeaveCriticalSection(&device->lock);
        EXPECT(observed == WAIT_TIMEOUT);
        EXPECT(early == WAIT_TIMEOUT);
        EXPECT(WaitForSingleObject(published, 5000) == WAIT_OBJECT_0);
        EXPECT(ID3D12Fence_GetCompletedValue(consumer) == 1 && guest[0] == pass);
        EXPECT(WaitForSingleObject(any, 5000) == WAIT_OBJECT_0);
        EXPECT(WaitForSingleObject(all, 0) == WAIT_TIMEOUT);
        CHECK(ID3D12Fence_Signal(consumer, 2));
        EXPECT(WaitForSingleObject(all, 5000) == WAIT_OBJECT_0);
        EXPECT(WaitForSingleObject(any, 0) == WAIT_TIMEOUT);
        CloseHandle(all);
        CloseHandle(any);
        CloseHandle(published);
        CloseHandle(host);
        ID3D12Fence_Release(gate);
        ID3D12Fence_Release(consumer);
        IUnknown_Release((IUnknown *)other);
    }
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == pass);
    for (i = 0; i < ALLOC; ++i)
    {
        BYTE expected = (pass >= 3 && pass <= 8 && pass != 7) || i >= BYTES || i % PITCH >= WIDTH * 4
                ? 0xa5 : (BYTE)(7 * i + pass);
        if (guest[i] != expected)
        {
            fprintf(stderr, "pass %u byte %u got %02x expected %02x\n", pass, i, guest[i], expected);
            return 3;
        }
    }
    CloseHandle(event);
    if (alias) IUnknown_Release((IUnknown *)alias);
    ID3D12Resource_Release(upload);
    IUnknown_Release((IUnknown *)texture);
    IUnknown_Release((IUnknown *)allocator);
    EXPECT(VirtualFree(guest, 0, MEM_RELEASE));
    return 0;
}

/* Cross several batches, with a different payload per image and some
 * images already in COPY_SOURCE when the piece ends. */
static int run_batch(HMODULE dll, struct xs_device *device, void *queue, ID3D12Fence *fence, UINT value, UINT rows)
{
    enum { MAX_IMAGES = 67, ROW = 256 };
    const UINT size = rows * ROW, stride = (size + 65535) & ~65535u;
    const UINT count = stride > 65536 ? 3 : MAX_IMAGES;
    D3D12_RESOURCE_DESC image = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 19, rows, 1, 1,
            DXGI_FORMAT_R32_UINT, {1, 0}, (D3D12_TEXTURE_LAYOUT)0x100, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC buf = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, count * size, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    struct xs_resource *textures[MAX_IMAGES], *alias;
    struct xs_cmd_list *list;
    ID3D12Resource *upload;
    BYTE *data, *guest;
    void *allocator;
    HANDLE event;
    UINT i, j;

    EXPECT((guest = VirtualAlloc(NULL, count * stride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    memset(guest, 0xa5, count * stride);
    CHECK(METHOD(device, 9, alloc_fn)(device, 0, IID_XS(CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, IID_XS(GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 27, committed_fn)(device, &heap, 0, &buf, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, IID_XS(Resource), (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
    for (i = 0; i < count; ++i) memset(data + i * size, i + value, size);
    ID3D12Resource_Unmap(upload, 0, NULL);
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){image.Format, image.Width, rows, 1, ROW};
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    for (i = 0; i < count; ++i)
    {
        D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};

        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(guest + i * stride), &image,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_XS(Resource), (void **)&textures[i]));
        src.PlacedFootprint.Offset = i * size;
        dst.pResource = (ID3D12Resource *)textures[i];
        METHOD(list, 16, copy_fn)(list, &dst, 0, 0, 0, &src, NULL);
        barrier.Transition.pResource = dst.pResource;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = i % 5 ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
        METHOD(list, 26, legacy_fn)(list, 1, &barrier);
        if (i == 2)
        {
            /* An alias added and removed before the VA journal wraps
             * still invalidates this image, but none of its neighbors. */
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(guest + i * stride), &image, D3D12_RESOURCE_STATE_COPY_DEST,
                    NULL, IID_XS(Resource), (void **)&alias));
            IUnknown_Release((IUnknown *)alias);
        }
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    EXPECT((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    IUnknown_Release((IUnknown *)list);
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, event));
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == value);
    for (i = 0; i < count; ++i)
    {
        for (j = 0; j < stride; ++j)
            EXPECT(guest[i * stride + j] == (i != 2 && j < size && j % ROW < image.Width * 4 ? i + value : 0xa5));
        IUnknown_Release((IUnknown *)textures[i]);
    }
    CloseHandle(event);
    ID3D12Resource_Release(upload);
    IUnknown_Release((IUnknown *)allocator);
    EXPECT(VirtualFree(guest, 0, MEM_RELEASE));
    return 0;
}

int main(void)
{
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    D3D12_COMMAND_QUEUE_DESC desc = {0};
    struct xs_device *device;
    ID3D12Fence *fence;
    void *queue;
    UINT pass;

    EXPECT(dll);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(NULL, NULL, IID_XS(Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &desc, IID_XS(CommandQueue), &queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, IID_XS(Fence), (void **)&fence));
    for (pass = 1; pass <= 9; ++pass) EXPECT(!run(dll, device, queue, fence, pass));
    /* Alternate 32 and 64 KiB slots, then cross the single-slot block
     * boundary. Completing one pass must allow its storage to be reshaped
     * without leaving old offsets or alias invalidations behind. */
    EXPECT(!run_batch(dll, device, queue, fence, pass++, 8));
    EXPECT(!run_batch(dll, device, queue, fence, pass++, 256));
    EXPECT(!run_batch(dll, device, queue, fence, pass++, 8));
    EXPECT(!run_batch(dll, device, queue, fence, pass++, 8192));
    EXPECT(!run_batch(dll, device, queue, fence, pass++, 16384));
    EXPECT(!run_batch(dll, device, queue, fence, pass, 8));
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    puts("linear texture publication passed");
    return 0;
}
