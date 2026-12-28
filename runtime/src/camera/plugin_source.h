#pragma once

#include "camera/tracking_source.h"
#include "core/metrics.h"
#include "core/plugin_library.h"
#include "core/threading.h"
#include "frame/frame_pool.h"
#include "frame/rate_limiter.h"

#include <babble/source_plugin.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace babble {

// Source type "plugin" loads a camera module from a shared library through the C ABI in babble/source_plugin.h.
// This class owns the capture thread, the retries and the pauses, and the plugin only opens and reads its device.
class PluginSource : public ITrackingSource {
public:
    enum class State { Disabled, Waiting, Running, Stopping, Backoff, Paused, Refused };

    PluginSource(const nlohmann::json &cfg, SourceDeps deps);
    ~PluginSource() override;
    // Loads the library and makes the plugin instance. A false return value means that the source cannot run.
    bool init();

    void tick(uint64_t now_ns) override;
    // The option "config" gives the plugin a new config object. The next ticks close the device, make the instance
    // again and open the device.
    bool set_option(const std::string &key, const nlohmann::json &value) override;
    void shutdown() override;
    void set_process_fps(double fps) override;
    void set_tracking(bool on) override;
    bool tracking() const override { return tracking_; }
    void set_frame_tap(IFrameTap *tap) override { tap_.store(tap); }
    bool streaming() const override { return state_ == State::Running && frames_in_run_ > 0; }
    SourceActivity activity() const override;
    const char *state_name() const override;
    const std::string &last_error() const override { return last_error_; }

private:
    enum class Result { Stopped, NotFound, Failed };

    // The callbacks of the host table, where ctx is this.
    static void host_log(void *ctx, int level, const char *message);
    static const char *host_state_dir(void *ctx);
    static int host_stopping(void *ctx);
    static void host_submit(void *ctx, const babble_image_v1 *left, const babble_image_v1 *right, uint64_t capture_ns);

    // Makes the plugin instance from the config, or sets last_error_ and returns false.
    bool make_instance();
    void apply_config();     // Call this only while no capture thread runs.
    void begin();
    void run();              // The capture thread.
    Result capture();
    void finish(uint64_t now_ns);   // The main thread calls this after the capture thread is done.
    void set_thread_error(const std::string &text);
    FramePtr copy_view(const babble_image_v1 &img, FrameOrigin origin, uint64_t capture_ns, uint64_t now_ns);

    // The library must be the last member that is destroyed, because the plugin code is in it.
    PluginLibrary library_;
    std::string name_;
    nlohmann::json cfg_;
    ThreadSpec thread_spec_;
    LatestSlot<StereoFrame> &out_;
    StatsRegistry &stats_;
    const SteamVrClient *steamvr_ = nullptr;
    bool pause_when_absent_ = true, tracking_ = true;   // Only the main thread uses these.
    uint64_t no_frames_ns_ = 0;
    std::string state_dir_;

    babble_source_host_v1 host_{};
    const babble_source_v1 *api_ = nullptr;
    void *instance_ = nullptr;

    std::thread thread_;
    std::atomic<bool> stop_{false}, done_{false};
    std::atomic<uint64_t> frames_in_run_{0};
    Result result_ = Result::Stopped;   // The capture thread writes this before it sets done_.
    std::mutex error_mutex_;
    std::string thread_error_;          // Lock error_mutex_ to use this.

    // Only the capture thread uses these.
    std::shared_ptr<FramePool> pool_;
    uint64_t last_frame_ns_ = 0;
    uint32_t seq_ = 0;
    bool warned_image_ = false;

    RateLimiter limiter_;
    std::atomic<IFrameTap *> tap_{nullptr};

    State state_ = State::Disabled;
    uint64_t started_ns_ = 0, retry_at_ns_ = 0, backoff_ns_ = 0, backoff_min_ns_ = 0, backoff_max_ns_ = 0;
    std::string last_error_;
    bool logged_waiting_ = false;
    bool new_config_ = false;   // True if the instance does not have the last config yet.

    RateStat frames_, processed_;
    Counter restarts_, pool_exhausted_;
};

}
