/* Exercise the XS screen-space fallback using the host D3D12 backend.
 * Build with screen_light.c and -DWIDL_C_INLINE_WRAPPERS -ld3d12 -luuid. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <math.h>
#include "../../dlls/d3d12_xs/screen_light.h"

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s returned %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

struct image
{
    ID3D12Resource *resource;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
    UINT width, height, bytes;
};

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, 0, before, after}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

static int init_image(ID3D12Device *dev, struct image *image, UINT width, UINT height,
        DXGI_FORMAT format, UINT64 *offset)
{
    const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width,
            .Height = height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format,
            .SampleDesc.Count = 1, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    UINT64 size;

    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&image->resource));
    ID3D12Device_GetCopyableFootprints(dev, &desc, 0, 1, *offset, &image->layout, NULL, NULL, &size);
    *offset += (size + 511) & ~(UINT64)511;
    image->width = width;
    image->height = height;
    image->bytes = format == DXGI_FORMAT_R16_FLOAT ? 2 : 4;
    return 0;
}

static int fill_image(struct image *image, BYTE *base, UINT id, const char *path)
{
    FILE *f = path ? fopen(path, "rb") : NULL;
    UINT x, y;

    EXPECT(!path || f);
    for (y = 0; y < image->height; ++y)
    {
        BYTE *row = base + image->layout.Offset + y * image->layout.Footprint.RowPitch;

        if (f)
        {
            EXPECT(fread(row, image->bytes, image->width, f) == image->width);
            continue;
        }
        for (x = 0; x < image->width; ++x)
        {
            /* Gray radiance of one, normal and very bright colored probes,
             * and adjacent valid, empty, nonfinite and far depth pixels. */
            if (id == 0) ((UINT *)row)[x] = 0x3c0u | (0x3c0u << 11) | (0x1e0u << 22);
            if (id == 1) ((WORD *)row)[x] = x == 0 ? 0 : x == 1 ? 0x70e2 : x == 2 ? 0x7e00 : 0xbc00;
            if (id == 2) ((UINT *)row)[x] = x == 3 ? 0x84020100 : x == 50 ? 0xa1010100 : 0;
        }
    }
    if (f)
    {
        EXPECT(fgetc(f) == EOF);
        fclose(f);
    }
    return 0;
}

