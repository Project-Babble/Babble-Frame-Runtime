#pragma once

// Watches the slots of a found ring and copies each new frame only when it is complete.
// CamRate is ported from eyecam (tools/eyecam/src/livesvc.rs in https://github.com/sasaken1102r/frameeyeosc), and
// SlotWatcher follows its SlotStates (tools/eyecam/src/bin/eyecam-rec.rs).
// StampPairer is new: eyecam processes each eye alone, but this runtime needs stereo pairs.

#include "camera/eye/scan/dma_arena.h"
#include "camera/eye/scan/eye_ring.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

namespace babble::eyescan {

// The camera timestamp at the start of a slot header (u64 LE, CLOCK_MONOTONIC_RAW ns).
inline uint64_t header_stamp(const uint8_t *header) {
    uint64_t t;
    memcpy(&t, header, sizeof(t));
    return t;
}

// Decides for one camera if a timestamp is a real time, only right in relation to the others, or wrong.
class StampCheck {
public:
    struct Result {
        bool good = false;
        bool offset = false;    // The timestamp is good only in relation to the others.
        bool restart = false;   // The timestamps before this one came from another clock.
    };
    static constexpr int kOffsetFrames = 4;   // After this many frames in a row, the clock of the camera is different.

    // Call it one time for each new frame, with the time on CLOCK_MONOTONIC_RAW.
    Result check(uint64_t stamp, uint64_t raw_now) {
        if (recent_stamp(stamp, raw_now)) {
            const bool restart = run_ >= kOffsetFrames;
            run_ = 0;
            return {true, false, restart};
        }
        const bool follows = stamp > last_ && stamp - last_ < 1000000000ull;
        run_ = follows ? run_ + 1 : 1;
        last_ = stamp;
        return {run_ >= kOffsetFrames, run_ >= kOffsetFrames, run_ == kOffsetFrames};
    }

private:
    uint64_t last_ = 0;
    int run_ = 0;   // The number of frames in a row that are not recent but follow each other.
};

// Finds new frames from the slot headers alone, and a changed slot must stay the same for one poll and during the copy.
class SlotWatcher {
public:
    void reset(const DmaArena &arena, const std::vector<size_t> &off) {
        slots_.assign(off.size(), {});
        off_.clear();
        for (size_t o : off)
            off_.push_back(o - kHeaderBytes);
        headers_.resize(off.size() * kHeaderBytes);
        look_.resize(headers_.size());
        arena.copy_each(off_, kHeaderBytes, headers_.data());
        samples_.assign(off.size() * kSampleBytes, 0);
        again_.resize(kSampleBytes);
    }

    // Reads all headers and returns true if one changed.
    bool look(const DmaArena &arena, uint64_t now_ns) {
        arena.copy_each(off_, kHeaderBytes, look_.data());
        if (look_ == headers_)
            return false;
        for (size_t k = 0; k < slots_.size(); k++) {
            if (memcmp(&look_[k * kHeaderBytes], &headers_[k * kHeaderBytes], kHeaderBytes) == 0)
                continue;
            slots_[k].have_fp = slots_[k].copied = false;
            slots_[k].header_ns = now_ns;
            if (!slots_[k].changed_ns)
                slots_[k].changed_ns = now_ns;
        }
        headers_.swap(look_);
        return true;
    }

    // The changed slots that done() or confirm() did not finish yet, oldest camera timestamp first.
    const std::vector<size_t> &changed() {
        order_.clear();
        for (size_t k = 0; k < slots_.size(); k++)
            if (slots_[k].changed_ns)
                order_.push_back(k);
        std::sort(order_.begin(), order_.end(), [&](size_t a, size_t b) { return stamp(a) < stamp(b); });
        return order_;
    }

    uint64_t stamp(size_t k) const { return header_stamp(&headers_[k * kHeaderBytes]); }
    uint64_t changed_ns(size_t k) const { return slots_[k].changed_ns; }
    uint64_t header_ns(size_t k) const { return slots_[k].header_ns; }

