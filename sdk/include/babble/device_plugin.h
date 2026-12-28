/* This plain C header is the ABI (version 1) for the device list of a source plugin.
 *
 * It is optional. A source plugin that exports this function too can tell the runtime which devices it can use, for
 * example the wireless cameras in the network. The user then picks one in the Babble tab. The plugin.json of the
 * plugin needs an option of the kind "device", which gets the choice of the user. */
#ifndef BABBLE_DEVICE_PLUGIN_H
#define BABBLE_DEVICE_PLUGIN_H

#include <babble/plugin_common.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BABBLE_DEVICES_ABI 1

/* One device that the plugin found. The runtime copies the text, which is UTF-8 with 200 bytes at most. */
typedef struct babble_device_v1 {
    const char *id;     /* The value that the option gets. It must stay the same, so do not use an address that changes. */
    const char *label;  /* The name that the user sees, or NULL to show the id. */
    const char *detail; /* More text for the user, such as the address, or NULL. */
} babble_device_v1;

/* The runtime gives this function table to find(), and it is valid until find() returns. Give ctx back in each call.
 * You can call the functions from any thread. */
typedef struct babble_devices_host_v1 {
    uint32_t abi; /* The value is BABBLE_DEVICES_ABI. */
    void *ctx;

    /* Writes a line to the runtime log. The Babble tab shows the last BABBLE_LOG_ERROR line if find() returns -1. */
    void (*log)(void *ctx, int level, const char *message);
    /* Returns 1 when find() must return now, because its time is over or the runtime stops. */
    int (*stopping)(void *ctx);
    /* Adds a device to the list of the user at once. A second call with the same id changes the text of that device. */
    void (*found)(void *ctx, const babble_device_v1 *device);
} babble_devices_host_v1;

/* A plugin gives this function table to the runtime. No function can throw a C++ exception into the runtime. */
typedef struct babble_devices_v1 {
    uint32_t abi; /* The value is BABBLE_DEVICES_ABI. */

    /* Looks for devices for timeout_ms at most, and gives each one to found(). Returns 0, also when there is no device,
     * or -1 after an error. config_json has the settings of the plugin.
     *
     * The runtime calls it on its own thread when the user opens the list or presses Scan. A source instance can run at
     * the same time or not at all, so do not use the data of an instance without a lock. Join all threads that you
     * start before you return, because the runtime can unload the library then. */
    int (*find)(const babble_devices_host_v1 *host, const char *config_json, uint32_t timeout_ms);
} babble_devices_v1;

/* The library of the source plugin exports this function next to babble_source_plugin_v1. */
typedef const babble_devices_v1 *(*babble_devices_plugin_v1_fn)(void);
#define BABBLE_DEVICES_PLUGIN_ENTRY "babble_devices_plugin_v1"

#ifdef __cplusplus
}
#endif

#endif
