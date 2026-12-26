#pragma once

#include "core/metrics.h"
#include "model/eye_kit.h"
#include "model/image_ops.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace babble {

// Names the eye model of a guest: the first 64 bits of the SHA-256 of "<stage 1 SHA-256> <stage 2 SHA-256> <crop px>".
// Returns 0 if a file is not readable.
uint64_t dsp_eye_model_id(const std::filesystem::path &stage1, const std::filesystem::path &stage2, uint32_t crop_px);

// The eye guest on the DSP as DspRunner sees it, so the tests can use a model of it.
class DspGuest {
public:
    enum class Open { Ok, NoGuest, WrongModel };
    virtual ~DspGuest() = default;
    virtual Open open(const std::string &socket_path, std::string *why) = 0;
    virtual void close() = 0;
    virtual bool ready() const = 0;
    // Returns false if the guest stopped or another guest took its place.
    virtual bool alive() const = 0;
    // Copies the pair to a free slot, publishes it and returns its sequence number.
    virtual uint32_t submit(const std::array<img::View, 2> &views, uint64_t now_ns) = 0;
    virtual uint32_t done_seq() const = 0;
    // Returns true if the guest has no pair that it did not finish.
    virtual bool idle() const = 0;
    // Returns the guest compute time of the last finished pair in nanoseconds.
    virtual uint64_t guest_ns() const = 0;
    // Reads the result of the last finished pair, and returns false if it is not pair seq.
    virtual bool read(uint32_t seq, EyeKit::Result &r, EyeKit::Timing *t) const = 0;
};

// Runs the eye kit on the eye guest in the H2 compute slot of the cDSP.
class DspEye : public DspGuest {
public:
    // These values must match eye_live_wire.h in the eye guest.
    static constexpr uint32_t kBase = 0x8fd00000u, kSlotBytes = 0x58000u, kSmallOffset = 320000u, kSlots = 3;
    static constexpr uint32_t kHostMagic = 0x454c5631u, kFlagSmall = 1;
    // "ELG2" has the model words and six outputs for each view, and "ELG1" is the guest of the BFR 1.3 eye model.
    static constexpr uint32_t kGuestMagic = 0x454c4732u, kOldGuestMagic = 0x454c4731u;
    enum { HMagic, HSeq, HSlot, HTsLo, HTsHi, HFpsMilli, HDropped, HStop, HFlags };
    enum { GMagic = 32, GBusy, GDoneSeq, GFrames, GPrep1, GStage1, GPrep2, GStage2, GTotal, GErrors, GSelftest,
           GTsLo, GTsHi, GModelHi, GModelLo };
    // The outputs of a view are lid, x, y, widen, squint and mm as floats, with view 0 first.
    static constexpr uint32_t kOutputs = 64, kViewOutputs = 6;
    static constexpr double kDspGhz = 1.843;
    // The buffer starts at DSP address 0x89000000 and its uncached view is at fd offset 0x80000000.
    static constexpr off_t kMapOffset = 0x80000000L + off_t(kBase - 0x89000000u);
    static constexpr size_t kMapBytes = 0x1000 + kSlots * kSlotBytes;

    explicit DspEye(uint64_t model_id) : model_id_(model_id) {}
    ~DspEye() override { close(); }
    Open open(const std::string &socket_path, std::string *why) override;
    void close() override;
    bool ready() const override { return w_ != nullptr; }
    bool alive() const override { return w_ && w_[GMagic] == kGuestMagic && guest_model() == model_id_; }
    uint32_t submit(const std::array<img::View, 2> &views, uint64_t now_ns) override;
    uint32_t done_seq() const override { return w_[GDoneSeq]; }
    bool idle() const override { return w_[GDoneSeq] == seq_; }
    uint64_t guest_ns() const override { return uint64_t(w_[GTotal] / kDspGhz); }
    bool read(uint32_t seq, EyeKit::Result &r, EyeKit::Timing *t) const override;

private:
    uint64_t guest_model() const { return uint64_t(w_[GModelHi]) << 32 | w_[GModelLo]; }
    const uint64_t model_id_;
    uint8_t *ring_ = nullptr;
    volatile uint32_t *w_ = nullptr;
    uint32_t seq_ = 0, latest_ = kSlots;
    std::vector<uint8_t> mid_;
};

