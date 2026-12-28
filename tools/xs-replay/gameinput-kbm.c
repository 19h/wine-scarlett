/* GameInput entry-point test. Only run inside a private desktop without host devices. */
#define COBJMACROS
#include <windows.h>
#include <gameinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <xinput.h>

#ifdef MOCK_XINPUT
/* Only installed beside the isolated fixture. T simulates connecting pad 0. */
__declspec(dllexport) DWORD WINAPI XInputGetState( DWORD index, XINPUT_STATE *state )
{
    if (index || !(GetAsyncKeyState( 'T' ) & 0x8000)) return ERROR_DEVICE_NOT_CONNECTED;
    memset( state, 0, sizeof(*state) );
    state->Gamepad.wButtons = XINPUT_GAMEPAD_Y;
    state->Gamepad.sThumbRX = -16384;
    state->Gamepad.bLeftTrigger = 127;
    return ERROR_SUCCESS;
}
#else

#define CHECK(expr) do { if (!(expr)) { fprintf( stderr, "line %d: %s failed (error %lu)\n", \
    __LINE__, #expr, GetLastError() ); exit(1); } } while (0)

static v0_IGameInput *hub;
static v0_IGameInputDevice *device;

static void pump( DWORD ms )
{
    DWORD start = GetTickCount();
    MSG msg;

    do
    {
        while (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE )) DispatchMessageW( &msg );
        Sleep( 1 );
    } while (GetTickCount() - start < ms);
}

static GameInputGamepadState read_pad( void )
{
    v0_IGameInputReading *reading;
    GameInputGamepadState pad;

    CHECK( v0_IGameInput_GetCurrentReading( hub, GameInputKindGamepad, device, &reading ) == S_OK );
    if (!device) v0_IGameInputReading_GetDevice( reading, &device );
    CHECK( v0_IGameInputReading_GetGamepadState( reading, &pad ) );
    v0_IGameInputReading_Release( reading );
    return pad;
}

static void key( WORD vk, BOOL down )
{
    INPUT input = {0};

    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    CHECK( SendInput( 1, &input, sizeof(input) ) == 1 );
}

static void mouse( DWORD flags, LONG dx, LONG dy, DWORD data )
{
    INPUT input = {0};

    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flags;
    input.mi.dx = dx;
    input.mi.dy = dy;
    input.mi.mouseData = data;
    CHECK( SendInput( 1, &input, sizeof(input) ) == 1 );
}

