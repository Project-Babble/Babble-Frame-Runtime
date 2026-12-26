#include "camera/eye/scan/scan_eye_source.h"

#include "camera/eye/scan/wake_plan.h"
#include "core/clock.h"
#include "core/log.h"
#include "platform/steamvr_client.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
const babble::log::Logger LOG("eye");
}

namespace babble {

using namespace eyescan;

namespace {

constexpr uint32_t kMaxDivisor = 3;
constexpr uint64_t kLostNs = 2000000000ull;   // No slot changed for this long: the frames stopped.
constexpr uint64_t kIndexWaitNs = 4000000ull;  // A frame that the index word does not reach in this time is taken.
constexpr int kIndexMisses = 3;                // After this many such frames in a row, the index word is not used.
constexpr uint32_t kProveFrames = 32;          // After this many good frames in a row, the index word alone shows a complete frame.
constexpr uint64_t kMaxQuietNs = 3000000ull;   // The longest time that a frame must stay the same before the copy.
constexpr uint64_t kQuietDecayNs = 60000000000ull;   // That time becomes half after this time without a torn frame.

}

ScanEyeSource::ScanEyeSource(const nlohmann::json &cfg, SourceDeps deps)
    : cfg_(cfg), name_(deps.name), thread_spec_(thread_spec(deps.threads, "eye", "bbl-eye")), out_(deps.out),
      stats_(deps.stats), steamvr_(deps.steamvr), pause_when_absent_(cfg.value("pause_when_absent", true)),
      tracking_(cfg.value("tracking", true)) {
    divisor_ = std::clamp(cfg.value("rate_divisor", 1u), 1u, kMaxDivisor);
    for (const auto &c : cfg_.value("ctrl_base_candidates", nlohmann::json::array())) {
        if (c.is_string())
            candidates_.push_back(uint32_t(std::stoul(c.get<std::string>(), nullptr, 0)));
        else if (c.is_number_unsigned())
            candidates_.push_back(c.get<uint32_t>());
    }
    auto backoff = cfg_.value("reopen_backoff_ms", nlohmann::json::object());
    backoff_min_ns_ = uint64_t(backoff.value("min", 5000)) * 1000000ull;
    backoff_max_ns_ = uint64_t(backoff.value("max", 60000)) * 1000000ull;
    state_ = cfg_.value("enabled", true) ? State::Connecting : State::Disabled;

    // Each crop is [y, x, h, w] from the first pixel of the 400x400 image.
    const nlohmann::json full = nlohmann::json::array({0, 0, kHeight, kWidth});
    const auto crops = cfg_.value("crop", nlohmann::json::object());
    const char *keys[2] = {"left", "right"};
    for (int s = 0; s < 2; s++) {
        const nlohmann::json a = crops.value(keys[s], full);
        int64_t v[4] = {0, 0, 0, 0};
        if (a.is_array() && a.size() == 4)
            for (size_t i = 0; i < 4; i++)
                v[i] = a[i].is_number() ? int64_t(std::clamp(a[i].get<double>(), -1.0, 1e6)) : -1;
        const auto [y, x, h, w] = v;
        const bool ok = y >= 0 && x >= 0 && h > 0 && w > 0 && x + w <= int64_t(kWidth) && y + h <= int64_t(kHeight);
        if (ok)
            crop_[s] = {uint32_t(y), uint32_t(x), uint32_t(h), uint32_t(w)};
        if (!ok && state_ != State::Disabled) {
            last_error_ = std::string("eye crop ") + keys[s] + " is outside the frame";
            LOG.error("%s: %s", name_.c_str(), last_error_.c_str());
            state_ = State::Unavailable;
        }
    }

    stats_.add(name_ + ".fps", &frames_);
    stats_.add(name_ + ".process_fps", &processed_);
    stats_.add(name_ + ".fps_l", &side_l_);
    stats_.add(name_ + ".fps_r", &side_r_);
    stats_.add(name_ + ".restarts", &restarts_);
    stats_.add(name_ + ".pool_exhausted", &pool_exhausted_);
    stats_.add(name_ + ".half_pairs", &half_pairs_);
    stats_.add(name_ + ".torn_copies", &torn_copies_);
    stats_.add(name_ + ".torn_frames", &torn_frames_);
    stats_.add(name_ + ".unchecked_frames", &unchecked_frames_);
    stats_.add(name_ + ".missed_frames", &missed_frames_);
    stats_.add(name_ + ".stale_frames", &stale_frames_);
    stats_.add(name_ + ".bad_stamps", &bad_stamps_);
    stats_.add(name_ + ".searches", &searches_);
    stats_.add(name_ + ".camera_rate", &camera_rate_);
    stats_.add(name_ + ".rate_word", &rate_word_);
    stats_.add(name_ + ".copy", &copy_time_);
    stats_.add(name_ + ".stamp_age", &stamp_age_);
    stats_.add(name_ + ".pair_skew", &pair_skew_);
}

ScanEyeSource::~ScanEyeSource() {
    shutdown();
    stats_.remove_prefix(name_ + ".");
}

void ScanEyeSource::set_process_fps(double) {
    LOG.warn("%s: a fixed process rate isn't supported; set rate_divisor (1, 2 or 3) instead", name_.c_str());
}

bool ScanEyeSource::set_option(const std::string &key, const nlohmann::json &value) {
    if (key != "rate_divisor" || !value.is_number())
        return false;
    const double v = value.get<double>();
    const int64_t d = std::llround(v);
    if (double(d) != v || d < 1 || d > int64_t(kMaxDivisor))
        return false;
    divisor_ = uint32_t(d);
    LOG.info("%s: tracking rate 1:%u of the camera rate", name_.c_str(), unsigned(d));
    return true;
}

void ScanEyeSource::set_tracking(bool on) {
    if (on != tracking_)
        LOG.info("%s: tracking turned %s", name_.c_str(), on ? "on" : "off");
    tracking_ = on;
}

SourceActivity ScanEyeSource::activity() const {
    switch (state_) {
    case State::Disabled: return SourceActivity::Off;
    case State::Connecting: return SourceActivity::Starting;
    case State::Running:
        switch (phase_) {
        case Phase::Connecting:
        case Phase::Searching: return SourceActivity::Starting;
        case Phase::Waiting: return SourceActivity::Fault;
        case Phase::Streaming: return SourceActivity::Streaming;
        }
        return SourceActivity::Fault;
    case State::Backoff: return SourceActivity::Fault;
    case State::Unavailable: return SourceActivity::Fault;
    case State::Paused: return tracking_ ? SourceActivity::Paused : SourceActivity::Off;
    }
    return SourceActivity::Fault;
}

const char *ScanEyeSource::state_name() const {
    switch (state_) {
    case State::Disabled: return "Disabled";
    case State::Connecting: return "Connecting";
    case State::Running:
        switch (phase_) {
        case Phase::Connecting: return "Connecting";
        case Phase::Searching: return "Searching";
        case Phase::Waiting: return "Backoff";
        case Phase::Streaming: return "Streaming";
        }
        return "?";
    case State::Backoff: return "Backoff";
    case State::Unavailable: return "Unavailable";
    case State::Paused: return "Paused";
    }
    return "?";
}

void ScanEyeSource::start() {
    size_t bytes = 0;
    for (const Crop &c : crop_)
        bytes = std::max(bytes, size_t(c.w) * c.h);
    pool_ = FramePool::create_owned(12, bytes);
    stop_ = false;
    failed_ = false;
    got_pair_ = false;
    closed_ = false;
    phase_ = Phase::Connecting;
    waited_ = false;
    search_wait_ns_ = next_backoff();
    thread_ = start_thread(thread_spec_, [this] { run(); });
}

uint64_t ScanEyeSource::next_backoff() const {
    return backoff_ns_ ? std::min(backoff_ns_ * 2, backoff_max_ns_) : backoff_min_ns_;
}

// The thread calls this before it ends.
void ScanEyeSource::fail(const std::string &why) {
    std::lock_guard lock(error_mutex_);
    thread_error_ = why;
    failed_ = true;
}

bool ScanEyeSource::connection_lost() {
    client_.drain();
    if (client_.alive())
        return false;
    closed_ = true;
    fail("dsp_service closed the connection");
    return true;
}

std::string ScanEyeSource::thread_error() {
    std::lock_guard lock(error_mutex_);
    return thread_error_;
}

// Runs in the eye thread, because a service that does not answer must not stop the main thread.
bool ScanEyeSource::connect() {
    // Read-only: both mappings are PROT_READ, and nothing is written to the control block.
    if (!client_.connect(cfg_.value("dsp_request", 0u), cfg_.value("service", std::string(DspClient::kServiceName)),
                         &stop_)) {
        fail("cannot connect to dsp_service");
        return false;
    }
    arena_ = DmaArena(client_.data(), DspClient::kRegionBytes);
    // The control block is used only to show the rate word next to the measured camera rate.
    layout_ = client_.probe(candidates_, nullptr);
    return true;
}

void ScanEyeSource::stop(const char *why) {
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    client_.disconnect();
    arena_ = DmaArena();
    layout_.reset();
    pool_.reset();
    camera_fps_ = 0;
    LOG.info("eye: stopped (%s)", why);
}

void ScanEyeSource::update_clock_offset() {
    const uint64_t r1 = mono_raw_ns();
    const uint64_t m = mono_ns();
    const uint64_t r2 = mono_raw_ns();
    raw_to_mono_ns_ = int64_t(m) - int64_t(r1 + (r2 - r1) / 2);
}

void ScanEyeSource::read_rate_word() {
    if (!layout_ || !client_.ctrl())
        return;
    invalidate(client_.ctrl() + layout_->ctrl_base + layout_->fps, 4);
    const float fps = client_.read_fps(*layout_);
    const uint64_t r = uint64_t(std::lround(fps));
    if (r != rate_word_.get())
        LOG.info("eye: rate word %.0f fps (set by SteamVR)", fps);
    rate_word_.set(r);
}

// True when the index word shows slot k or a newer slot of the same camera, so the writer finished slot k.
bool ScanEyeSource::index_reached(const SlotWatcher &watcher, size_t k) const {
    const size_t side = k / kSlotsPerCamera;
    invalidate(client_.ctrl() + layout_->ctrl_base + (side ? layout_->idx_r : layout_->idx_l), 4);
    const uint32_t i = client_.read_index(*layout_, side != 0);
    return i < kSlotsPerCamera && watcher.stamp(side * kSlotsPerCamera + i) >= watcher.stamp(k);
}

// True when the writer is not about to use slot k again, which it does after the slot before k.
bool ScanEyeSource::slot_is_safe(size_t k) const {
    const size_t side = k / kSlotsPerCamera;
    invalidate(client_.ctrl() + layout_->ctrl_base + (side ? layout_->idx_r : layout_->idx_l), 4);
    const uint32_t i = client_.read_index(*layout_, side != 0);
    return i < kSlotsPerCamera && (i + 1) % kSlotsPerCamera != k % kSlotsPerCamera;
}

// Copies the crop of the frame at `off`, or returns null when no frame buffer is free.
std::shared_ptr<Frame> ScanEyeSource::copy_frame(int side, size_t off) {
    auto frame = pool_->acquire();
    if (!frame) {
        pool_exhausted_.add();
        return nullptr;
    }
    const Crop &c = crop_[side];
    arena_.copy_rows(off + size_t(c.y) * kStride + c.x, kStride, c.h, c.w, const_cast<uint8_t *>(frame->data));
    frame->origin = side ? FrameOrigin::EyeR : FrameOrigin::EyeL;
    frame->fmt = PixelFormat::Gray8;
    frame->width = c.w;
    frame->height = c.h;
    frame->stride = c.w;
    frame->size = size_t(c.w) * c.h;
    return frame;
}

namespace {

class RealClock : public ScanClock {
public:
    explicit RealClock(const std::atomic<bool> &stop) : stop_(stop) {}
    double now() override { return double(mono_ns()) * 1e-9; }
    void wait() override { sleep_ns(2500000ull); }
    uint64_t stamp_now() override { return mono_raw_ns(); }
    bool stopped() const override { return stop_.load(); }

private:
    const std::atomic<bool> &stop_;
};

}

// First the place of the last ring, then the fixed offsets from the control block, whose usual places are in the config.
bool ScanEyeSource::known_place(ScanClock &clock, Ring *ring, std::string *why, bool any_offset) {
    if (!last_ring_.off.empty() && check_stamps(arena_, last_ring_.off, clock, why, any_offset)) {
        *ring = last_ring_;
        ring->reason = "last place, the timestamps advance";
        return true;
    }
    why->clear();
    for (uint32_t base : candidates_) {
        const DspClient::Layout l;
        std::string r;
        if (check_known_ring(arena_, size_t(base) + l.ring_l, size_t(base) + l.ring_r, l.slot_stride, clock, &r, ring,
                             any_offset))
            return true;
        char buf[128];
        snprintf(buf, sizeof(buf), "%s0x%x: %s", why->empty() ? "" : "; ", base, r.c_str());
        *why += buf;
    }
    return false;
}

bool ScanEyeSource::search(Ring *ring) {
    phase_ = Phase::Searching;
    searches_.add();
    RealClock clock(stop_);
    const uint64_t timeout_ns = uint64_t(cfg_.value("search_timeout_s", 15)) * 1000000000ull;
    const uint64_t deadline = mono_ns() + timeout_ns;
    std::string last_stop = "-";
    auto log_line = [](const std::string &l) { LOG.debug("eye: %s", l.c_str()); };
    std::string why_not = "-";
    int looks = 0;
    auto known = [&] {
        std::string why;
        // A look for timestamps with an offset takes longer, so do it only each 10th time.
        if (!known_place(clock, ring, &why, looks++ % 10 == 0)) {
            if (why != why_not && !stop_)
                LOG.info("eye: the ring is not at a known place (%s)", why.c_str());
            why_not = why;
            return false;
        }
        LOG.info("eye: ring found: %zu slots at 0x%zx; %s", ring->off.size(), ring->off[0], ring->reason.c_str());
        return true;
    };
    if (known())
        return true;
    arena_.reset_block_changes();
    while (!stop_) {
        // Collect one second of changes, as eyecam does between searches.
        for (int i = 0; i < 10 && !stop_; i++) {
            sleep_ns(100000000ull);
            if (known())   // The cameras can start after the reader.
                return true;
        }
        if (stop_)
            break;
        if (connection_lost())
            return false;
        arena_.note_block_changes();
        Look look;
        const bool found = discover(arena_, clock, log_line, &look, ring);
        if (found && ring->both_groups) {
            std::string shifts;
            for (int64_t s : ring->shift)
                shifts += (shifts.empty() ? "" : ",") + std::to_string(s);
            LOG.info("eye: ring found: %zu slots at 0x%zx, spacing %zu, shifts [%s]; %s", ring->off.size(),
                     ring->off[0], ring->pitch, shifts.c_str(), ring->reason.c_str());
            return true;
        }
        const std::string why = found ? "one_eye" : look.stopped_at;
        if (why != last_stop)
            LOG.info("eye: searching for the frame ring (%s, %zu candidates)", why.c_str(), look.candidates);
        last_stop = why;
        arena_.clear_block_changes();
        if (mono_ns() > deadline) {
            std::lock_guard lock(error_mutex_);
            thread_error_ = "eye frame ring not found (" + why + ")";
            break;
        }
    }
    if (stop_)
        return false;
    // Wait before the next search, but take the ring at once when the cameras start at a known place.
    phase_ = Phase::Waiting;
    LOG.info("eye: no frame ring; next search in %llus", (unsigned long long)(search_wait_ns_ / 1000000000ull));
    for (const uint64_t end = mono_ns() + search_wait_ns_; !stop_ && mono_ns() < end;) {
        sleep_ns(100000000ull);
        if (connection_lost())
            return false;
        if (known())
            return true;
    }
    waited_ = true;
    failed_ = true;
    return false;
}

void ScanEyeSource::stream(const Ring &ring) {
    for (size_t o : ring.off) {
        if (o < kHeaderBytes || o + kFrameBytes > arena_.size()) {
            fail("a ring slot is too near the end of the buffer");
            return;
        }
    }
    const uint64_t poll_ns = uint64_t(cfg_.value("poll_interval_us", 400)) * 1000ull;
    const uint64_t no_pairs_ns = uint64_t(cfg_.value("no_frames_timeout_ms", 2000)) * 1000000ull;

    SlotWatcher watcher;
    watcher.reset(arena_, ring.off);
    // The index words belong to the ring at the known place.
    bool use_index = layout_ && ring.off.size() == 2 * kSlotsPerCamera &&
                     ring.off[0] == size_t(layout_->ctrl_base) + layout_->ring_l + kHeaderBytes &&
                     ring.off[kSlotsPerCamera] == size_t(layout_->ctrl_base) + layout_->ring_r + kHeaderBytes;
    int index_misses = 0;
    uint64_t quiet_ns = 0;          // A frame must stay the same for this time and at least one poll.
    uint64_t quiet_since = 0;       // When quiet_ns changed.
    int last_slot[2] = {-1, -1};    // The last slot that was taken.
    uint32_t proven[2] = {0, 0};    // The good frames in a row since the index word was wrong for this camera.
    std::shared_ptr<Frame> pend[2];   // The newest frame of each side, or null when no one wants its pixels.
    uint64_t pend_arrival[2] = {0, 0}, copy_ns[2] = {0, 0};
    uint64_t last_stamp[2] = {0, 0};
    CamRate rate[2];
    StampPairer pairer;
    WakePlan plan(poll_ns);
    uint64_t last_change = mono_ns(), last_pair = last_change, next_second = 0;
    uint32_t pair_count = 0, seq = 0;

    StampCheck stamp_check[2];
    bool offset[2] = {false, false}, warned = false;   // The clock of this camera is different, so use the arrival time.
    std::vector<std::pair<uint64_t, StampCheck::Result>> checked(ring.off.size());   // The last result of each slot.
    auto check_stamp = [&](size_t k) {
        auto &[stamp, result] = checked[k];
        if (stamp != watcher.stamp(k)) {
            stamp = watcher.stamp(k);
            result = stamp_check[ring.group[k]].check(stamp, mono_raw_ns());
        }
        return result;
    };
    auto to_mono = [&](uint64_t stamp) { return uint64_t(int64_t(stamp) + raw_to_mono_ns_); };

    auto both_rates = [&] {
        const double a = rate[0].rate(), b = rate[1].rate();
        return a > 0 && b > 0 ? std::min(a, b) : std::max(a, b);
    };
    auto publish_rate = [&](double fps) {
        if (std::lround(fps) != std::lround(camera_fps_.load()))
            LOG.info("eye: camera rate %.1f fps (from the frame timestamps)", fps);
        camera_fps_ = float(fps);
        camera_rate_.set(uint64_t(std::lround(fps)));
    };
    // The rate that SteamVR set is good enough until the timestamps show the real one.
    read_rate_word();
    if (rate_word_.get())
        camera_fps_ = float(rate_word_.get());

    // Looks again at the last frame of a camera: pixels that changed later show that it was taken too early.
    auto recheck = [&](int g) {
        if (last_slot[g] < 0)
            return;
        const size_t last = size_t(std::exchange(last_slot[g], -1));
        const SlotWatcher::Later later = watcher.look_again(arena_, last);
        // After a stall the writer can be in this slot again before it writes the header.
        if (later == SlotWatcher::Later::Replaced ||
            (later == SlotWatcher::Later::Changed && use_index && !slot_is_safe(last))) {
            unchecked_frames_.add();
        } else if (later == SlotWatcher::Later::Changed) {
            torn_frames_.add();
            if (use_index)
                LOG.warn("eye: the index word moved before a frame was complete, so it is not used");
            use_index = false;
            quiet_ns = std::min(std::max(quiet_ns * 2, poll_ns), kMaxQuietNs);
            quiet_since = mono_ns();
            proven[g] = 0;
            LOG.info("eye: a frame changed after it was read; waiting %llu us now", (unsigned long long)(quiet_ns / 1000));
        } else if (use_index && proven[g] < kProveFrames) {
            proven[g]++;
        }
    };

    phase_ = Phase::Streaming;
    while (!stop_) {
        uint64_t now = mono_ns();
        if (now >= next_second) {
            update_clock_offset();
            read_rate_word();
            client_.drain();   // Read all messages from the service so that its socket does not fill.
            if (const double fps = both_rates(); fps > 0)
                publish_rate(fps);
            if (quiet_ns && now - quiet_since > kQuietDecayNs) {
                quiet_ns = quiet_ns > poll_ns ? quiet_ns / 2 : 0;
                quiet_since = now;
            }
            next_second = now + 1000000000ull;
        }
        if (watcher.look(arena_, now)) {
            last_change = now;
            for (size_t k : watcher.changed())
                if (watcher.changed_ns(k) == now && check_stamp(k).good)
                    plan.seen(ring.group[k], watcher.stamp(k), now);
        }
        bool wait[2] = {false, false};   // An older frame of this camera is not complete yet.
        for (size_t k : watcher.changed()) {
            const int g = ring.group[k];
            if (wait[g] || (wait[!g] && pairer.have(g)))   // A newer frame would replace the one that waits for its partner.
                continue;
            const uint64_t t = watcher.stamp(k);
            const StampCheck::Result check = check_stamp(k);
            if (!check.good) {   // Do not keep it as the last timestamp, or all later frames look old.
                bad_stamps_.add();
                watcher.done(k);
                continue;
            }
            if (check.restart || offset[g] != check.offset) {
                offset[g] = check.offset;
                last_stamp[g] = 0;
                rate[g].clear();
                plan.forget(g);
                if (offset[g] && !std::exchange(warned, true))
                    LOG.warn("eye: the frame timestamps are %.1f s from the clock, so the arrival time is used",
                             double(int64_t(t - mono_raw_ns())) * 1e-9);
            }
            IFrameTap *tap = tap_.load(std::memory_order_relaxed);
            std::shared_ptr<Frame> frame;
            if (pair_count % divisor_.load(std::memory_order_relaxed) == 0 || (tap && tap->tap_wanted())) {
                const bool late = use_index && !index_reached(watcher, k);
                if (late && now - watcher.header_ns(k) < kIndexWaitNs) {
                    wait[g] = true;
                    continue;
                }
                const bool safe = !use_index || late || slot_is_safe(k);   // After a stall the writer can be in this slot again.
                bool sure = use_index && !late && safe && proven[g] >= kProveFrames;
                if (sure) {
                    recheck(g);
                    sure = use_index;   // The last frame can show that the index word is wrong.
                }
                if (sure && !watcher.same_header(arena_, k)) {   // The writer completed the header after the last look.
                    wait[g] = true;
                    continue;
                }
                if (!sure && !watcher.ready(arena_, k, now, safe ? quiet_ns : kMaxQuietNs)) {
                    wait[g] = true;
                    recheck(g);
                    continue;
                }
                const uint64_t t0 = mono_ns();
                if (sure)
                    watcher.sample(arena_, k);
                frame = copy_frame(g, ring.off[k]);
                copy_ns[g] = mono_ns() - t0;
                if (!(sure ? slot_is_safe(k) && watcher.confirm_sample(arena_, k) : watcher.confirm(arena_, k, now))) {
                    torn_copies_.add();
                    if (watcher.same_header(arena_, k))   // The pixels changed after the index word showed the frame.
                        proven[g] = 0;
                    wait[g] = true;
                    continue;
                }
                last_slot[g] = int(k);
                index_misses = late ? index_misses + 1 : 0;
                if (index_misses == kIndexMisses) {
                    LOG.warn("eye: the index word does not follow the frames, so it is not used");
                    use_index = false;
                }
            } else {
                watcher.done(k);   // The header is enough when no one wants this pair.
            }
            if (t <= last_stamp[g]) {
                stale_frames_.add();
                continue;
            }
            last_stamp[g] = t;
            rate[g].push(t);
            missed_frames_.add(rate[g].take_missed());
            (g ? side_r_ : side_l_).tick();
            pend[g] = std::move(frame);
            pend_arrival[g] = now;
            bool replaced = false;
            pairer.put(g, t, &replaced);
            if (replaced)
                half_pairs_.add();

            // A pair is two timestamps within half a frame period.
            const double fps = both_rates();
            const uint64_t tol = fps > 0 ? uint64_t(0.5e9 / fps) : 16000000ull;
            int dropped = -1;
            const auto m = pairer.match(tol, &dropped);
            if (m == StampPairer::Result::DroppedOne) {
                half_pairs_.add();
                continue;
            }
            if (m != StampPairer::Result::Pair)
                continue;
            last_pair = now;
            frames_.tick();
            got_pair_ = true;
            search_wait_ns_ = backoff_min_ns_;
            if (pair_count == 0)
                last_ring_ = ring;
            if (fps > 0 && std::fabs(fps - camera_fps_) > 0.05 * camera_fps_)
                publish_rate(fps);
            const bool want_tap = tap && tap->tap_wanted();
            const bool forward = pair_count++ % divisor_.load(std::memory_order_relaxed) == 0;
            if ((!forward && !want_tap) || !pend[0] || !pend[1])
                continue;

            const uint64_t cap_l = offset[0] ? pend_arrival[0] : to_mono(pairer.stamp(0));
            const uint64_t cap_r = offset[1] ? pend_arrival[1] : to_mono(pairer.stamp(1));
            StereoFrame sf;
            seq++;
            for (int side = 0; side < 2; side++) {
                pend[side]->capture_ns = side ? cap_r : cap_l;
                pend[side]->arrival_ns = pend_arrival[side];
                pend[side]->seq = seq;
            }
            sf.left = std::move(pend[0]);
            sf.right = std::move(pend[1]);
            copy_time_.add(copy_ns[0] + copy_ns[1]);
            sf.skew_ns = int64_t(cap_l) - int64_t(cap_r);
            sf.capture_ns = cap_r + uint64_t(sf.skew_ns / 2);
            sf.period_ns = std::min(rate[0].period_ns(), rate[1].period_ns()) * divisor_.load(std::memory_order_relaxed);
            pair_skew_.add(uint64_t(std::llabs(sf.skew_ns)));
            const uint64_t newest = std::max(cap_l, cap_r);
            if (now > newest)
                stamp_age_.add(now - newest);   // The time from the camera timestamp to the copy.
            if (want_tap)
                tap->tap_frames(name_, sf);
            if (forward) {
                processed_.tick();
                out_.put(std::move(sf));
                wait[0] = true;   // After a stall more pairs can wait, and the output holds only one.
                break;
            }
        }
        if (wait[0] && watcher.changed().empty())
            wait[0] = false;
        if (now - last_change > kLostNs || now - last_pair > no_pairs_ns) {
            LOG.info("eye: %s; looking for them again",
                     now - last_change > kLostNs ? "the frames stopped" : "no frame pairs");
            return;
        }
        const bool have[2] = {pairer.have(0), pairer.have(1)};
        sleep_ns(plan.sleep(mono_ns(), wait[0] || wait[1], have));
    }
}

void ScanEyeSource::run() {
    if (!connect())
        return;
    Ring ring;
    while (!stop_ && search(&ring)) {
        stream(ring);
        if (stop_ || failed_)
            return;
        restarts_.add();
        camera_fps_ = 0;
        if (connection_lost())
            return;
    }
}

void ScanEyeSource::tick(uint64_t now) {
    // Pause only if SteamVR reports that the headset is not worn.
    const bool absent = pause_when_absent_ && steamvr_ && steamvr_->worn() == Worn::No;
    const bool hold = !tracking_ || absent;
    const char *why = !tracking_ ? "tracking turned off" : "headset not worn";
    switch (state_) {
    case State::Paused:
        if (!hold) {
            LOG.info("%s: resuming", name_.c_str());
            state_ = State::Connecting;
            retry_at_ns_ = 0;
            backoff_ns_ = 0;
        }
        return;
    case State::Disabled:
    case State::Unavailable:
        return;
    case State::Running:
        if (hold) {
            stop(why);
            state_ = State::Paused;
            return;
        }
        if (got_pair_.exchange(false))
            backoff_ns_ = 0;
        if (failed_) {
            last_error_ = thread_error();
            stop(last_error_.c_str());
            restarts_.add();
            backoff_ns_ = closed_ ? backoff_min_ns_ : next_backoff();   // The service is probably back soon.
            retry_at_ns_ = waited_ ? now : now + backoff_ns_;
            state_ = State::Backoff;
        } else if (phase_ == Phase::Waiting) {
            last_error_ = thread_error();
        } else if (phase_ == Phase::Streaming) {
            last_error_.clear();
        }
        return;
    case State::Connecting:
    case State::Backoff:
        if (hold) {
            state_ = State::Paused;
            return;
        }
        if (now < retry_at_ns_)
            return;
        start();
        state_ = State::Running;
        last_error_.clear();
        LOG.info("eye: reader started (read-only)");
        return;
    }
}

void ScanEyeSource::shutdown() {
    if (state_ == State::Running) {
        stop("shutdown");
        state_ = State::Connecting;
    }
}

}
