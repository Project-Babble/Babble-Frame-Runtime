/* This plain C header is the ABI (version 1) for a source plugin,
 * which is a shared library that gives camera frames to the runtime.
 *
 * The runtime owns the thread and the state machine. It opens the device when tracking is on and the headset is worn,
 * closes it when not, and tries again after a failure. A plugin only talks to its device. */
#ifndef BABBLE_SOURCE_PLUGIN_H
#define BABBLE_SOURCE_PLUGIN_H

#include <babble/plugin_common.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BABBLE_SOURCE_ABI 1

/* The runtime gives this function table to a plugin, and it stays valid until destroy() returns.
 * Give ctx back in each call. */
typedef struct babble_source_host_v1 {
    uint32_t abi; /* The value is BABBLE_SOURCE_ABI. */
    void *ctx;

    /* Writes a line to the runtime log. The runtime shows the last BABBLE_LOG_ERROR line as the cause of a failure.
     * You can call it from any thread. */
    void (*log)(void *ctx, int level, const char *message);
    /* Returns a writable directory for the persistent files of this plugin. */
    const char *(*state_dir)(void *ctx);
    /* Returns 1 when the runtime waits for open() or read() to return. Check it in an open() that takes long. */
    int (*stopping)(void *ctx);
    /* Gives one frame to the runtime, which copies the pixels before it returns. Call it only from read().
     * Set right to NULL for a camera with one view. For two views, left is the left one in the camera picture.
     * capture_ns is the CLOCK_MONOTONIC time of the frame, or 0 for the time of the call. */
    void (*submit)(void *ctx, const babble_image_v1 *left, const babble_image_v1 *right, uint64_t capture_ns);
} babble_source_host_v1;

/* A plugin gives this function table to the runtime. No function can throw a C++ exception into the runtime.
 * The runtime calls create() and destroy() on its main thread, and the other functions on one capture thread. */
typedef struct babble_source_v1 {
    uint32_t abi;        /* The value is BABBLE_SOURCE_ABI. */
    const char *name;    /* A short identifier, for example "my_tracker". */
    const char *version; /* The runtime writes this free-form text to the log at load. */

    /* Makes an instance from its config key and "config" JSON text, or logs the cause and returns NULL on failure.
     * Do not open the device here. */
    void *(*create)(const babble_source_host_v1 *host, const char *instance, const char *config_json);
    /* Finds the device and starts its stream. Returns 1 when the stream runs, 0 when the device is not plugged in, or
     * -1 after an error. After 0 or -1 the plugin holds no resources, because the runtime does not call close(). */
    int (*open)(void *self);
    /* Waits up to timeout_ms for frames and gives each one to submit(). Returns 0, also when no frame came, or -1 when
     * the device failed. It must wait and not return at once, because the runtime calls it in a loop. */
    int (*read)(void *self, uint32_t timeout_ms);
    /* Stops the stream and closes the device. The runtime calls it one time after each open() that returned 1. */
    void (*close)(void *self);
    /* Frees the instance. */
    void (*destroy)(void *self);
} babble_source_v1;

/* A plugin exports only this function, which the runtime calls one time after dlopen. */
typedef const babble_source_v1 *(*babble_source_plugin_v1_fn)(void);
#define BABBLE_SOURCE_PLUGIN_ENTRY "babble_source_plugin_v1"

#ifdef __cplusplus
}
#endif

#endif
