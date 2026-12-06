/* Exercise the Scarlett frame intervals through the device vtable. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *interval_fn)(void *, void *, UINT, UINT, UINT);
typedef HRESULT (WINAPI *schedule_fn)(void *, UINT, UINT, void *, UINT);
typedef HRESULT (WINAPI *wait_fn)(void *, UINT, UINT, void *, UINT, UINT64 *);
typedef ULONG (WINAPI *release_fn)(void *);

int main(int argc, char **argv)
{
    const UINT origin = 0, vblank = 1, flip = 2, token_on_timeout = 2;
    const BOOL sixty_hz = argc == 2 && !strcmp(argv[1], "--60hz");
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    device_fn create;
    interval_fn interval;
    schedule_fn schedule;
    wait_fn wait;
    LARGE_INTEGER start, end, frequency;
    UINT64 token = 0, previous_token;
    void *device;
    double ms;

    EXPECT(dll && (argc == 1 || sixty_hz));
    create = (device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice");
    EXPECT(create && SUCCEEDED(create(NULL, NULL, (const GUID *)GetProcAddress(dll, "IID_ID3D12Device"), &device)));
    interval = METHOD(device, 78, interval_fn);
    schedule = METHOD(device, 79, schedule_fn);
    wait = METHOD(device, 80, wait_fn);
    EXPECT(QueryPerformanceFrequency(&frequency));

    EXPECT(SUCCEEDED(interval(device, NULL, 33333, 3, 0)));
    EXPECT(SUCCEEDED(schedule(device, origin, 0, NULL, 0)));
    EXPECT(SUCCEEDED(schedule(device, flip, 0, NULL, 0)));
    EXPECT(wait(device, origin, 0, NULL, 0, &token) == S_OK && token);
    previous_token = token;
    EXPECT(wait(device, origin, 0, NULL, 0, &token) == S_FALSE && token == previous_token);
    EXPECT(wait(device, origin, 0, NULL, token_on_timeout, &token) == S_FALSE && token == previous_token + 1);
    previous_token = token;

    EXPECT(wait(device, flip, 0, NULL, 0, &token) == S_OK && token == previous_token);
    QueryPerformanceCounter(&start);
    EXPECT(wait(device, flip, 1, NULL, 0, &token) == S_FALSE && token == previous_token);
    EXPECT(SUCCEEDED(schedule(device, vblank, 0, NULL, 0)));
    EXPECT(wait(device, vblank, 0, NULL, 0, &token) == S_OK && token == previous_token);
    EXPECT(wait(device, flip, sixty_hz ? 20 : INFINITE, NULL, 0, &token) == S_OK && token == previous_token);
    QueryPerformanceCounter(&end);
    ms = 1000.0 * (end.QuadPart - start.QuadPart) / frequency.QuadPart;
    EXPECT(ms >= (sixty_hz ? 12 : 25) && ms < 85);
    printf("The %.3f ms cadence at pipeline depth 3 waited %.2f ms for the next flip\n",
            sixty_hz ? 16.667 : 33.333, ms);

    Sleep(75);
    EXPECT(wait(device, flip, 0, NULL, 0, &token) == S_OK && token == previous_token);
    EXPECT(SUCCEEDED(interval(device, NULL, 16667, 7, 0)));
    EXPECT(wait(device, flip, 0, NULL, 0, &token) == (sixty_hz ? S_FALSE : S_OK) && token == previous_token);
    EXPECT(wait(device, 3, 0, NULL, 0, &token) == E_INVALIDARG);
    METHOD(device, 2, release_fn)(device);
    return 0;
}
