/* This plain C header is the ABI (version 1) for a model plugin,
 * which is a shared library that turns camera frames into tracked values.
 *
 * The runtime owns the thread, runs .pte models for the plugin, and publishes the neutral values when the headset is
 * off or the user turns tracking off. */
#ifndef BABBLE_MODEL_PLUGIN_H
#define BABBLE_MODEL_PLUGIN_H

#include <babble/plugin_common.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BABBLE_MODEL_ABI 1
#define BABBLE_MAX_DIMS 8

/* The frame that process() gets. The pixels are valid only until process() returns. */
typedef struct babble_frame_v1 {
    babble_image_v1 left;  /* The left view, or the only view of a camera with one view. */
    babble_image_v1 right; /* The right view, with data NULL for a camera with one view. */
    uint64_t capture_ns;   /* The CLOCK_MONOTONIC time of the frame. */
} babble_frame_v1;

/* A model that the runtime loaded for the plugin. */
typedef struct babble_model_v1 babble_model_v1;

/* The shape of one input or output tensor of a model. */
typedef struct babble_tensor_v1 {
    uint32_t dims;                  /* The number of values in shape. */
    int64_t shape[BABBLE_MAX_DIMS];
    uint64_t elements;              /* The product of the shape. */
} babble_tensor_v1;

/* The runtime gives this function table to a plugin, and it stays valid until destroy() returns.
 * Give ctx back in each call. */
typedef struct babble_model_host_v1 {
    uint32_t abi; /* The value is BABBLE_MODEL_ABI. */
    void *ctx;

    /* Writes a line to the runtime log. You can call it from any thread. */
    void (*log)(void *ctx, int level, const char *message);
    /* Returns a writable directory for the persistent files of this plugin. */
    const char *(*state_dir)(void *ctx);

    /* Registers a tracked value and returns its id, or UINT32_MAX for a bad name. Call it only from create().
     * The runtime publishes the neutral value when tracking stops. */
    uint32_t (*add_signal)(void *ctx, const char *name, float neutral);
    /* Publishes n values, all in one update. Call it only from process(). A value that is not finite is dropped. */
    void (*publish)(void *ctx, const uint32_t *ids, const float *values, uint32_t n);

    /* Loads an ExecuTorch .pte model, or logs the cause and returns NULL. Call it only from create(). A relative path
     * starts at the directory of the plugin library, and "~/" is the home directory. The runtime frees the model. */
    babble_model_v1 *(*model_load)(void *ctx, const char *path);
    /* Returns the number of input or output tensors. */
    uint32_t (*model_inputs)(void *ctx, const babble_model_v1 *model);
    uint32_t (*model_outputs)(void *ctx, const babble_model_v1 *model);
    /* Writes the shape of a tensor to out and returns 0, or returns -1 for a bad index. */
    int (*model_input)(void *ctx, const babble_model_v1 *model, uint32_t index, babble_tensor_v1 *out);
    int (*model_output)(void *ctx, const babble_model_v1 *model, uint32_t index, babble_tensor_v1 *out);
    /* Runs the model and returns 0 on success. Each pointer is a float array with the elements of its tensor, and the
     * runtime converts them if the model uses another type. Call it only from create() and process(). */
    int (*model_run)(void *ctx, babble_model_v1 *model, const float *const *inputs, float *const *outputs);
} babble_model_host_v1;

/* A plugin gives this function table to the runtime. No function can throw a C++ exception into the runtime.
 * The runtime calls create() and destroy() on its main thread, and the other functions on one thread. */
typedef struct babble_model_api_v1 {
    uint32_t abi;        /* The value is BABBLE_MODEL_ABI. */
    const char *name;    /* A short identifier, for example "my_model". */
    const char *version; /* The runtime writes this free-form text to the log at load. */

    /* Loads the models and registers the signals, or logs the cause and returns NULL on failure. config_json is the
     * "config" object of the pipeline. */
    void *(*create)(const babble_model_host_v1 *host, const char *instance, const char *config_json);
    /* Handles one frame. The runtime skips frames that arrive while it runs, so it always gets the newest frame. */
    void (*process)(void *self, const babble_frame_v1 *frame);
    /* Forgets the state of the last session, such as filters and calibration. The runtime calls it before the first
     * frame after the headset was off or tracking was off. It can be NULL. */
    void (*reset)(void *self);
    /* Frees the instance. */
    void (*destroy)(void *self);
} babble_model_api_v1;

/* A plugin exports only this function, which the runtime calls one time after dlopen. */
typedef const babble_model_api_v1 *(*babble_model_plugin_v1_fn)(void);
#define BABBLE_MODEL_PLUGIN_ENTRY "babble_model_plugin_v1"

#ifdef __cplusplus
}
#endif

#endif
