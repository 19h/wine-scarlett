/* GameOS worker placement check. Build with x86_64-w64-mingw32-gcc -O2 -Wall.
 * Supply the expected fast CPU mask in hex, or 0 for normal Wine affinity.
 * Use a process allowed at least four fast CPUs when testing the override. */
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static int failures;

static DWORD WINAPI worker( void *arg )
{
    return 0;
}

static void check_mask( HANDLE thread, DWORD_PTR requested, DWORD_PTR expected, BOOL group )
{
    GROUP_AFFINITY in = {0}, out = {0};
    BOOL ok;

    in.Mask = requested;
    if (group) ok = SetThreadGroupAffinity( thread, &in, NULL );
    else ok = !!SetThreadAffinityMask( thread, requested );
    if (!ok || !GetThreadGroupAffinity( thread, &out ) || out.Mask != expected || out.Group)
    {
        printf( "FAIL group=%d request=%llx expected=%llx got=%llx err=%lu\n",
                group, requested, expected, out.Mask, GetLastError() );
        failures++;
    }
}

static DWORD_PTR lowest( DWORD_PTR mask )
{
    return mask & -mask;
}

int main( int argc, char **argv )
{
    DWORD_PTR fast, process, system, subset, single, small, pool, mixed;
    HANDLE thread;
    GROUP_AFFINITY bad = {0};

    if (argc != 2 || !GetProcessAffinityMask( GetCurrentProcess(), &process, &system )) return 2;
    fast = strtoull( argv[1], NULL, 16 ) & process;
    pool = fast ? fast : process;
    single = lowest( pool );
    subset = single | lowest( pool ^ single );
    small = subset | lowest( pool ^ subset );
    printf( "start process=%llx system=%llx target=%llx subset=%llx restricted=%llx\n",
            process, system, fast, subset, small );
    if (small == subset || pool == small) return 2;
    thread = CreateThread( NULL, 0, worker, NULL, CREATE_SUSPENDED, NULL );
    if (!thread) return 2;
    check_mask( GetCurrentThread(), subset, fast ? fast : subset, FALSE );
    check_mask( GetCurrentThread(), single, single, TRUE );
    check_mask( thread, subset, fast ? fast : subset, TRUE );
    check_mask( thread, single, single, FALSE );
    if (fast && (process & ~fast))
    {
        mixed = single | lowest( process & ~fast );
        check_mask( thread, mixed, mixed, FALSE );
        check_mask( thread, mixed, mixed, TRUE );
    }
    bad.Mask = subset;
    bad.Reserved[1] = 1;
    if (SetThreadGroupAffinity( thread, &bad, NULL ) || SetThreadAffinityMask( thread, 0 )) failures++;
    if (!SetProcessAffinityMask( GetCurrentProcess(), small )) return 2;
    check_mask( thread, subset, fast ? small : subset, FALSE );
    check_mask( GetCurrentThread(), subset, fast ? small : subset, TRUE );
    if (!GetProcessAffinityMask( GetCurrentProcess(), &process, &system ) || process != small) failures++;
    if (SetThreadAffinityMask( thread, pool )) failures++;
    if (ResumeThread( thread ) == (DWORD)-1 || WaitForSingleObject( thread, 3000 ) != WAIT_OBJECT_0) return 2;
    CloseHandle( thread );
    printf( "placement failures=%d\n", failures );
    return !!failures;
}
