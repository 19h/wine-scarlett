/* Drive the Scarlett DirectStorage queue through its public COM slots. */
#include <windows.h>
#include <winternl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "wine/gameos_memory.h"

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define METHOD(obj, index, type) ((type)(*(void ***)(obj))[index])
#define RELEASE(obj) METHOD(obj, 2, ULONG (WINAPI *)(void *))(obj)

enum { PAGE = 4096, FRAME = 65536, MEMORY_SOURCE = 1 << 22, PAGE_DESTINATION = 1 << 21 };
typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

struct queue_desc
{
    UINT64 source_type;
    UINT16 capacity;
    INT8 priority;
    const char *name;
};

struct request
{
    UINT64 options;
    struct { ULONG_PTR *pages; UINT16 offset; } destination;
    UINT32 length;
    void *source;
    UINT64 file_offset;
    UINT32 source_size, intermediate_size;
    UINT64 tag;
    const char *name;
};

C_ASSERT(offsetof(struct request, source) == 32);
C_ASSERT(sizeof(struct request) == 72);

/* April GDKX gen9 IDStorageFactoryX, IDStorageQueueX1, IDStorageFileX and IDStorageStatusArrayX. */
static const GUID factory_iid = {0xfb3b54ac,0xbf82,0x463a,{0xb7,0x77,0x73,0x19,0x58,0x37,0x86,0x4d}};
static const GUID queue_iid = {0x3c02cb0c,0xc050,0x4195,{0x99,0xa1,0xa1,0xce,0x94,0xba,0x33,0xc5}};
static const GUID file_iid = {0x43704f9f,0x27c6,0x4a9f,{0x88,0x15,0xd1,0x65,0x27,0x89,0x4d,0xf4}};
static const GUID status_iid = {0xcd66d752,0x2786,0x44f7,{0x90,0x70,0xe2,0xa6,0xfd,0xad,0x3f,0x1b}};

struct test
{
    graphics_call call;
    void *status, *memory, *file;
    HANDLE event;
    BYTE *data, *watch;
    BOOL mapped;
};

static int submit(struct test *test, struct request *request, const BYTE *expected, UINT32 bytes, HRESULT result)
{
    struct { UINT32 count, overflow; struct gameos_texture_event events[32]; } batch;
    void *queue = request->options & MEMORY_SOURCE ? test->memory : test->file;
    UINT32 start = request->destination.offset, i, maps = 0, storage = 0;
    ULONG_PTR n = 48;
    DWORD granularity;
    void *dirty[48];
    HRESULT hr;

    memset(test->data, 0x5c, 3 * FRAME);
    CHECK(!ResetWriteWatch(test->watch, 3 * FRAME));
    CHECK(!test->call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, &batch, sizeof(batch)));
    METHOD(queue, 3, void (WINAPI *)(void *, const struct request *))(queue, request);
    METHOD(queue, 4, void (WINAPI *)(void *, void *, UINT32))(queue, test->status, 0);
    METHOD(queue, 12, void (WINAPI *)(void *, HANDLE))(queue, test->event);
    METHOD(queue, 6, void (WINAPI *)(void *))(queue);
    CHECK(WaitForSingleObject(test->event, 10000) == WAIT_OBJECT_0);
    hr = METHOD(test->status, 4, HRESULT (WINAPI *)(void *, UINT32))(test->status, 0);
    CHECK(hr == result);
    CHECK(!test->call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, &batch, sizeof(batch)) && !batch.overflow);
    for (i = 0; i < batch.count; ++i)
    {
        if (batch.events[i].kind == GAMEOS_TEX_EVENT_STORAGE) ++storage;
        else ++maps;
    }
    CHECK(!!maps == test->mapped);
    if (SUCCEEDED(hr)) CHECK(storage);
    for (i = 0; i < 3 * FRAME; ++i)
    {
        BYTE value = i >= start && i - start < bytes ? expected[i - start] : 0x5c;
        CHECK(test->data[i] == value && test->watch[i] == value);
    }
    CHECK(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, test->watch, 3 * FRAME, dirty, &n, &granularity));
    if (!test->mapped && SUCCEEDED(hr))
    {
        CHECK(granularity == PAGE && n == (start + bytes + PAGE - 1) / PAGE - start / PAGE);
        for (i = 0; i < n; ++i) CHECK(dirty[i] == test->watch + (start / PAGE + i) * PAGE);
    }
    return 0;
}