// Decides for each pair if the DSP or the CPU gives the result, and it reads no clock.
class DspPolicy {
public:
    enum class Mode { Offline, Active, Probing };
    struct Params {
        uint64_t retry_ns = 1000000000ull;         // Offline: the time between connect attempts.
        uint64_t stall_ns = 250000000ull;          // Active: a guest that finishes nothing for this long is stalled.
        uint64_t probe_after_ns = 1000000000ull;   // Active: no result in time for this long moves to Probing.
        uint64_t reopen_ns = 3000000000ull;        // Probing: a guest stalled for this long makes us connect again.
        uint32_t recover_pairs = 3;                // Probing: the probes in time in a row to go back to Active.
        uint64_t hold_ns = 1000000000ull;          // Probing: the shortest stay after the DSP was too slow or stalled.
        uint64_t max_hold_ns = 30000000000ull;     // Probing: the longest stay, after the DSP failed again and again.
        uint64_t steady_ns = 30000000000ull;       // Active: a stay this long makes the next hold short again.
        uint64_t margin_ns = 1000000ull;           // The spare time left after the CPU run in each frame period.
        uint64_t min_wait_ns = 1000000ull, max_wait_ns = 30000000ull;
        uint64_t cpu_start_ns = 3000000ull;        // The CPU run time to plan for before it is measured.
    };

    DspPolicy() = default;
    explicit DspPolicy(const Params &p) : p_(p), cpu_ns_(p.cpu_start_ns) {}
    Mode mode() const { return mode_; }
    const char *why() const { return why_; }
    uint64_t cpu_ns() const { return cpu_ns_; }

    // Returns true if it is time to connect to the broker.
    bool want_open(uint64_t now) const;
    void opened(uint64_t now);
    // The next connect comes ten times later if `rare`, for a connect that costs too much to repeat each second.
    void open_failed(uint64_t now, const char *why = "no guest", bool rare = false);
    void lost(uint64_t now, const char *why);

    // Returns the longest wait from the frame arrival so that the pair, even on the CPU, ends before the frame after next.
    uint64_t wait_budget(uint64_t period_ns) const;
    uint64_t deadline(uint64_t arrival_ns, uint64_t period_ns) const { return arrival_ns + wait_budget(period_ns); }
    void cpu_ran(uint64_t ns);

    // The caller reports the first pair after a pause, because a pause is not a time without results.
    void resumed(uint64_t now) { in_time_ns_ = now; }
    // The caller reports each pair that it sends while the guest had no other pair.
    void submitted_idle(uint64_t now) { progress_ns_ = now; }
    // The caller reports each time the finished sequence number of the guest changes.
    void progress(uint64_t now) { progress_ns_ = now; }
    // Moves to Probing if the guest has a pair and finished nothing for stall_ns.
    void check_stall(uint64_t now, bool pending);
    void in_time(uint64_t now);
    void late(uint64_t now);
    // Returns true if this guest time shows a guest that can keep the frame rate.
    bool guest_fast(uint64_t guest_ns, uint64_t period_ns) const {
        return guest_ns <= std::min(wait_budget(period_ns), period_ns * 7 / 8);
    }

private:
    // Leaves Active, and stays away longer each time the last stay was short.
    void leave_active(uint64_t now, const char *why);
    void set(Mode m, const char *why) {
        mode_ = m;
        why_ = why;
        miss_avg_ = 0;
    }
    Params p_;
    Mode mode_ = Mode::Offline;
    const char *why_ = "not connected";
    uint64_t next_open_ns_ = 0, progress_ns_ = 0, in_time_ns_ = 0, cpu_ns_ = Params{}.cpu_start_ns;
    uint64_t active_ns_ = 0, hold_ns_ = 0, hold_until_ns_ = 0;
    uint32_t streak_ = 0;
    uint32_t miss_avg_ = 0;   // The share of late pairs in Active mode over about 32 pairs, in 1/1024.
};

