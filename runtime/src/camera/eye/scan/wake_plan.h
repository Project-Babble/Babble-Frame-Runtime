#pragma once

// Says how long the eye reader can sleep, so that it wakes shortly before the next frame and polls only near it.

#include <algorithm>
#include <cstdint>

namespace babble::eyescan {

class WakePlan {
public:
    // Less than three frames at 96 fps, so the four slots still hold each frame after the camera gets faster.
    static constexpr uint64_t kMaxSleepNs = 25000000ull;
    static constexpr uint64_t kMinMarginNs = 600000ull, kStartMarginNs = 1000000ull;
    static constexpr uint64_t kIdleNs = 250000000ull, kIdlePollNs = 5000000ull;   // Poll slowly after a time without frames.

    explicit WakePlan(uint64_t poll_ns) : poll_ns_(poll_ns) {}

    // The timestamps of camera `g` changed to another time, so forget the old ones.
    void forget(int g) { side_[g] = {}; }

    // A frame of camera `g` with timestamp `stamp` was seen for the first time at `now`, which can be another clock.
    void seen(int g, uint64_t stamp, uint64_t now) {
        Side &s = side_[g];
        if (stamp <= s.stamp)
            return;
        last_seen_ = now;
        const uint64_t gap = s.stamp ? stamp - s.stamp : 0;
        s.stamp = stamp;
        s.gap[1] = s.gap[0];
        s.gap[0] = gap < kIdleNs ? gap : 0;
        const int64_t delay = int64_t(now - stamp);
        if (!s.have_delay || delay < s.delay)
            s.delay = delay;
        else if (!slept_)   // After a sleep the frame can be older than it looks.
            s.delay += (delay - s.delay) / 8;
        s.have_delay = true;
        if (slept_ && full_sleep_) {
            margin_ns_ += 250000;   // The frame came during the sleep, so wake earlier from now on.
            on_time_ = 0;
            full_sleep_ = false;
        } else if (++on_time_ >= 100) {
            margin_ns_ = std::max(margin_ns_ - 50000, kMinMarginNs);
            on_time_ = 0;
        }
    }

    // How long to sleep at `now`. `busy` is true while a frame is not complete, and `have` shows the cameras whose
    // frame waits for its partner.
    uint64_t sleep(uint64_t now, bool busy, const bool have[2]) {
        slept_ = full_sleep_ = false;
        if (busy)
            return poll_ns_;
        uint64_t wake = UINT64_MAX;
        for (int g = 0; g < 2; g++) {
            if (have[g])
                continue;
            const Side &s = side_[g];
            // The shorter of the last two gaps, so that one missed frame does not make the next sleep too long.
            const uint64_t period = std::min(s.gap[0], s.gap[1]);
            if (!period) {
                wake = 0;
                break;
            }
            margin_ns_ = std::min(margin_ns_, std::max(period / 3, kMinMarginNs));
            wake = std::min(wake, s.stamp + period + uint64_t(s.delay) - margin_ns_);
        }
        if (wake == UINT64_MAX || wake <= now + poll_ns_)
            return now > last_seen_ + kIdleNs ? std::max(poll_ns_, kIdlePollNs) : poll_ns_;
        slept_ = true;
        full_sleep_ = wake - now <= kMaxSleepNs;
        return std::min(wake - now, kMaxSleepNs);
    }

    uint64_t margin_ns() const { return margin_ns_; }

private:
    struct Side {
        uint64_t stamp = 0;
        uint64_t gap[2] = {0, 0};   // The last two gaps between timestamps, or 0 when not known.
        int64_t delay = 0;          // From the timestamp to the time when the header changes, also for a clock that is ahead.
        bool have_delay = false;
    };

    const uint64_t poll_ns_;
    Side side_[2];
    uint64_t margin_ns_ = kStartMarginNs, last_seen_ = 0;
    uint32_t on_time_ = 0;
    bool slept_ = false, full_sleep_ = false;   // The last sleep was longer than a poll, and it ended at the planned time.
};

}
