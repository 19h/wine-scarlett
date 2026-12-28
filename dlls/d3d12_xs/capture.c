/* Diagnostic capture of Vulkan work at Scarlett present boundaries.
 * Copyright 2026 Wine GameOS contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/statvfs.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "wine/unixlib.h"

/* Public RenderDoc 1.6 app ABI through EndFrameCapture. Resolve only the
 * layer already loaded by Vulkan. The serializer needs a native thread
 * stack and must finish before the next submission boundary. */
struct capture_api
{
    void (*options[11])(void);
    void (*set_path)(const char *);
    void (*control[7])(void);
    void (*start)(void *, void *);
    unsigned int (*active)(void);
    unsigned int (*end)(void *, void *);
};

static void *capture_frame( void *arg )
{
    const char *path = getenv("XS_CAPTURE_LAYER"), *prefix = getenv("RENDERDOC_CAPFILE");
    const char *dir = getenv("RENDERDOC_TEMP");
    struct capture_api *api = NULL;
    UINT64 frame = *(UINT64 *)arg;
    struct statvfs space;
    int (*get_api)(int, void **);
    char name[1024];
    void *layer;
    int ok = 0;

    if (!path || !prefix || !dir || !(layer = dlopen( path, RTLD_NOW | RTLD_NOLOAD )))
        return (void *)1;
    get_api = dlsym( layer, "RENDERDOC_GetAPI" );
    if (get_api && get_api( 10600, (void **)&api ) && api)
    {
        if (!frame) ok = api->active() && api->end( NULL, NULL );
        else if (!api->active() && !statvfs( dir, &space )
                && (UINT64)space.f_bavail * space.f_frsize >= (32ull << 30)
                && snprintf( name, sizeof(name), "%s-%llu", prefix, (unsigned long long)frame ) < sizeof(name))
        {
            api->set_path( name );
            api->start( NULL, NULL );
            ok = api->active();
        }
    }
    dlclose( layer );
    return (void *)(ULONG_PTR)!ok;
}

static NTSTATUS capture_boundary( void *args )
{
    pthread_t thread;
    void *failed;

    if (pthread_create( &thread, NULL, capture_frame, args )) return STATUS_NO_MEMORY;
    if (pthread_join( thread, &failed ) || failed) return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    capture_boundary,
};
