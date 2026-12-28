/* Reset a guest allocator over an outstanding GPU wait and reuse all
 * its lists. Both generations must survive until the queue drains. */
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include "d3d12_xs_private.h"
#include <stdio.h>
#include <stdlib.h>

#define METHOD(o, n, t) ((t)(*(void ***)(o))[n])
#define IID_XS(name) ((const GUID *)GetProcAddress(dll, "IID_ID3D12" #name))
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { fprintf(stderr, "%s: %#lx\n", #x, hr_); return 1; } } while (0)
#define EXPECT(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *alloc_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);

enum { LISTS = 133, WORDS = 2 * LISTS + 2 };

static int wait_for_copy(ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(fence) == value);
    return 0;
}

int main(void)
{
    static const UINT sizes[] = {LISTS, 4, 5, 1, 36, 37, 65, 68, 69, 97, 101, 2};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, WORDS * sizeof(UINT), 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    struct xs_cmd_list *lists[LISTS] = {0};
    struct xs_cmd_queue *queue;
    struct xs_device *device;
    struct xs_cmd_alloc *allocator;
    ID3D12Resource *upload, *readback;
    ID3D12Fence *gate, *fence;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    UINT pass, batch, i, count, peak = 0, copies = 0;
    UINT *src, *dst, expected[WORDS];
    UINT64 value = 0;
    const char *opt = getenv("XS_COMMAND_CHUNKS");

    EXPECT(dll && done);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, IID_XS(Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &qd, IID_XS(CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, alloc_fn)(device, qd.Type, IID_XS(CommandAllocator), (void **)&allocator));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, IID_XS(Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, 0, &IID_ID3D12Fence, (void **)&gate));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&src));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&dst));

    for (pass = 0; pass < 4 * ARRAY_SIZE(sizes); ++pass)
    {
        count = sizes[pass % ARRAY_SIZE(sizes)];
        memset(expected, 0xab, sizeof(expected));
        memcpy(dst, expected, sizeof(expected));
        for (i = 0; i < WORDS; ++i) src[i] = (pass + 1) * 65537u + i;

        CHECK(ID3D12CommandQueue_Wait(queue->host_queue, gate, pass + 1));
        for (batch = 0; batch < 2; ++batch)
        {
            CHECK(METHOD(allocator, 8, close_fn)(allocator));
            peak = max(peak, device->host_chunk_count[0]);
            for (i = 0; i < count; ++i)
            {
                UINT index = 1 + batch * LISTS + i;
                UINT offset = index * sizeof(UINT);

                if (lists[i])
                    CHECK(METHOD(lists[i], 10, reset_fn)(lists[i], allocator, NULL));
                else
                    CHECK(METHOD(device, 12, list_fn)(device, 0, qd.Type, allocator, NULL,
                            IID_XS(GraphicsCommandList), (void **)&lists[i]));
                ID3D12GraphicsCommandList6_CopyBufferRegion(lists[i]->host_cl, readback, offset,
                        upload, offset, sizeof(UINT));
                expected[index] = src[index];
                CHECK(METHOD(lists[i], 9, close_fn)(lists[i]));
            }
            METHOD(queue, 10, submit_fn)(queue, count, (void **)lists);
            copies += count;
        }
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, ++value));
        EXPECT(ID3D12Fence_GetCompletedValue(fence) < value);
        CHECK(ID3D12Fence_Signal(gate, pass + 1));
        if (wait_for_copy(fence, done, value)) return 3;
        EXPECT(!memcmp(dst, expected, sizeof(expected)));

        /* Replay the second set of closed lists with new source bytes. */
        for (i = 0; i < count; ++i)
        {
            UINT index = 1 + LISTS + i;
            src[index] = expected[index] ^= 0x80000000u;
        }
        METHOD(queue, 10, submit_fn)(queue, count, (void **)lists);
        copies += count;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, ++value));
        if (wait_for_copy(fence, done, value)) return 3;
        EXPECT(!memcmp(dst, expected, sizeof(expected)));
    }
    EXPECT(!!peak == !!(opt && !strcmp(opt, "1")));
    for (i = 0; i < LISTS; ++i) IUnknown_Release((IUnknown *)lists[i]);
    IUnknown_Release((IUnknown *)allocator);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Unmap(upload, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    ID3D12Fence_Release(gate);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    CloseHandle(done);
    printf("%u fenced copies with blocked resets and replay matched, peak cached chunks %u.\n", copies, peak);
    return 0;
}
