#pragma once

// Config type `frame_dsp_eye`: the eye camera reader, ported from eyecam's reader
// (https://github.com/sasaken1102r/frameeyeosc, tools/eyecam). It is read-only: it does not write to the dsp_service
// buffer, tests the known ring place before it searches for the frames, and takes the capture time and the camera rate
// from the camera timestamp in each slot header. See docs/eye-tracking.md, "Eye camera source".

#include "camera/eye/dsp_client.h"
#include "camera/eye/scan/dma_arena.h"
#include "camera/eye/scan/eye_ring.h"
#include "camera/eye/scan/slot_watcher.h"
#include "camera/tracking_source.h"
#include "core/metrics.h"
#include "core/threading.h"
#include "frame/frame_pool.h"
#include "frame/mailbox.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace babble {

class ScanEyeSource : public ITrackingSource {
public:
    enum class State { Disabled, Connecting, Running, Backoff, Unavailable, Paused };

    ScanEyeSource(const nlohmann::json &cfg, SourceDeps deps);
    ~ScanEyeSource() override;

    void tick(uint64_t now_ns) override;
    void shutdown() override;
    void set_process_fps(double fps) override;
    void set_tracking(bool on) override;
    bool set_option(const std::string &key, const nlohmann::json &value) override;
    void set_frame_tap(IFrameTap *tap) override { tap_.store(tap); }

    double camera_fps() const override { return camera_fps_.load(std::memory_order_relaxed); }
    bool tracking() const override { return tracking_; }

    bool streaming() const override { return state_ == State::Running && phase_ == Phase::Streaming; }
    SourceActivity activity() const override;
    const char *state_name() const override;
    const std::string &last_error() const override { return last_error_; }

private:
    enum class Phase { Connecting, Searching, Waiting, Streaming };   // What the thread does in State::Running.

    struct Crop {
        uint32_t y = 0, x = 0, h = 0, w = 0;
    };

    void start();
    uint64_t next_backoff() const;
    void stop(const char *why);
    void run();
    bool connect();
    void fail(const std::string &why);
    bool connection_lost();
    std::string thread_error();
    bool search(eyescan::Ring *ring);
    bool known_place(eyescan::ScanClock &clock, eyescan::Ring *ring, std::string *why, bool any_offset);
    void stream(const eyescan::Ring &ring);
    void update_clock_offset();
    void read_rate_word();
    bool index_reached(const eyescan::SlotWatcher &watcher, size_t k) const;
    bool slot_is_safe(size_t k) const;
    std::shared_ptr<Frame> copy_frame(int side, size_t off);

    nlohmann::json cfg_;
    std::string name_;
    ThreadSpec thread_spec_;
    LatestSlot<StereoFrame> &out_;
    StatsRegistry &stats_;
    const SteamVrClient *steamvr_ = nullptr;
    bool pause_when_absent_ = true;
    bool tracking_ = true;   // Only the main thread uses this.

    Crop crop_[2];                  // [0] = lower-address group ("left"), [1] = higher-address group ("right").
    std::vector<uint32_t> candidates_;

    DspClient client_;
    eyescan::DmaArena arena_;
    std::optional<DspClient::Layout> layout_;   // Only to read the rate word, for comparison.
    std::shared_ptr<FramePool> pool_;
    std::atomic<uint32_t> divisor_{1};
    std::atomic<IFrameTap *> tap_{nullptr};
    std::atomic<float> camera_fps_{0};
    std::atomic<Phase> phase_{Phase::Connecting};
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> got_pair_{false};   // The thread gave a pair since the last tick.
    std::atomic<bool> waited_{false};     // The thread already waited before it failed, so start it again at once.
    std::atomic<bool> closed_{false};     // The service closed the connection.
    std::mutex error_mutex_;
    std::string thread_error_;            // Lock error_mutex_ before you use it.
    uint64_t search_wait_ns_ = 0;         // The time between two searches, which the thread uses while it runs.
    eyescan::Ring last_ring_;             // The last ring that gave a pair, which stays after a stop.
    int64_t raw_to_mono_ns_ = 0;   // CLOCK_MONOTONIC minus CLOCK_MONOTONIC_RAW.

    State state_ = State::Disabled;
    uint64_t retry_at_ns_ = 0, backoff_ns_ = 0, backoff_min_ns_, backoff_max_ns_;
    std::string last_error_;

    RateStat frames_, processed_, side_l_, side_r_;
    Counter restarts_, pool_exhausted_, half_pairs_, torn_copies_, torn_frames_, missed_frames_, stale_frames_, bad_stamps_;
    Counter unchecked_frames_;   // The slot had a newer frame before the reader could look at it again.
    Counter searches_, camera_rate_, rate_word_;
    LatencyStat copy_time_, stamp_age_, pair_skew_;
};

}
