#pragma once

#include "core/plugin_library.h"
#include "model/executorch_runner.h"
#include "model/pipeline.h"

#include <babble/model_plugin.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace babble {

// Pipeline type "plugin" loads a tracking model from a shared library through the C ABI in babble/model_plugin.h.
// The plugin prepares the images and the values, and this class runs its .pte models and publishes its signals.
class PluginPipeline : public PipelineBase {
public:
    PluginPipeline(const nlohmann::json &cfg, PipelineDeps deps);
    ~PluginPipeline() override;
    bool init() override;

private:
    struct Model;

    void process(const StereoFrame &frames) override;
    std::vector<std::pair<SignalId, Signal>> neutral(uint64_t now_ns) const override;
    void reset_session() override { reset_pending_ = true; }

    // The callbacks of the host table, where ctx is this.
    static void host_log(void *ctx, int level, const char *message);
    static const char *host_state_dir(void *ctx);
    static uint32_t host_add_signal(void *ctx, const char *name, float neutral);
    static void host_publish(void *ctx, const uint32_t *ids, const float *values, uint32_t n);
    static babble_model_v1 *host_model_load(void *ctx, const char *path);
    static uint32_t host_model_inputs(void *ctx, const babble_model_v1 *model);
    static uint32_t host_model_outputs(void *ctx, const babble_model_v1 *model);
    static int host_model_input(void *ctx, const babble_model_v1 *model, uint32_t index, babble_tensor_v1 *out);
    static int host_model_output(void *ctx, const babble_model_v1 *model, uint32_t index, babble_tensor_v1 *out);
    static int host_model_run(void *ctx, babble_model_v1 *model, const float *const *inputs, float *const *outputs);

    // The library must be the last member that is destroyed, because the plugin code is in it.
    PluginLibrary library_;
    babble_model_host_v1 host_{};
    const babble_model_api_v1 *api_ = nullptr;
    void *instance_ = nullptr;
    std::string state_dir_;

    struct PluginSignal {
        SignalId id;
        float neutral;
    };
    std::vector<PluginSignal> signals_;   // The index is the id that the plugin has. It is fixed after create().
    std::vector<std::unique_ptr<Model>> models_;
    std::vector<std::pair<SignalId, Signal>> updates_;
    uint64_t frame_ns_ = 0;    // The capture time of the frame in process().
    uint64_t run_ns_ = 0;      // The time in model_run() for the frame in process().
    std::string create_error_; // The last error line of the plugin from create().
    bool creating_ = false;    // True only while create() runs.
    std::atomic<bool> reset_pending_{false};
};

}