static int verify(const struct image *img, const struct image *depth, BYTE *before, BYTE *after, UINT pass, BOOL replay)
{
    UINT x, y, raised = 0, dimmed = 0, zeros = 0, kept = 0;
    double gain = 0.0, old_sum = 0.0, new_sum = 0.0;

    for (y = 0; y < img->height; ++y)
    {
        UINT *ref = (UINT *)(before + img->layout.Offset + y * img->layout.Footprint.RowPitch);
        WORD *z = (WORD *)(before + depth->layout.Offset + y * depth->layout.Footprint.RowPitch);
        UINT *res = (UINT *)(after + y * img->layout.Footprint.RowPitch);
        for (x = 0; x < img->width; ++x)
        {
            UINT d = z[x] & 0x7fff;
            if (!ref[x]) ++zeros;
            if (ref[x] == res[x] && ref[x]) ++kept;
            if (!pass || pass == 2 || pass == 4 || !d || d >= 0x70e2
                    || (!replay && (x == 3 || (pass == 3 && x == 50))))
                EXPECT(res[x] == ref[x]);
            else if (!replay && x == 50)
            {
                double peak = ldexp(res[x] & 511, (int)(res[x] >> 27) - 24);
                EXPECT(peak > 3.7 && peak < 16.0);
            }
            else if (!replay)
            {
                EXPECT((res[x] >> 27) == 13);
                EXPECT((res[x] & 511) == 386);
                EXPECT(((res[x] >> 9) & 511) == 386);
                EXPECT(((res[x] >> 18) & 511) == 386);
            }
            if (res[x] != ref[x])
            {
                double old[3], now[3], old_peak = 0.0, new_peak = 0.0;
                double half = ldexp(0.5, (int)(res[x] >> 27) - 24);
                UINT c;
                for (c = 0; c < 3; ++c)
                {
                    old[c] = ldexp((ref[x] >> (9 * c)) & 511, (int)(ref[x] >> 27) - 24);
                    now[c] = ldexp((res[x] >> (9 * c)) & 511, (int)(res[x] >> 27) - 24);
                    old_peak = max(old_peak, old[c]);
                    new_peak = max(new_peak, now[c]);
                }
                if (new_peak < old_peak)
                {
                    for (c = 0; c < 3; ++c)
                        EXPECT(fabs(now[c] - old[c] * new_peak / old_peak) <= 2.01 * half);
                    old_sum += old_peak;
                    new_sum += new_peak;
                    ++dimmed;
                }
                else
                {
                    for (c = 0; c < 3; ++c)
                    {
                        EXPECT(now[c] + half >= old[c]);
                        gain += (now[c] - old[c]) / 3.0;
                    }
                    ++raised;
                }
            }
        }
    }
    printf("pass %u: %ux%u, %u black, %u nonzero unchanged, %u raised (mean delta %.9g), "
            "%u dimmed (mean peak %.7g -> %.7g)\n", pass, img->width, img->height, zeros, kept,
            raised, raised ? gain / raised : 0.0, dimmed, dimmed ? old_sum / dimmed : 0.0, dimmed ? new_sum / dimmed : 0.0);
    if (!replay && (pass == 1 || pass == 3))
    {
        EXPECT(raised == (img->width - 5) * img->height);
        EXPECT(dimmed == (pass == 1 ? img->height : 0));
    }
    return 0;
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES upload_heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_HEAP_PROPERTIES read_heap = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Height = 1, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_screen_light light = {0};
    struct image images[4];
    ID3D12DescriptorHeap *gather, *resolve, *invalid, *hdr;
    ID3D12Device *dev;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Resource *upload, *readback;
    ID3D12Fence *fence;
    HANDLE event;
    BYTE *data, *output;
    UINT64 total = 0;
    UINT width = 126, height = 74, i, pass;
    BOOL replay = argc == 6;

    EXPECT(replay || argc == 1);
    if (replay)
    {
        width = atoi(argv[1]);
        height = atoi(argv[2]);
        EXPECT(width && height && width <= 8192 && height <= 8192 && !((width | height) & 1));
    }
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    EXPECT((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(xs_screen_light_init(&light, dev, D3D12SerializeRootSignature));
    EXPECT(!init_image(dev, &images[0], width / 2, height / 2, DXGI_FORMAT_R11G11B10_FLOAT, &total));
    EXPECT(!init_image(dev, &images[1], width, height, DXGI_FORMAT_R16_FLOAT, &total));
    EXPECT(!init_image(dev, &images[2], width, height, DXGI_FORMAT_R32_UINT, &total));
    EXPECT(xs_screen_light_views(dev, images[0].resource, images[2].resource, &invalid) == E_INVALIDARG);
    CHECK(xs_screen_light_views(dev, images[0].resource, NULL, &gather));
    CHECK(xs_screen_light_views(dev, images[1].resource, images[2].resource, &resolve));
    if (!replay)
    {
        EXPECT(light.shoulder.pipeline);
        EXPECT(!init_image(dev, &images[3], width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, &total));
        CHECK(xs_screen_light_views(dev, images[3].resource, images[3].resource, &hdr));
    }
    buffer.Width = total;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &upload_heap, 0, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    buffer.Width = total;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &read_heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
    for (i = 0; i < 3; ++i) EXPECT(!fill_image(&images[i], data, i, replay ? argv[3 + i] : NULL));
    if (!replay)
        for (i = 0; i < height; ++i)
        {
            WORD *p = (WORD *)(data + images[3].layout.Offset + i * images[3].layout.Footprint.RowPitch);
            UINT x;
            for (x = 0; x < width; ++x, p += 4)
            {
                p[0] = p[1] = p[2] = x == 50 ? 0x4800 : 0x1800;
                p[3] = 0x3555;
            }
        }

    for (pass = 0; pass < (replay ? 3 : 5); ++pass)
    {
        D3D12_TEXTURE_COPY_LOCATION src = {.pResource = images[2].resource};
        D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                .PlacedFootprint = images[2].layout};

        if (pass)
        {
            CHECK(ID3D12CommandAllocator_Reset(alloc));
            CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, NULL));
            transition(list, images[2].resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!replay) transition(list, images[3].resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (pass >= 3)
        {
            /* Keep the same bright patch in a deep view, then illuminate
             * the entire original close view to test the second gate. */
            UINT x, y;
            if (pass == 4) EXPECT(!fill_image(&images[1], data, 1, NULL));
            for (y = 0; y < height; ++y)
            {
                WORD *z = (WORD *)(data + images[1].layout.Offset + y * images[1].layout.Footprint.RowPitch);
                UINT *lit = (UINT *)(data + images[2].layout.Offset + y * images[2].layout.Footprint.RowPitch);
                if (pass == 3)
                    for (x = width / 2; x < width; ++x) z[x] = 0x5000;
                else
                    for (x = 0; x < width; ++x) lit[x] = 0xa1010100;
            }
            transition(list, images[1].resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        for (i = !pass ? 0 : pass >= 3 ? 1 : 2; i < (replay ? 3 : 4); ++i)
        {
            D3D12_TEXTURE_COPY_LOCATION from = {.pResource = upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                    .PlacedFootprint = images[i].layout};
            D3D12_TEXTURE_COPY_LOCATION to = {.pResource = images[i].resource};
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
            transition(list, images[i].resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (pass == 1 || pass >= 3) xs_screen_light_record(&light, list, gather, images[0].resource, NULL, 39 + pass);
        xs_screen_light_record(&light, list, resolve, images[1].resource, images[2].resource, pass == 2 ? 43 : 40 + pass);
        transition(list, images[2].resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        dst.PlacedFootprint.Offset = 0;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        if (!replay)
        {
            src.pResource = images[3].resource;
            dst.PlacedFootprint = images[3].layout;
            xs_screen_light_record(&light, list, hdr, src.pResource, src.pResource, pass == 2 ? 43 : 40 + pass);
            transition(list, src.pResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        }
        CHECK(ID3D12GraphicsCommandList_Close(list));
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, event));
        EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
        CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&output));
        EXPECT(!verify(&images[2], &images[1], data, output, pass, replay));
        if (!replay)
            for (i = 0; i < height; ++i)
            {
                WORD *p = (WORD *)(output + images[3].layout.Offset + i * images[3].layout.Footprint.RowPitch);
                UINT x;
                for (x = 0; x < width; ++x, p += 4)
                {
                    EXPECT(p[3] == 0x3555 && p[0] == p[1] && p[0] == p[2]);
                    if (pass == 1 && x == 50) EXPECT(p[0] > 0x1800 && p[0] < 0x3c00);
                    else if (pass == 1) EXPECT(p[0] > 0x1800 && p[0] < 0x2000);
                    else EXPECT(p[0] == (x == 50 ? 0x4800 : 0x1800));
                }
            }
        ID3D12Resource_Unmap(readback, 0, NULL);
    }
    ID3D12Resource_Unmap(upload, 0, NULL);
    ID3D12Resource_Release(upload);
    ID3D12Resource_Release(readback);
    ID3D12DescriptorHeap_Release(gather);
    ID3D12DescriptorHeap_Release(resolve);
    if (!replay)
    {
        ID3D12DescriptorHeap_Release(hdr);
        ID3D12Resource_Release(images[3].resource);
    }
    for (i = 0; i < 3; ++i) ID3D12Resource_Release(images[i].resource);
    xs_screen_light_cleanup(&light);
    CloseHandle(event);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(alloc);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(dev);
    return 0;
}
