/* Notify GFXReconstruct when a capture controller has identified the shot. */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static void *watch_capture_request(void *unused)
{
    const struct timespec interval = {0, 50000000};
    const char *request = getenv("XS_REPLAY_CAPTURE_REQUEST");
    const char *layer = getenv("XS_REPLAY_CAPTURE_LAYER");
    void (*set_trimming)(bool);
    uint32_t (*get_mode)(void);
    void *handle;

    (void)unused;
    for (;;)
    {
        if (!access(request, F_OK) && (handle = dlopen(layer, RTLD_NOLOAD | RTLD_NOW)))
        {
            set_trimming = (void (*)(bool))dlsym(handle, "GFXRSetTrimmingState");
            get_mode = (uint32_t (*)(void))dlsym(handle, "GFXRGetCaptureMode");
            if (set_trimming && get_mode && get_mode() && !unlink(request))
            {
                set_trimming(true);
                dlclose(handle);
                return NULL;
            }
            dlclose(handle);
        }
        nanosleep(&interval, NULL);
    }
}

__attribute__((constructor)) static void start_capture_controller(void)
{
    pthread_t thread;

    if (getenv("XS_REPLAY_CAPTURE_REQUEST") && getenv("XS_REPLAY_CAPTURE_LAYER")
            && !pthread_create(&thread, NULL, watch_capture_request, NULL))
        pthread_detach(thread);
}
