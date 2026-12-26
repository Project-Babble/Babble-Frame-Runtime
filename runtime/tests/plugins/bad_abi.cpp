// These plugins use a future ABI version, so the runtime must refuse them.
#include <babble/model_plugin.h>
#include <babble/output_plugin.h>
#include <babble/source_plugin.h>

namespace {
void *create(const babble_host_v1 *, const char *, const char *) { return nullptr; }
int start(void *) { return 0; }
void stop(void *) {}
void destroy(void *) {}
const babble_output_v1 kPlugin = {BABBLE_OUTPUT_ABI + 1, "bad_abi", "0", create, start, stop, destroy};

void *create_source(const babble_source_host_v1 *, const char *, const char *) { return nullptr; }
int read(void *, uint32_t) { return 0; }
const babble_source_v1 kSource = {BABBLE_SOURCE_ABI + 1, "bad_abi", "0", create_source, start, read, stop, destroy};

void *create_model(const babble_model_host_v1 *, const char *, const char *) { return nullptr; }
void process(void *, const babble_frame_v1 *) {}
const babble_model_api_v1 kModel = {BABBLE_MODEL_ABI + 1, "bad_abi", "0", create_model, process, stop, destroy};
}

extern "C" BABBLE_PLUGIN_EXPORT const babble_output_v1 *babble_output_plugin_v1(void) { return &kPlugin; }
extern "C" BABBLE_PLUGIN_EXPORT const babble_source_v1 *babble_source_plugin_v1(void) { return &kSource; }
extern "C" BABBLE_PLUGIN_EXPORT const babble_model_api_v1 *babble_model_plugin_v1(void) { return &kModel; }
