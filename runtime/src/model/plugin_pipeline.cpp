#include "model/plugin_pipeline.h"

#include "core/clock.h"
#include "core/log.h"
#include "core/paths.h"
#include "model/half.h"

#include <algorithm>
#include <cmath>

namespace {
const babble::log::Logger LOG("pipeline");
}

namespace babble {

struct PluginPipeline::Model {
    ExecuTorchRunner runner;
    std::vector<std::vector<uint16_t>> half_in, half_out;   // The buffers for the f16 tensors.
    std::vector<TensorView> in, out;
};

namespace {

bool usable(std::span<const TensorSpec> specs) {
    return std::all_of(specs.begin(), specs.end(), [](const TensorSpec &s) {
        return s.dtype != DType::U8 && s.shape.size() <= BABBLE_MAX_DIMS;
    });
}

int describe(std::span<const TensorSpec> specs, uint32_t index, babble_tensor_v1 *out) {
    if (index >= specs.size() || !out)
        return -1;
    *out = {};
    out->dims = uint32_t(specs[index].shape.size());
    std::copy(specs[index].shape.begin(), specs[index].shape.end(), out->shape);
    out->elements = specs[index].elements();
    return 0;
}

babble_image_v1 view_of(const FramePtr &f) {
    return f ? babble_image_v1{f->data, f->width, f->height, f->stride ? f->stride : f->width} : babble_image_v1{};
}

}

PluginPipeline::PluginPipeline(const nlohmann::json &cfg, PipelineDeps deps)
    : PipelineBase(cfg, std::move(deps), "infM") {}

PluginPipeline::~PluginPipeline() {
    stop();   // The pipeline thread must not run plugin code after this.
    if (instance_)
        api_->destroy(instance_);
}

bool PluginPipeline::init() {
    if (!bind_input())
        return false;
    std::string error;
    set_plugin_error("pipeline", name_, "");
    void *fn = library_.open(cfg_.value("library", ""), BABBLE_MODEL_PLUGIN_ENTRY, &error);
    if (!fn) {
        set_plugin_error("pipeline", name_, error);
        LOG.error("pipeline %s: %s", name_.c_str(), error.c_str());
        return false;
    }
    api_ = reinterpret_cast<babble_model_plugin_v1_fn>(fn)();
    if (!api_ || api_->abi != BABBLE_MODEL_ABI || !api_->create || !api_->process || !api_->destroy) {
        LOG.error("pipeline %s: %s is not an ABI %d model plugin", name_.c_str(), library_.path().c_str(),
                  BABBLE_MODEL_ABI);
        set_plugin_error("pipeline", name_, "Made for another version of Babble");
        return false;
    }
    state_dir_ = make_plugin_state_dir("pipeline", name_);
    host_ = {BABBLE_MODEL_ABI,  this,          host_log,          host_state_dir,     host_add_signal,
             host_publish,      host_model_load, host_model_inputs, host_model_outputs, host_model_input,
             host_model_output, host_model_run};
    const std::string config = cfg_.value("config", nlohmann::json::object()).dump();
    creating_ = true;
    instance_ = api_->create(&host_, name_.c_str(), config.c_str());
    creating_ = false;
    if (!instance_) {
        LOG.error("pipeline %s: plugin %s did not start", name_.c_str(), api_->name ? api_->name : "?");
        set_plugin_error("pipeline", name_, create_error_.empty() ? "The model part did not start" : create_error_);
        return false;
    }
    LOG.info("pipeline %s: plugin %s %s loaded from %s, %zu signals from source %s", name_.c_str(),
             api_->name ? api_->name : "?", api_->version ? api_->version : "", library_.path().c_str(),
             signals_.size(), source_.c_str());
    return true;
}

void PluginPipeline::process(const StereoFrame &sf) {
    if (!sf.left || held())   // A held plugin gets no frames, so its reset comes right before the next session.
        return;
    if (reset_pending_.exchange(false) && api_->reset)
        api_->reset(instance_);
    const babble_frame_v1 frame{view_of(sf.left), view_of(sf.right), sf.capture_ns};
    frame_ns_ = sf.capture_ns;
    run_ns_ = 0;
    const uint64_t t0 = mono_ns();
    api_->process(instance_, &frame);
    // The time outside the models is the image preparation and the work on the values.
    preprocess_.add(mono_ns() - t0 - run_ns_);
    inference_.add(run_ns_);
}

std::vector<std::pair<SignalId, Signal>> PluginPipeline::neutral(uint64_t now) const {
    std::vector<std::pair<SignalId, Signal>> updates;
    for (const auto &s : signals_)
        updates.emplace_back(s.id, Signal{s.neutral, 0.0f, now});
    return updates;
}

void PluginPipeline::host_log(void *ctx, int level, const char *message) {
    auto *self = static_cast<PluginPipeline *>(ctx);
    if (self->creating_ && level == BABBLE_LOG_ERROR)
        self->create_error_ = message ? message : "";
    log_plugin_line(self->name_, level, message);
}

const char *PluginPipeline::host_state_dir(void *ctx) { return static_cast<PluginPipeline *>(ctx)->state_dir_.c_str(); }

uint32_t PluginPipeline::host_add_signal(void *ctx, const char *name, float neutral) {
    auto *self = static_cast<PluginPipeline *>(ctx);
    if (!self->creating_ || !name || !*name || !std::isfinite(neutral)) {
        LOG.error("pipeline %s: the plugin added a signal with a bad name or neutral value, or after create()",
                  self->name_.c_str());
        return UINT32_MAX;
    }
    const SignalId id = self->deps_.state.add_signal(name);
    for (size_t i = 0; i < self->signals_.size(); i++)
        if (self->signals_[i].id == id)
            return uint32_t(i);
    self->signals_.push_back({id, neutral});
    return uint32_t(self->signals_.size() - 1);
}

void PluginPipeline::host_publish(void *ctx, const uint32_t *ids, const float *values, uint32_t n) {
    auto *self = static_cast<PluginPipeline *>(ctx);
    self->updates_.clear();
    for (uint32_t i = 0; i < n; i++)
        if (ids[i] < self->signals_.size() && std::isfinite(values[i]))
            self->updates_.emplace_back(self->signals_[ids[i]].id, Signal{values[i], 1.0f, self->frame_ns_});
    if (!self->updates_.empty())
        self->publish(self->updates_);
}

babble_model_v1 *PluginPipeline::host_model_load(void *ctx, const char *path) {
    auto *self = static_cast<PluginPipeline *>(ctx);
    if (!self->creating_ || !path || !*path) {
        LOG.error("pipeline %s: the plugin loaded a model without a path, or after create()", self->name_.c_str());
        return nullptr;
    }
    std::filesystem::path file = paths::expand_home(path);
    if (file.is_relative())
        file = self->library_.path().parent_path() / file;
    auto m = std::make_unique<Model>();
    if (!m->runner.load(file))
        return nullptr;
    const auto in = m->runner.inputs(), out = m->runner.outputs();
    if (!usable(in) || !usable(out)) {
        LOG.error("pipeline %s: %s has a tensor that is not a float tensor with up to %d dimensions",
                  self->name_.c_str(), file.c_str(), BABBLE_MAX_DIMS);
        return nullptr;
    }
    auto prepare = [](std::span<const TensorSpec> specs, std::vector<std::vector<uint16_t>> &half,
                      std::vector<TensorView> &views) {
        half.resize(specs.size());
        for (size_t i = 0; i < specs.size(); i++) {
            if (specs[i].dtype == DType::F16)
                half[i].resize(specs[i].elements());
            views.push_back({half[i].data(), &specs[i]});
        }
    };
    prepare(in, m->half_in, m->in);
    prepare(out, m->half_out, m->out);
    self->models_.push_back(std::move(m));
    return reinterpret_cast<babble_model_v1 *>(self->models_.back().get());
}

uint32_t PluginPipeline::host_model_inputs(void *, const babble_model_v1 *model) {
    return model ? uint32_t(reinterpret_cast<const Model *>(model)->in.size()) : 0;
}

uint32_t PluginPipeline::host_model_outputs(void *, const babble_model_v1 *model) {
    return model ? uint32_t(reinterpret_cast<const Model *>(model)->out.size()) : 0;
}

int PluginPipeline::host_model_input(void *, const babble_model_v1 *model, uint32_t index, babble_tensor_v1 *out) {
    return model ? describe(reinterpret_cast<const Model *>(model)->runner.inputs(), index, out) : -1;
}

int PluginPipeline::host_model_output(void *, const babble_model_v1 *model, uint32_t index, babble_tensor_v1 *out) {
    return model ? describe(reinterpret_cast<const Model *>(model)->runner.outputs(), index, out) : -1;
}

int PluginPipeline::host_model_run(void *ctx, babble_model_v1 *model, const float *const *inputs,
                                   float *const *outputs) {
    auto *self = static_cast<PluginPipeline *>(ctx);
    if (!model || !inputs || !outputs)
        return -1;
    const uint64_t t0 = mono_ns();
    auto &m = *reinterpret_cast<Model *>(model);
    for (size_t i = 0; i < m.in.size(); i++) {
        if (m.half_in[i].empty())
            m.in[i].data = const_cast<float *>(inputs[i]);
        else
            to_half(inputs[i], m.half_in[i].data(), m.half_in[i].size());
    }
    for (size_t i = 0; i < m.out.size(); i++)
        if (m.half_out[i].empty())
            m.out[i].data = outputs[i];
    const bool ok = m.runner.run(m.in, m.out);
    if (ok)
        for (size_t i = 0; i < m.out.size(); i++)
            if (!m.half_out[i].empty())
                from_half(m.half_out[i].data(), outputs[i], m.half_out[i].size());
    self->run_ns_ += mono_ns() - t0;
    return ok ? 0 : -1;
}

}