    // The first call for a changed slot takes its fingerprint, and a later call is true when the frame can be copied.
    bool ready(const DmaArena &arena, size_t k, uint64_t now_ns, uint64_t quiet_ns) {
        Slot &s = slots_[k];
        if (s.have_fp)
            return now_ns - s.fp_ns >= quiet_ns;
        take_fingerprint(arena, k, now_ns);
        return false;
    }

    // True when the slot did not change from the fingerprint of ready() to now, so the copy is one complete frame.
    bool confirm(const DmaArena &arena, size_t k, uint64_t now_ns) {
        const uint64_t before = slots_[k].fp;
        take_fingerprint(arena, k, now_ns);
        if (slots_[k].fp != before || !same_header(arena, k))
            return false;
        done(k);
        slots_[k].copied = true;
        slots_[k].sampled = false;
        return true;
    }

    // Keeps a few cache lines of a slot that the index word shows as complete, just before the copy.
    void sample(const DmaArena &arena, size_t k) { read_sample(arena, k, &samples_[k * kSampleBytes]); }

    // True when the slot still has the header and the lines of sample(), so it did not change during the copy.
    bool confirm_sample(const DmaArena &arena, size_t k) {
        if (!same_sample(arena, k) || !same_header(arena, k))
            return false;
        done(k);
        slots_[k].copied = slots_[k].sampled = true;
        return true;
    }

    // True when the header in memory is still the one of the last look().
    bool same_header(const DmaArena &arena, size_t k) const {
        std::array<uint8_t, kHeaderBytes> header;
        arena.copy(off_[k], header.data(), kHeaderBytes);
        return memcmp(header.data(), &headers_[k * kHeaderBytes], kHeaderBytes) == 0;
    }

    // What a second look at a confirmed slot shows.
    enum class Later {
        Same,
        Changed,    // The pixels changed under the same header, so the copy was not complete.
        Replaced,   // The slot has a newer frame, so the copy cannot be checked.
    };

    Later look_again(const DmaArena &arena, size_t k) {
        if (!slots_[k].copied)
            return Later::Replaced;
        const bool same = slots_[k].sampled ? same_sample(arena, k)
                                            : arena.fingerprint(off_[k] + kHeaderBytes, kFrameBytes) == slots_[k].fp;
        return same ? Later::Same : same_header(arena, k) ? Later::Changed : Later::Replaced;
    }

    void done(size_t k) {
        slots_[k].changed_ns = 0;
        slots_[k].have_fp = false;
    }

private:
    static constexpr size_t kSampleLines = 64, kLine = 64, kSampleBytes = kSampleLines * kLine;

    struct Slot {
        uint64_t changed_ns = 0;   // When the header change was seen, or 0 without a new frame.
        uint64_t header_ns = 0;    // When the last header change was seen, also when an unread frame was replaced.
        bool have_fp = false;
        bool copied = false;       // The copy was confirmed for the current header.
        bool sampled = false;      // The copy was confirmed with the sample and not with fp.
        uint64_t fp = 0, fp_ns = 0;
    };

    void take_fingerprint(const DmaArena &arena, size_t k, uint64_t now_ns) {
        slots_[k].fp = arena.fingerprint(off_[k] + kHeaderBytes, kFrameBytes);
        slots_[k].fp_ns = now_ns;
        slots_[k].have_fp = true;
    }

    // Reads whole cache lines from the first row to the last row, because one byte of a line costs the same.
    void read_sample(const DmaArena &arena, size_t k, uint8_t *out) const {
        std::array<size_t, kSampleLines> at;
        for (size_t i = 0; i < kSampleLines; i++) {
            const size_t row = i * (kHeight - 1) / (kSampleLines - 1), line = i * 5 % (kWidth / kLine);
            at[i] = (off_[k] + kHeaderBytes + row * kStride + line * kLine + kLine - 1) & ~(kLine - 1);
        }
        arena.copy_each(at, kLine, out);
    }

    bool same_sample(const DmaArena &arena, size_t k) {
        read_sample(arena, k, again_.data());
        return memcmp(again_.data(), &samples_[k * kSampleBytes], kSampleBytes) == 0;
    }