int main( int argc, char **argv )
{
    HRESULT (WINAPI *create)(v0_IGameInput **);
    v0_IGameInputReading *reading;
    GameInputGamepadState pad;
    HWND hwnd;
    RECT before, clip;
    unsigned int i;
    BOOL enabled = !!getenv( "WINE_GAMEINPUT_KBM" );

    CHECK( argc == 2 && !strcmp( argv[1], "--isolated-desktop" ) );
    hwnd = CreateWindowW( L"STATIC", L"GameInput test", WS_POPUP | WS_VISIBLE, 40, 40,
                          480, 320, NULL, NULL, NULL, NULL );
    CHECK( hwnd );
    SetForegroundWindow( hwnd );
    pump( 200 );
    CHECK( GetForegroundWindow() == hwnd );
    CHECK( GetClipCursor( &before ) );
    create = (void *)GetProcAddress( LoadLibraryW( L"gameinput.dll" ), "GameInputCreate" );
    CHECK( create && create( &hub ) == S_OK );
    pump( 300 );
    read_pad();
    key( 'D', TRUE );
    key( 'W', TRUE );
    key( VK_RETURN, TRUE );
    pump( 100 );
    pad = read_pad();
    CHECK( pad.buttons & GameInputGamepadA );
    CHECK( v0_IGameInput_GetCurrentReading( hub, GameInputKindKeyboard, NULL, &reading ) == S_OK );
    CHECK( !!v0_IGameInputReading_GetKeyCount( reading ) != enabled );
    v0_IGameInputReading_Release( reading );
    key( VK_RETURN, FALSE );
    key( 'D', FALSE );
    if (!enabled)
    {
        key( 'W', FALSE );
        CHECK( pad.leftThumbstickX == 1 && pad.leftThumbstickY == 1 );
        puts( "GameInput default keyboard fallback passed" );
        return 0;
    }
    CHECK( pad.leftThumbstickX > .70 && pad.leftThumbstickX < .71 && pad.leftThumbstickX == pad.leftThumbstickY );
    CHECK( GetClipCursor( &clip ) && !EqualRect( &clip, &before ) );
    key( 'T', TRUE );
    key( 'E', TRUE );
    pump( 75 );
    pad = read_pad();
    CHECK( pad.leftThumbstickY == 1 && pad.rightThumbstickX < -.49f && pad.leftTrigger > .49f );
    CHECK( pad.buttons == (GameInputGamepadX | GameInputGamepadY) );
    key( 'E', FALSE );
    key( 'T', FALSE );
    pump( 75 );
    pad = read_pad();
    CHECK( pad.leftThumbstickY == 1 && !pad.rightThumbstickX && !pad.leftTrigger && !pad.buttons );
    mouse( MOUSEEVENTF_LEFTDOWN, 0, 0, 0 );
    mouse( MOUSEEVENTF_LEFTUP, 0, 0, 0 );
    pump( 32 );
    CHECK( read_pad().rightTrigger == 1 );
    mouse( MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_RIGHTDOWN, 0, 0, 0 );
    for (i = 0; i < 10; ++i)
    {
        mouse( MOUSEEVENTF_MOVE, 15, -12, 0 );
        pump( 6 );
    }
    pad = read_pad();
    printf( "look %.3f %.3f, triggers %.1f %.1f\n", pad.rightThumbstickX, pad.rightThumbstickY,
            pad.leftTrigger, pad.rightTrigger );
    CHECK( pad.rightThumbstickX > 0 && (getenv("WINE_GAMEINPUT_INVERT_Y") ? pad.rightThumbstickY < 0 : pad.rightThumbstickY > 0) );
    CHECK( pad.rightThumbstickX * pad.rightThumbstickX + pad.rightThumbstickY * pad.rightThumbstickY <= 1.0001f );
    CHECK( pad.leftTrigger == 1 && pad.rightTrigger == 1 );
    mouse( MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP, 0, 0, 0 );
    pump( 110 );
    pad = read_pad();
    CHECK( !pad.rightThumbstickX && !pad.rightThumbstickY && !pad.leftTrigger && !pad.rightTrigger );
    SetEnvironmentVariableW( L"WINE_GAMEINPUT_CAPTURE", L"kbm-shot.request" );
    DeleteFileW( L"kbm-shot.request" );
    key( VK_F7, TRUE );
    pump( 100 );
    CHECK( DeleteFileW( L"kbm-shot.request" ) );
    pump( 70 );
    key( VK_F7, FALSE );
    pump( 50 );
    CHECK( GetFileAttributesW( L"kbm-shot.request" ) == INVALID_FILE_ATTRIBUTES );
    key( VK_F7, TRUE );
    pump( 80 );
    key( VK_F7, FALSE );
    CHECK( DeleteFileW( L"kbm-shot.request" ) );
    key( VK_F6, TRUE );
    pump( 95 );
    key( VK_F6, FALSE );
    pad = read_pad();
    CHECK( pad.rightTrigger == 1 && !pad.leftThumbstickY );
    key( 'W', FALSE );
    key( 'S', TRUE );
    mouse( MOUSEEVENTF_WHEEL, 0, 0, WHEEL_DELTA );
    pump( 32 );
    pad = read_pad();
    CHECK( pad.leftTrigger == 1 && !pad.rightTrigger && (pad.buttons & GameInputGamepadDPadUp) );
    key( VK_F8, TRUE );
    pump( 80 );
    key( VK_F8, FALSE );
    pad = read_pad();
    CHECK( !pad.leftTrigger && !pad.buttons && GetClipCursor( &clip ) && EqualRect( &clip, &before ) );
    pump( 45 );
    key( VK_F7, TRUE );
    pump( 80 );
    key( VK_F7, FALSE );
    CHECK( GetFileAttributesW( L"kbm-shot.request" ) == INVALID_FILE_ATTRIBUTES );
    key( VK_F8, TRUE );
    pump( 55 );
    key( VK_F8, FALSE );
    CHECK( read_pad().leftTrigger == 1 );
    ShowWindow( hwnd, SW_HIDE );
    pump( 100 );
    CHECK( !read_pad().leftTrigger );
    key( 'S', FALSE );
    DestroyWindow( hwnd );
    v0_IGameInputDevice_Release( device );
    v0_IGameInput_Release( hub );
    puts( "GameInput keyboard/mouse, pad hotplug, driving, capture and focus passed" );
    return 0;
}
#endif