// Sends each pair to the DSP guest and tells the caller when the CPU must run it instead.
class DspRunner {
public:
    struct Clock {
        std::function<uint64_t()> now;
        std::function<void(uint64_t)> sleep;
    };
    // These are lifetime totals, and every pair counts in exactly one of pairs, missed, probing and offline.
    // The skipped and bad pairs also count in missed.
    struct Counts {
        Counter pairs, missed, probing, offline, probes, late, skipped, bad, mode, mode_changes;
    };

    DspRunner(std::unique_ptr<DspGuest> guest, std::string socket, const DspPolicy::Params &p, Clock clock,
              std::string name);
    // Returns true if the DSP gave the result, else the caller must run the pair on the CPU at once.
    bool run(const std::array<img::View, 2> &views, uint64_t arrival_ns, uint64_t period_ns, EyeKit::Result &kr,
             EyeKit::Timing &kt);
    void cpu_ran(uint64_t ns) {
        policy_.cpu_ran(ns);
        cpu_ns_ = ns;
    }
    // Disconnects from the guest, and the settings row shows `note`, which must be a string literal.
    void turn_off(const char *note);
    // The state of the eye model for the DSP page, which any thread can read.
    struct Info {
        bool pairs = false;   // False if no pair came for kIdleNs, and then the other values are empty.
        bool on_dsp = false;
        std::optional<bool> same_model;   // Empty if no guest answered.
        std::optional<uint64_t> pair_ns;  // The time of a pair on the processor that runs it now.
        std::optional<uint64_t> missed;   // The missed pairs in the last full minute, or empty without a guest.
        uint64_t model_id = 0;            // The eye model of BFR.
    };
    // The eye cameras do not run if the last pair is older than this, which is also when the eye values become neutral.
    static constexpr uint64_t kIdleNs = 1000000000ull;
    // The caller gives the time of the last pair on any processor, or 0 if there was none.
    Info info(uint64_t now, uint64_t last_pair_ns) const;
    // Returns one line for the settings page, and any thread can call it.
    // The caller sets h2_down if the H2 service gives a reason for no guest, which the H2 row shows.
    std::string state_line(uint64_t now, uint64_t last_pair_ns, bool h2_down = false) const;
    void add_stats(StatsRegistry &stats, const std::string &prefix);
    const DspPolicy &policy() const { return policy_; }
    const Counts &counts() const { return counts_; }

private:
    void open(uint64_t now);
    bool run_active(const std::array<img::View, 2> &views, uint64_t arrival_ns, uint64_t period_ns,
                    EyeKit::Result &kr, EyeKit::Timing &kt);
    void show_mode(uint64_t now);
    void log_share(uint64_t now);

    std::unique_ptr<DspGuest> guest_;
    std::string socket_, name_, error_;
    DspPolicy policy_;
    Clock clock_;
    Counts counts_;
    LatencyStat latency_;
    uint32_t probe_seq_ = 0, missed_seq_ = 0, seen_done_ = 0;
    uint64_t log_ns_ = 0, mode_log_ns_ = 0, round_trip_ns_ = 0;   // The average time from submit to result.
    uint64_t fast_trip_ns_ = 0;   // The round trip of the fastest recent pairs.
    uint64_t last_run_ns_ = 0;
    DspPolicy::Mode shown_mode_ = DspPolicy::Mode::Offline, logged_mode_ = DspPolicy::Mode::Offline;
    std::array<uint64_t, 6> logged_{};
    // The state that other threads read, where a share of -1 means that no full minute passed.
    std::atomic<uint64_t> since_ns_{0};
    std::atomic<const char *> state_why_{"not connected"};
    std::atomic<const char *> note_{nullptr};   // A reason that replaces the usual line, or null.
    bool off_ = false;                          // This is true after turn_off() until the next pair for the DSP.
    std::atomic<int> share_{-1};
    std::atomic<uint64_t> missed_{0};                  // The missed pairs in the same minute as share_.
    std::atomic<uint64_t> dsp_ns_{0}, cpu_ns_{0};      // The time of a pair, or 0 if it is not known.
    std::atomic<int> same_model_{-1};                  // This is 1 or 0 for the last guest, or -1 without a guest.
};

}