    std::vector<size_t> off_;        // The start of each slot header.
    std::vector<uint8_t> headers_, look_;
    std::vector<uint8_t> samples_, again_;   // The sampled lines of each slot, and room for one more read.
    std::vector<Slot> slots_;
    std::vector<size_t> order_;
};

// One camera's frame rate over the last 2 s, which starts again after 1 s without frames or after two gaps of a new rate.
class CamRate {
public:
    static constexpr uint64_t kWindowNs = 2000000000ull;

    double push(uint64_t t) {
        if (recent_.empty()) {
            recent_.push_back(t);
            return 0;
        }
        if (t <= recent_.back())
            return rate();   // A frame out of order: skip it.
        const uint64_t gap = t - recent_.back();
        if (gap > 1000000000ull) {
            clear();
            recent_.push_back(t);
            return 0;
        }
        const double fps = rate();
        const double periods = double(gap) * fps * 1e-9;
        const bool same_gap = last_gap_ && std::llabs(int64_t(gap - last_gap_)) * 10 < int64_t(last_gap_);
        // A long gap means missed frames only if the next gap is short again, because the camera can also slow down.
        if (!same_gap && gap < last_gap_)
            missed_ += maybe_missed_;
        maybe_missed_ = periods > 1.5 ? uint64_t(std::llround(periods)) - 1 : 0;
        if (same_gap && std::fabs(periods - 1) > 0.1) {
            while (recent_.size() > 2)
                recent_.pop_front();
            maybe_missed_ = 0;
        }
        last_gap_ = gap;
        recent_.push_back(t);
        while (t - recent_.front() > kWindowNs)
            recent_.pop_front();
        return rate();
    }

    // Frames per second, or 0 with fewer than 2 frames.
    double rate() const {
        if (recent_.size() < 2 || recent_.back() <= recent_.front())
            return 0;
        return double(recent_.size() - 1) * 1e9 / double(recent_.back() - recent_.front());
    }

    // The number of frames that the timestamps show and that did not come, since the last call.
    uint64_t take_missed() { return std::exchange(missed_, 0); }

    // The time to the next frame, or 0 if it is not known, where the last gap shows a faster camera before the mean does.
    uint64_t period_ns() const {
        const double r = rate();
        return r > 0 ? std::min(uint64_t(1e9 / r), last_gap_) : 0;
    }

    void clear() {
        recent_.clear();
        last_gap_ = maybe_missed_ = 0;
    }

private:
    std::deque<uint64_t> recent_;
    uint64_t last_gap_ = 0;   // The time between the two newest frames.
    uint64_t maybe_missed_ = 0, missed_ = 0;
};

// Makes stereo pairs from the camera timestamps. Each side keeps its newest frame. When both sides have one and
// their timestamps are within `tol_ns`, they are a pair. Otherwise the older side is dropped, because it has no
// partner.
class StampPairer {
public:
    enum class Result { None, Pair, DroppedOne };

    // Records a new frame of side `g` (0 or 1). `replaced` is true when the side had an unpaired frame.
    void put(int g, uint64_t t, bool *replaced) {
        *replaced = have_[g];
        have_[g] = true;
        t_[g] = t;
    }

    Result match(uint64_t tol_ns, int *dropped_side) {
        if (!have_[0] || !have_[1])
            return Result::None;
        const uint64_t d = t_[0] > t_[1] ? t_[0] - t_[1] : t_[1] - t_[0];
        if (d <= tol_ns) {
            have_[0] = have_[1] = false;
            return Result::Pair;
        }
        const int older = t_[0] < t_[1] ? 0 : 1;
        have_[older] = false;
        *dropped_side = older;
        return Result::DroppedOne;
    }

    uint64_t stamp(int g) const { return t_[g]; }
    bool have(int g) const { return have_[g]; }
    void reset() { have_[0] = have_[1] = false; }

private:
    bool have_[2] = {false, false};
    uint64_t t_[2] = {0, 0};
};

}
