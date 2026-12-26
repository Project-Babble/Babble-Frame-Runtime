// Tests of the source plugins and the model plugins.
#include <doctest/doctest.h>

#include "camera/tracking_source.h"
#include "core/clock.h"
#include "core/metrics.h"
#include "core/plugin_library.h"
#include "model/pipeline.h"
#include "sink/sink.h"
#include "state/expression_state.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <thread>

#include <unistd.h>

using namespace babble;
using json = nlohmann::json;

namespace {

const json kThreads = json::object();

struct SourceRig {
    LatestSlot<StereoFrame> slot;
    StatsRegistry stats;
    std::unique_ptr<ITrackingSource> src;

    explicit SourceRig(const std::string &mode, json extra = json::object()) {
        json cfg{{"type", "plugin"},
                 {"library", BABBLE_TEST_SOURCE_PLUGIN},
                 {"config", {{"mode", mode}}},
                 {"reopen_backoff_ms", {{"min", 20}, {"max", 40}}}};
        cfg.update(extra);
        src = make_tracking_source(cfg, SourceDeps{"face", kThreads, slot, stats, nullptr});
    }
    // Ticks the source as the main loop does, until the condition is true or 5 s passed.
    bool until(const std::function<bool()> &done) {
        for (int i = 0; i < 1000; i++) {
            src->tick(mono_ns());
            if (done())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    bool until(const std::string &state) {
        return until([&] { return state == src->state_name(); });
    }
};

struct PipelineRig {
    ExpressionState state;
    StatsRegistry stats;
    LatestSlot<StereoFrame> slot;
    std::vector<uint8_t> left = std::vector<uint8_t>(16, 30), right = std::vector<uint8_t>(16, 60);
    std::unique_ptr<IPipeline> pipe;

    explicit PipelineRig(json config = json::object(), const std::string &library = BABBLE_TEST_MODEL_PLUGIN) {
        pipe = make_pipeline({{"type", "plugin"}, {"library", library}, {"from", "face"}, {"config", config}},
                             PipelineDeps{"face", kThreads, [&](const std::string &) { return &slot; }, state, stats, {}, {}});
    }
    FramePtr frame(const std::vector<uint8_t> &px) {
        auto f = std::make_shared<Frame>();
        f->data = px.data();
        f->width = f->height = f->stride = 4;
        f->size = px.size();
        return f;
    }
    // Gives one frame to the running pipeline and waits until it is done.
    void feed(bool stereo = true) {
        const uint64_t before = pipe->processed();
        slot.put({frame(left), stereo ? frame(right) : nullptr, mono_ns(), 0});
        for (int i = 0; i < 1000 && pipe->processed() == before; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(pipe->processed() > before);
    }
    std::map<std::string, float> values() const {
        std::map<std::string, float> out;
        const auto s = state.snapshot();
        for (size_t i = 0; i < s.names.size(); i++)
            out[s.names[i]] = s.signals[i].value;
        return out;
    }
};

}

TEST_CASE("a source plugin delivers both views without the row padding") {
    SourceRig rig("ok");
    REQUIRE(rig.src);
    CHECK(std::string(rig.src->state_name()) == "Waiting");
    REQUIRE(rig.until("Streaming"));
    CHECK(rig.src->activity() == SourceActivity::Streaming);
    const auto sf = rig.slot.wait_take(std::chrono::seconds(2));
    REQUIRE(sf);
    REQUIRE(sf->left);
    REQUIRE(sf->right);
    CHECK(sf->left->origin == FrameOrigin::Face);
    CHECK(sf->right->origin == FrameOrigin::FaceR);
    CHECK(sf->capture_ns > 0);
    CHECK(sf->capture_ns <= mono_ns());
    for (const auto &[f, first] : {std::pair{sf->left, 10}, std::pair{sf->right, 20}}) {
        CHECK(f->width == 4);
        CHECK(f->stride == 4);
        CHECK(f->size == 16);
        CHECK(int(f->data[0]) == first);
        CHECK(int(f->data[7]) == first + 1);
        CHECK(int(f->data[15]) == first + 3);
    }
    CHECK(rig.stats.render().find("\"face.fps\"") != std::string::npos);
    rig.src.reset();
    CHECK(rig.stats.render().find("face.") == std::string::npos);
    CHECK(int(sf->left->data[0]) == 10);   // A frame in use stays valid after the source is gone.
}

TEST_CASE("a source plugin can have one view") {
    SourceRig rig("mono");
    REQUIRE(rig.src);
    REQUIRE(rig.until("Streaming"));
    const auto sf = rig.slot.wait_take(std::chrono::seconds(2));
    REQUIRE(sf);
    CHECK(sf->left);
    CHECK_FALSE(sf->right);
}

TEST_CASE("turning tracking off closes the plugin device and turning it on opens it again") {
    SourceRig rig("ok");
    REQUIRE(rig.src);
    REQUIRE(rig.until("Streaming"));
    rig.src->set_tracking(false);
    REQUIRE(rig.until("Paused"));
    CHECK(rig.src->activity() == SourceActivity::Off);
    CHECK_FALSE(rig.src->streaming());
    rig.src->set_tracking(true);
    CHECK(rig.until("Streaming"));
}

TEST_CASE("a source that starts with tracking off does not open the device") {
    SourceRig rig("ok", {{"tracking", false}});
    REQUIRE(rig.src);
    REQUIRE(rig.until("Paused"));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    rig.src->tick(mono_ns());
    CHECK(std::string(rig.src->state_name()) == "Paused");
}

TEST_CASE("a source plugin without its device waits, and a failure is tried again") {
    SourceRig absent("absent");
    REQUIRE(absent.src);
    REQUIRE(absent.until([&] { return !absent.src->last_error().empty(); }));
    CHECK(std::string(absent.src->state_name()) == "Waiting");
    CHECK(absent.src->activity() == SourceActivity::Starting);
    for (int i = 0; i < 300; i++) {   // The state does not change while the source looks again each second.
        absent.src->tick(mono_ns());
        REQUIRE(std::string(absent.src->state_name()) == "Waiting");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    SourceRig open_error("open_error");
    REQUIRE(open_error.src);
    REQUIRE(open_error.until("Backoff"));
    CHECK(open_error.src->activity() == SourceActivity::Fault);
    CHECK(open_error.src->last_error() == "test open error");
    CHECK(open_error.until([&] { return json::parse(open_error.stats.render()).at("face.restarts") >= 3; }));

    SourceRig read_error("read_error");
    REQUIRE(read_error.src);
    REQUIRE(read_error.until("Backoff"));
    CHECK(read_error.src->last_error() == "test read error");
}

TEST_CASE("a source plugin that gives no usable frames fails") {
    for (const char *mode : {"silent", "bad_frame"}) {
        SourceRig rig(mode, {{"no_frames_timeout_ms", 50}});
        REQUIRE(rig.src);
        REQUIRE(rig.until("Backoff"));
        CHECK(rig.src->last_error() == "no frames for 50 ms");
    }
}

TEST_CASE("source plugins that cannot load are refused") {
    CHECK_FALSE(SourceRig("refuse").src);
    CHECK_FALSE(SourceRig("ok", {{"library", ""}}).src);
    CHECK_FALSE(SourceRig("ok", {{"library", "/nonexistent/libnothing.so"}}).src);
    CHECK_FALSE(SourceRig("ok", {{"library", BABBLE_BAD_ABI_PLUGIN}}).src);
    CHECK_FALSE(SourceRig("ok", {{"library", BABBLE_TEST_MODEL_PLUGIN}}).src);   // This is another kind of plugin.
    SourceRig disabled("ok", {{"library", "/nonexistent/libnothing.so"}, {"enabled", false}});
    REQUIRE(disabled.src);
    CHECK(std::string(disabled.src->state_name()) == "Disabled");
}

TEST_CASE("a model plugin gets the frames and publishes its signals") {
    PipelineRig rig;
    REQUIRE(rig.pipe->init());
    rig.pipe->start();
    rig.feed();
    auto v = rig.values();
    CHECK(v["jawOpen"] == doctest::Approx(0.3f));
    CHECK(v["jawLeft"] == doctest::Approx(0.6f));
    CHECK(v["output"] == 0.0f);          // The plugin gave NaN.
    CHECK_FALSE(v.count("late"));        // Signals are only for create().
    rig.feed(false);
    CHECK(rig.values()["jawLeft"] == -1.0f);   // There is no right view.

    rig.pipe->on_presence(false);
    CHECK(rig.values()["jawOpen"] == 0.0f);
    CHECK(rig.values()["jawLeft"] == 0.25f);   // This is the neutral value of the plugin.
    rig.feed();
    CHECK(rig.values()["jawOpen"] == 0.0f);    // The values stay neutral while the headset is off.
    rig.pipe->on_presence(true);
    rig.feed();
    CHECK(rig.values()["jawOpen"] == doctest::Approx(0.3f));
    CHECK(rig.values()["resets"] == 1.0f);
    CHECK(rig.values()["frames"] == 1.0f);     // The reset comes after the last frame of the hold.
    rig.pipe->stop();
}

TEST_CASE("a model plugin runs a half-precision model with float values") {
    PipelineRig rig({{"model", BABBLE_TEST_DATA_DIR "/eye_kit_v9_stage1_fp16.pte"}});
    REQUIRE(rig.pipe->init());
    rig.pipe->start();
    rig.feed();
    const float out = rig.values()["output"];
    CHECK(std::isfinite(out));
    CHECK(out != 0.0f);
    rig.pipe->stop();
}

TEST_CASE("model plugins that cannot load are refused") {
    CHECK_FALSE(PipelineRig({{"mode", "refuse"}}).pipe->init());
    CHECK_FALSE(PipelineRig({{"model", "/nonexistent.pte"}}).pipe->init());
    CHECK_FALSE(PipelineRig(json::object(), "").pipe->init());
    CHECK_FALSE(PipelineRig(json::object(), "/nonexistent/libnothing.so").pipe->init());
    CHECK_FALSE(PipelineRig(json::object(), BABBLE_BAD_ABI_PLUGIN).pipe->init());
    CHECK_FALSE(PipelineRig(json::object(), BABBLE_TEST_SOURCE_PLUGIN).pipe->init());
}

TEST_CASE("a bare plugin name uses the folder of the user before the driver folder") {
    CHECK(PluginLibrary::resolve("/a/libx.so") == "/a/libx.so");
    CHECK(PluginLibrary::resolve("libx.so") == "libx.so");
    CHECK(PluginLibrary::resolve("no_such_plugin") == PluginLibrary::driver_dir() / "libno_such_plugin.so");
    // Use an empty data folder, so that the test does not touch the plugins of the user.
    const auto data = std::filesystem::temp_directory_path() / ("babble_plugin_test_" + std::to_string(getpid()));
    const char *old = getenv("XDG_DATA_HOME");
    const std::string saved = old ? old : "";
    setenv("XDG_DATA_HOME", data.c_str(), 1);
    const auto file = PluginLibrary::user_dir() / "libbabble_test_name.so";
    std::filesystem::create_directories(PluginLibrary::user_dir());
    std::ofstream(file) << "x";
    CHECK(PluginLibrary::resolve("babble_test_name") == file);
    std::filesystem::remove_all(data);
    if (old)
        setenv("XDG_DATA_HOME", saved.c_str(), 1);
    else
        unsetenv("XDG_DATA_HOME");
}
