// A model plugin for the tests. It publishes the first pixel of each view, the number of resets, the number of frames
// since the last reset, and the first output of the model in its config.
#include <babble/model_plugin.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct Model {
    const babble_model_host_v1 *host = nullptr;
    uint32_t left = 0, right = 0, resets = 0, frames = 0, output = 0, late = 0;
    int reset_count = 0, frame_count = 0;
    babble_model_v1 *model = nullptr;
    std::vector<std::vector<float>> in, out;
};

void *create(const babble_model_host_v1 *host, const char *, const char *config) {
    auto *m = new Model;
    m->host = host;
    void *ctx = host->ctx;
    m->left = host->add_signal(ctx, "jawOpen", 0.0f);
    m->right = host->add_signal(ctx, "jawLeft", 0.25f);
    m->resets = host->add_signal(ctx, "resets", 0.0f);
    m->frames = host->add_signal(ctx, "frames", 0.0f);
    m->output = host->add_signal(ctx, "output", 0.0f);
    const bool bad = host->add_signal(ctx, "jawOpen", 0.0f) != m->left || host->add_signal(ctx, "", 0.0f) != UINT32_MAX ||
                     host->model_load(ctx, "missing.pte") != nullptr;
    const std::string c = config;
    if (const size_t at = c.find("\"model\":\""); at != std::string::npos) {
        const size_t begin = at + 9;
        m->model = host->model_load(ctx, c.substr(begin, c.find('"', begin) - begin).c_str());
        babble_tensor_v1 t;
        for (uint32_t i = 0; m->model && host->model_input(ctx, m->model, i, &t) == 0; i++)
            m->in.emplace_back(t.elements, 0.5f);
        for (uint32_t i = 0; m->model && host->model_output(ctx, m->model, i, &t) == 0; i++)
            m->out.emplace_back(t.elements, NAN);
        if (!m->model || m->in.size() != host->model_inputs(ctx, m->model) ||
            m->out.size() != host->model_outputs(ctx, m->model) || m->in.empty() || m->out.empty()) {
            delete m;
            return nullptr;
        }
    }
    if (bad || strstr(config, "refuse")) {
        delete m;
        return nullptr;
    }
    return m;
}

void process(void *self, const babble_frame_v1 *f) {
    auto *m = static_cast<Model *>(self);
    void *ctx = m->host->ctx;
    float output = NAN;   // The runtime drops a value that is not finite.
    if (m->model) {
        std::vector<const float *> in;
        std::vector<float *> out;
        for (auto &t : m->in)
            in.push_back(t.data());
        for (auto &t : m->out)
            out.push_back(t.data());
        if (m->host->model_run(ctx, m->model, in.data(), out.data()) == 0)
            output = m->out[0][0];
    }
    m->late = m->host->add_signal(ctx, "late", 0.0f);   // This must fail after create().
    const uint32_t ids[] = {m->left, m->right, m->resets, m->frames, m->output, m->late, 1000};
    const float values[] = {f->left.data[0] / 100.0f, f->right.data ? f->right.data[0] / 100.0f : -1.0f,
                            float(m->reset_count), float(++m->frame_count), output, 1.0f, 1.0f};
    m->host->publish(ctx, ids, values, 7);
}

void reset(void *self) {
    auto *m = static_cast<Model *>(self);
    m->reset_count++;
    m->frame_count = 0;
}
void destroy(void *self) { delete static_cast<Model *>(self); }

const babble_model_api_v1 kPlugin = {BABBLE_MODEL_ABI, "test_model", "1", create, process, reset, destroy};
}

extern "C" BABBLE_PLUGIN_EXPORT const babble_model_api_v1 *babble_model_plugin_v1(void) { return &kPlugin; }
