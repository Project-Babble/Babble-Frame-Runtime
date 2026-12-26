// When the headset or the feed is off, PipelineBase publishes neutral values one time, and later
// frames must not overwrite them.
#include <doctest/doctest.h>

#include "core/clock.h"
#include "core/metrics.h"
#include "model/pipeline.h"
#include "state/expression_state.h"
#if BABBLE_FRUNK_MOUTH
#include "model/fusionnet_mouth.h"
#endif

using namespace babble;

namespace {

struct ProbePipeline : PipelineBase {
    ProbePipeline(const nlohmann::json &cfg, PipelineDeps deps) : PipelineBase(cfg, std::move(deps), "infM") {}
    bool init() override {
        if (!bind_input())
            return false;
        id = deps_.state.add_signal("jawOpen");
        return true;
    }
    void process(const StereoFrame &) override { emit(0.8f); }
    std::vector<std::pair<SignalId, Signal>> neutral(uint64_t now) const override { return {{id, {0.0f, 0.0f, now}}}; }
    void reset_session() override { resets++; }
    // Does what process() does at the end of a frame.
    void emit(float v) {
        std::pair<SignalId, Signal> u{id, Signal{v, 1.0f, mono_ns()}};
        publish(std::span(&u, 1));
    }
    SignalId id{};
    int resets = 0;
};

}

TEST_CASE("a held pipeline publishes neutral values once and drops frames until released") {
    const nlohmann::json threads = nlohmann::json::object();
    ExpressionState state;
    StatsRegistry stats;
    LatestSlot<StereoFrame> slot;
    ProbePipeline p({{"from", "cam"}},
                    PipelineDeps{"probe", threads, [&](const std::string &) { return &slot; }, state, stats, {}, {}});
    REQUIRE(p.init());
    auto jaw = [&] { return state.snapshot().signals[p.id].value; };

    p.emit(0.7f);
    CHECK(jaw() == doctest::Approx(0.7f));

    p.on_presence(false);   // The headset is off, so the values are neutral and the pipeline resets.
    CHECK(jaw() == 0.0f);
    CHECK(p.resets == 1);
    p.emit(0.9f);           // The pipeline drops a frame that was in flight.
    CHECK(jaw() == 0.0f);

    p.set_tracking(false);  // The feed also goes off, so the values are neutral again with no problem.
    p.on_presence(true);    // The headset is on again, but the feed is still off.
    p.emit(0.5f);
    CHECK(jaw() == 0.0f);

    p.set_tracking(true);   // Nothing holds the values now.
    p.emit(0.4f);
    CHECK(jaw() == doctest::Approx(0.4f));

    p.on_presence(true);    // The headset is already worn, so there is no change and no reset.
    CHECK(p.resets == 2);
}

TEST_CASE("a pipeline goes neutral when its source stops, but not at a slow camera") {
    const nlohmann::json threads = nlohmann::json::object();
    ExpressionState state;
    StatsRegistry stats;
    LatestSlot<StereoFrame> slot;
    ProbePipeline p({{"from", "cam"}},
                    PipelineDeps{"probe", threads, [&](const std::string &) { return &slot; }, state, stats, {}, {}});
    REQUIRE(p.init());
    auto jaw = [&] { return state.snapshot().signals[p.id].value; };
    auto frame = [&] {
        StereoFrame sf;
        sf.capture_ns = mono_ns();
        slot.put(std::move(sf));
        sleep_ns(50000000);
    };
    p.emit(0.5f);
    p.start();
    sleep_ns(1300000000);
    CHECK(jaw() == doctest::Approx(0.5f));   // There was no frame yet, so nothing stopped.
    frame();
    CHECK(jaw() == doctest::Approx(0.8f));
    sleep_ns(600000000);                     // A short stop changes nothing.
    CHECK(jaw() == doctest::Approx(0.8f));
    frame();
    sleep_ns(1300000000);
    CHECK(jaw() == 0.0f);
    p.on_presence(false);
    frame();                                 // The headset is off, so the frame does not end the neutral values.
    CHECK(jaw() == 0.0f);
    p.on_presence(true);
    frame();
    CHECK(jaw() == doctest::Approx(0.8f));
    CHECK(p.resets == 1);                    // Only the headset resets the session.
    p.stop();
}

TEST_CASE("a pipeline that is off does not publish again when its source stops") {
    const nlohmann::json threads = nlohmann::json::object();
    ExpressionState state;
    StatsRegistry stats;
    LatestSlot<StereoFrame> slots[2];
    auto deps = [&](const char *name, int i) {
        return PipelineDeps{name, threads, [&, i](const std::string &) { return &slots[i]; }, state, stats, {}, {}};
    };
    // The two mouth pipelines write the same signal, and the user changes from the first to the second.
    ProbePipeline first({{"from", "a"}}, deps("first", 0)), second({{"from", "b"}}, deps("second", 1));
    REQUIRE(first.init());
    REQUIRE(second.init());
    first.start();
    StereoFrame f;
    f.capture_ns = mono_ns();
    slots[0].put(std::move(f));
    sleep_ns(100000000);
    first.set_tracking(false);
    second.emit(0.6f);
    sleep_ns(1500000000);
    CHECK(state.snapshot().signals[second.id].value == doctest::Approx(0.6f));
    first.stop();
}

#if BABBLE_FRUNK_MOUTH
TEST_CASE("mouth preprocessing takes frames larger than the default 400x400") {
    const nlohmann::json threads = nlohmann::json::object();
    ExpressionState state;
    StatsRegistry stats;
    LatestSlot<StereoFrame> slot;
    FusionNetMouth p({{"from", "mouth"}, {"model", "fusionnet_int8_xnnpack_qat_linear.pte"}, {"rotate", 90}},
                     PipelineDeps{"mouth", threads, [&](const std::string &) { return &slot; }, state, stats, {},
                                  BABBLE_MODELS_DIR});
    REQUIRE(p.init());
    std::vector<uint8_t> px(512 * 512, 128);
    auto frame = [&] {
        auto f = std::make_shared<Frame>();
        f->width = f->height = f->stride = 512;
        f->data = px.data();
        f->size = px.size();
        return f;
    };
    StereoFrame sf{frame(), frame(), 0, 0};
    std::vector<float> v0(224 * 224), v1(224 * 224);
    p.prepare(sf, v0.data(), v1.data());   // The prepare() call must not write past its 400x400 scratch buffers.
    CHECK(v0[0] >= 0.0f);
    CHECK(v1[224 * 224 - 1] <= 1.0f);
}
#endif