int main(int argc, char **argv)
{
    HRESULT (WINAPI *get_factory)(REFIID, void **);
    HRESULT (WINAPI *create_queue)(void *, const struct queue_desc *, REFIID, void **);
    struct test t = {.mapped = argc == 2 && !strcmp(argv[1], "--mapped")};
    struct queue_desc desc = {.capacity = 128};
    struct request req = {.options = MEMORY_SOURCE | PAGE_DESTINATION};
    ULONG_PTR pfns[3], shuffled[3], count = 3;
    BYTE stored[] = {1, 5, 0, 0xfa, 0xff, 'a', 'b', 'c', 'd', 'e'};
    BYTE invalid[] = {7, 0, 0, 0};
    static BYTE payload[FRAME + 4096];
    void *factory, *file;
    DWORD i, read;
    WCHAR path[MAX_PATH];
    HANDLE handle;

    CHECK(argc == 1 || t.mapped);
    t.call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    get_factory = (void *)GetProcAddress(LoadLibraryA("xcrdapi.dll"), "DStorageGetFactory");
    CHECK(t.call && get_factory && !get_factory(&factory_iid, &factory));
    create_queue = METHOD(factory, 3, HRESULT (WINAPI *)(void *, const struct queue_desc *, REFIID, void **));
    CHECK(!create_queue(factory, &desc, &queue_iid, &t.file));
    desc.source_type = 1;
    CHECK(!create_queue(factory, &desc, &queue_iid, &t.memory));
    CHECK(!METHOD(factory, 5, HRESULT (WINAPI *)(void *, UINT32, const char *, REFIID, void **))
            (factory, 1, NULL, &status_iid, &t.status));
    CHECK((t.event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3);
    CHECK((t.data = VirtualAlloc(NULL, 3 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    CHECK((t.watch = VirtualAlloc(NULL, 3 * FRAME, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
    shuffled[0] = pfns[0];
    shuffled[1] = pfns[2];
    shuffled[2] = pfns[1];
    CHECK(MapUserPhysicalPages(t.data, 3, shuffled) && MapUserPhysicalPages(t.watch, 3, shuffled));
    for (i = 0; i < sizeof(payload); ++i) payload[i] = i * 39 + (i >> 16);
    req.destination.pages = shuffled;
    req.destination.offset = FRAME - 3;
    req.length = sizeof(payload) + PAGE;
    req.source = payload;
    req.source_size = sizeof(payload);
    CHECK(!submit(&t, &req, payload, sizeof(payload), S_OK));

    /* A short raw DEFLATE block must leave previous scratch contents out of the tail. */
    req.options |= 1;
    req.source = stored;
    req.source_size = sizeof(stored);
    CHECK(!submit(&t, &req, stored + 5, 5, S_OK));
    req.source = invalid;
    req.source_size = sizeof(invalid);
    CHECK(!submit(&t, &req, NULL, 0, HRESULT_FROM_WIN32(ERROR_INVALID_DATA)));

    /* An overlapped file read can write through the stable view directly
     * or be scattered after the read. Compare both against a regular read. */
    CHECK(GetModuleFileNameW(NULL, path, MAX_PATH));
    handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(handle != INVALID_HANDLE_VALUE);
    CHECK(ReadFile(handle, payload, PAGE, &read, NULL) && read == PAGE);
    CloseHandle(handle);
    CHECK(!METHOD(factory, 4, HRESULT (WINAPI *)(void *, const WCHAR *, REFIID, void **))
            (factory, path, &file_iid, &file));
    req.options = PAGE_DESTINATION;
    req.source = file;
    req.length = req.source_size = PAGE;
    CHECK(!submit(&t, &req, payload, PAGE, S_OK));
    req.destination.offset = PAGE - 1;
    req.length = req.source_size = 3;
    CHECK(!submit(&t, &req, payload, 3, S_OK));

    RELEASE(file);
    RELEASE(t.memory);
    RELEASE(t.file);
    RELEASE(t.status);
    RELEASE(factory);
    CloseHandle(t.event);
    CHECK(VirtualFree(t.data, 0, MEM_RELEASE) && VirtualFree(t.watch, 0, MEM_RELEASE));
    CHECK(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == 3);
    puts("DirectStorage queue preserved scattered bytes, partial payloads, errors, file reads and watches");
    return 0;
}
