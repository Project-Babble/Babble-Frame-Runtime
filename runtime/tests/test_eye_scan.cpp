#include <doctest/doctest.h>

#include "camera/eye/dsp_client.h"
#include "camera/eye/scan/dma_arena.h"
#include "camera/eye/scan/eye_ring.h"
#include "camera/eye/scan/slot_watcher.h"
#include "camera/eye/scan/wake_plan.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace babble::eyescan;

namespace {

// These tests are ported from eyecam's ring.rs tests. eyecam calls the lower-address group eye 1 (R); here it is
// group 0.
constexpr size_t kOrigin = 0x512345;   // The header of slot 0, not aligned to a row on purpose.
constexpr size_t kGroupGap = 64;       // As on the device, the second group starts 64 bytes late.

size_t header_at(size_t slot, size_t gap = kGroupGap) {
    return kOrigin + slot * kExpectedPitch + (slot >= 4 ? gap : 0);
}

// A simulated camera: writes a new frame into the next slot of each group at `fps`, plus heap churn.
class Sim : public ScanClock {
public:
    Sim(std::vector<uint8_t> &buf, double fps, uint8_t pad, bool mirrored, size_t dark)
        : buf_(buf), fps_(fps), pad_(pad), mirrored_(mirrored), dark_(dark) {}

    bool running[2] = {true, true};
    size_t gap = kGroupGap;

    double now() override { return t_; }

    void wait() override {
        t_ += 0.004;
        for (int g = 0; g < 2; g++) {
            while (next_[g] <= t_) {
                next_[g] += 1.0 / fps_;
                if (running[g])
                    write_frame(g);
            }
        }
        if (uint64_t(t_ * 1000.0) % 20 < 4)
            churn();
    }

    void write_frame(int g) {
        const size_t slot = size_t(g) * 4 + count_[g] % 4;
        count_[g]++;
        const size_t hdr = header_at(slot, gap);
        const size_t frame = hdr + kHeaderBytes;
        const uint64_t ns = uint64_t(t_ * 1e9);
        memcpy(&buf_[hdr], &ns, 8);
        const double cx = (g == 0) != mirrored_ ? 150.0 : 250.0;
        for (size_t y = 0; y < kHeight; y++) {
            for (size_t x = 0; x < kWidth; x++) {
                const uint32_t noise = rand() % 8;
                const double r2 = ((double(x) - cx) * (double(x) - cx) + (double(y) - 200.0) * (double(y) - 200.0)) / 1600.0;
                uint32_t v;
                if (y < 4 || slot < dark_)
                    v = 2 + noise % 3;
                else if (r2 < 1.0)
                    v = 12 + noise;
                else
                    v = 40 + uint32_t(60.0 * std::exp(-r2 / 30.0)) + noise;
                buf_[frame + y * kStride + x] = uint8_t(v);
            }
            for (size_t x = kWidth; x < kStride; x++)
                buf_[frame + y * kStride + x] = pad_;
        }
    }

    void fill_all() {
        for (int i = 0; i < 8; i++)
            for (int g = 0; g < 2; g++)
                write_frame(g);
    }

private:
    uint32_t rand() {
        rng_ ^= rng_ << 13;
        rng_ ^= rng_ >> 7;
        rng_ ^= rng_ << 17;
        return uint32_t(rng_ >> 32);
    }

    void churn() {
        // A mostly black block with a thin noisy band, written again and again.
        for (size_t i = 0; i < kFrameBytes; i++)
            buf_[(12u << 20) + i] = (i / kStride) % 100 < 8 ? uint8_t(rand() % 255) : 0;
    }

    std::vector<uint8_t> &buf_;
    double fps_;
    double t_ = 0;
    double next_[2] = {0.0, 0.005};
    size_t count_[2] = {0, 0};
    uint64_t rng_ = 0x9e3779b97f4a7c15ull;
    uint8_t pad_;
    bool mirrored_;
    size_t dark_;
};

struct SimLook {
    bool found = false;
    Ring ring;
    Look look;
    std::vector<std::string> lines;
};

SimLook look_at_sim(uint8_t pad, bool mirrored, double fps, size_t dark, size_t gap = kGroupGap) {
    std::vector<uint8_t> buf(16u << 20, 0);
    Sim sim(buf, fps, pad, mirrored, dark);
    sim.gap = gap;
    // An old but eye-like picture in the heap, which the search must not pick.
    for (size_t y = 0; y < kHeight; y++)
        for (size_t x = 0; x < kWidth; x++)
            buf[0x100000 + y * kStride + x] = uint8_t(50 + (x + y) % 7);
    sim.fill_all();
    DmaArena arena(buf.data(), buf.size());
    for (size_t i = 0; i < size_t(50.0 * 90.0 / fps); i++)
        sim.wait();
    arena.note_block_changes();
    SimLook r;
    r.found = discover(arena, sim, [&](const std::string &l) { r.lines.push_back(l); }, &r.look, &r.ring);
    return r;
}

void find_ring(uint8_t pad, bool mirrored, double fps) {
    const SimLook r = look_at_sim(pad, mirrored, fps, 0);
    REQUIRE(r.found);
    CHECK(r.ring.pitch == kExpectedPitch);
    std::vector<size_t> expected;
    for (size_t k = 0; k < 8; k++)
        expected.push_back(header_at(k) + kHeaderBytes);
    CHECK(r.ring.off == expected);
    CHECK(r.ring.group == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(r.ring.both_groups);
    CHECK(r.look.candidates >= 8);
    CHECK(r.look.refresh_hz >= (fps < 20 ? 3.0 : 5.0));
    CHECK(r.look.slots == 8);
    CHECK(std::string(r.look.stopped_at).empty());
    CHECK(r.ring.reason.rfind("layout: group boundary before slot 4 (spacing 262208+64)", 0) == 0);
    CHECK(r.ring.reason.find("WARNING") == std::string::npos);
    const double clean = pad == 0 ? 0.001 : 0.51;
    for (double d : r.ring.pad_dirty)
        CHECK(d < clean);
}

// Tests the known place of the simulated ring, moved by the given bytes.
struct KnownLook {
    bool found = false;
    Ring ring;
    std::string why;
};

KnownLook known_place_in(std::vector<uint8_t> &buf, Sim &sim, int64_t left_off = 0, int64_t right_off = 0,
                         size_t pitch = kExpectedPitch) {
    const DmaArena arena(buf.data(), buf.size());
    KnownLook r;
    r.found = check_known_ring(arena, size_t(int64_t(header_at(0)) + left_off), size_t(int64_t(header_at(4)) + right_off),
                               pitch, sim, &r.why, &r.ring);
    return r;
}

// A simulated camera that ran for one second.
struct RunningSim {
    std::vector<uint8_t> buf = std::vector<uint8_t>(16u << 20, 0);
    Sim sim;
    explicit RunningSim(double fps = 90.0, size_t dark = 0, uint8_t pad = 0) : sim(buf, fps, pad, false, dark) {
        for (int i = 0; i < 250; i++)
            sim.wait();
    }
};

}

TEST_CASE("eye scan: finds the ring and the exact frame starts") { find_ring(0, false, 90.0); }

TEST_CASE("eye scan: finds the exact frame starts with old data in the padding") { find_ring(0x0c, false, 90.0); }

TEST_CASE("eye scan: the groups follow the layout, not the pictures") { find_ring(0, true, 90.0); }

TEST_CASE("eye scan: finds the ring of cameras at 15 fps") { find_ring(0, false, 15.0); }

TEST_CASE("eye scan: a search of memory that did not change finds no candidates") {
    std::vector<uint8_t> buf(4u << 20, 0);
    DmaArena arena(buf.data(), buf.size());
    arena.note_block_changes();
    struct Still : ScanClock {
        double t = 0;
        double now() override { return t; }
        void wait() override { t += 0.01; }
    } clock;
    Look look;
    Ring ring;
    CHECK_FALSE(discover(arena, clock, [](const std::string &) {}, &look, &ring));
    CHECK(look.candidates == 0);
    CHECK(std::string(look.stopped_at) == "no_candidates");
}

TEST_CASE("eye scan: a ring without all slots of a camera is not taken") {
    // With the headset off, one camera showed a picture in one slot only, and the walk stopped there: 5 slots.
    const SimLook r = look_at_sim(0, false, 90.0, 3);
    CHECK_FALSE(r.found);
    CHECK(r.look.slots == 5);
    CHECK(std::string(r.look.stopped_at) == "few_slots");
    auto has = [&](const std::string &prefix) {
        return std::any_of(r.lines.begin(), r.lines.end(), [&](const std::string &l) { return l.rfind(prefix, 0) == 0; });
    };
    CHECK(has("groups [0,1,1,1,1]: layout: group boundary before slot 1"));
    CHECK(has("not taken: each camera needs 4 slots"));
}

TEST_CASE("eye scan: a ring with a wrong frame start for one camera is not taken") {
    const SimLook r = look_at_sim(0, false, 90.0, 0, 0x8000);
    CHECK_FALSE(r.found);
    CHECK(std::string(r.look.stopped_at) == "bad_timestamps");
}

TEST_CASE("eye scan: the known place is taken with normal and with dark pictures") {
    std::vector<size_t> expected;
    for (size_t k = 0; k < 8; k++)
        expected.push_back(header_at(k) + kHeaderBytes);
    for (double fps : {15.0, 90.0}) {
        for (size_t dark : {size_t(0), size_t(4), size_t(8)}) {
            CAPTURE(fps);
            CAPTURE(dark);
            RunningSim s(fps, dark);
            const double t0 = s.sim.now();
            const KnownLook r = known_place_in(s.buf, s.sim);
            REQUIRE_MESSAGE(r.found, r.why);
            CHECK(r.ring.off == expected);
            CHECK(r.ring.group == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
            CHECK(r.ring.both_groups);
            CHECK(each_group_full(r.ring.group));
            CHECK(s.sim.now() - t0 < 3.0 / fps);
        }
    }
}

TEST_CASE("eye scan: the search alone does not find dark pictures") {
    const SimLook r = look_at_sim(0, false, 90.0, 8);
    CHECK_FALSE(r.found);
    CHECK(std::string(r.look.stopped_at) == "no_candidates");
}

TEST_CASE("eye scan: the known place matches the control block layout") {
    const babble::DspClient::Layout l;
    CHECK(l.ring_l + kHeaderBytes == 0x100);
    CHECK(l.ring_r - l.ring_l == kSlotsPerCamera * kExpectedPitch + kGroupGap);
    CHECK(l.slot_stride == kExpectedPitch);
}

TEST_CASE("eye scan: the known place is not taken when the cameras stopped, and is taken when they start again") {
    RunningSim s(90.0, 8);
    s.sim.running[0] = s.sim.running[1] = false;
    KnownLook r = known_place_in(s.buf, s.sim);
    CHECK_FALSE(r.found);
    CHECK(r.why == "the timestamps do not advance");
    for (int i = 0; i < 500; i++)
        s.sim.wait();
    r = known_place_in(s.buf, s.sim);
    CHECK_FALSE(r.found);
    CHECK(r.why == "no recent timestamps");
    s.sim.running[0] = s.sim.running[1] = true;
    for (int i = 0; i < 20; i++)
        s.sim.wait();
    CHECK(known_place_in(s.buf, s.sim).found);
}

TEST_CASE("eye scan: the known place needs both cameras") {
    for (int g : {0, 1}) {
        RunningSim s;
        s.sim.running[g] = false;
        const KnownLook r = known_place_in(s.buf, s.sim);
        CHECK_FALSE(r.found);
        CHECK(r.why == "the timestamps do not advance");
    }
}

TEST_CASE("eye scan: the known place is not taken with wrong headers") {
    // No ring there, a ring that moved, and only the ring of the second camera moved.
    for (auto [left, right] : {std::pair<int64_t, int64_t>{-0x200000, -0x200000}, {64, 64}, {512, 512}, {0, 0x8000}}) {
        CAPTURE(left);
        CAPTURE(right);
        RunningSim s;
        const KnownLook r = known_place_in(s.buf, s.sim, left, right);
        CHECK_FALSE(r.found);
        CHECK(r.why == "no recent timestamps");
    }
    // Another slot spacing, and a place outside the buffer.
    RunningSim s;
    CHECK_FALSE(known_place_in(s.buf, s.sim, 0, 0, kExpectedPitch + 64).found);
    CHECK(known_place_in(s.buf, s.sim, 0, 0x900000).why == "outside the buffer");
    // A timestamp in the future, and the same timestamp in two slots.
    auto stamp = [&](size_t slot, uint64_t t) { memcpy(&s.buf[header_at(slot)], &t, 8); };
    s.sim.running[0] = s.sim.running[1] = false;
    const uint64_t now = uint64_t(s.sim.now() * 1e9);
    stamp(2, now + 3600000000000ull);
    CHECK(known_place_in(s.buf, s.sim).why == "no recent timestamps");
    stamp(2, now - 5000000);
    stamp(3, now - 5000000);
    CHECK(known_place_in(s.buf, s.sim).why == "two slots have the same timestamp");
}

TEST_CASE("eye scan: the known place is not taken when a timestamp goes back between two looks") {
    // Both cameras still make frames, and all timestamps stay recent and different.
    struct Rewind : ScanClock {
        RunningSim s;
        int waits = 0;
        uint64_t stamp(size_t slot) {
            uint64_t t = 0;
            memcpy(&t, &s.buf[header_at(slot)], 8);
            return t;
        }
        double now() override { return s.sim.now(); }
        void wait() override {
            s.sim.wait();
            if (++waits > 1)
                return;
            // The newest slot can be newer than at the first look, so change an older one.
            size_t newest = 0;
            for (size_t k = 1; k < kSlotsPerCamera; k++)
                if (stamp(k) > stamp(newest))
                    newest = k;
            const size_t slot = (newest + kSlotsPerCamera - 2) % kSlotsPerCamera;
            const uint64_t t = stamp(slot) - 1000;
            memcpy(&s.buf[header_at(slot)], &t, 8);
        }
    } clock;
    const DmaArena arena(clock.s.buf.data(), clock.s.buf.size());
    Ring ring;
    std::string why;
    CHECK_FALSE(check_known_ring(arena, header_at(0), header_at(4), kExpectedPitch, clock, &why, &ring));
    CHECK(why == "a timestamp went back");
    CHECK(clock.waits == 1);
}

TEST_CASE("eye scan: the known place is not taken when the frames start at another place") {
    // The timestamps are right, but pixels are in the row padding, so the search must find the exact start.
    RunningSim s(90.0, 8, 3);
    const KnownLook r = known_place_in(s.buf, s.sim);
    CHECK_FALSE(r.found);
    CHECK(r.why == "pixels in the row padding");
}

TEST_CASE("eye scan: groups from the layout") {
    const size_t p = kExpectedPitch;
    std::vector<size_t> off;
    for (size_t k = 0; k < 8; k++)
        off.push_back(0x234100 + k * p + (k >= 4 ? 64 : 0));
    std::string why;
    CHECK(assign_groups(off, p, &why) == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(why.find("before slot 4") != std::string::npos);
    // A boundary in another position (a slot that did not refresh was dropped) still splits there.
    CHECK(assign_groups({off[1], off[2], off[3], off[4], off[5]}, p, nullptr) == std::vector<uint8_t>{0, 0, 0, 1, 1});
    // No boundary: 4 + 4 by address for a full ring, else nothing.
    std::vector<size_t> even;
    for (size_t k = 0; k < 8; k++)
        even.push_back(0x100000 + k * p);
    CHECK(assign_groups(even, p, nullptr) == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(assign_groups({even.begin(), even.begin() + 4}, p, nullptr).empty());
    CHECK(assign_groups({off[0], off[1], off[4], off[5] + 128}, p, nullptr).empty());
}

TEST_CASE("eye scan: a spacing measured one byte off still finds the boundary") {
    const std::vector<size_t> off = {0x234100, 0x274140, 0x2b4180, 0x2f41c0, 0x334240, 0x374280, 0x3b42c0, 0x3f4300};
    std::string why;
    CHECK(assign_groups(off, kExpectedPitch + 1, &why) == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(why.find("spacing 262208+64") != std::string::npos);
    CHECK(assign_groups(off, kExpectedPitch - 1, nullptr) == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(assign_groups({off[2], off[3], off[4]}, kExpectedPitch + 1, nullptr) == std::vector<uint8_t>{0, 0, 1});
}

TEST_CASE("eye scan: a full ring is always four and four") {
    const size_t p = kExpectedPitch;
    std::vector<size_t> jumbled, late;
    for (size_t k = 0; k < 8; k++) {
        jumbled.push_back(0x100000 + k * p + k * k);
        late.push_back(0x100000 + k * p + (k >= 5 ? 64 : 0));
    }
    CHECK(assign_groups(jumbled, p, nullptr).empty());
    const std::vector<uint8_t> sim = {0, 1, 0, 0, 1, 1, 1, 1};
    bool both = false;
    std::string why;
    CHECK(groups_for(jumbled, p, &sim, &both, &why) == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(both);
    CHECK(why.rfind("4 + 4 slots by address", 0) == 0);
    CHECK(why.find("WARNING") != std::string::npos);
    CHECK(groups_for(late, p, nullptr, &both, &why) == std::vector<uint8_t>{0, 0, 0, 0, 1, 1, 1, 1});
    CHECK(why.find("is not 4 + 4") != std::string::npos);
    // One camera streaming: one group.
    std::vector<size_t> four(late.begin(), late.begin() + 4);
    CHECK(groups_for(four, p, nullptr, &both, &why) == std::vector<uint8_t>{0, 0, 0, 0});
    CHECK_FALSE(both);
    CHECK(each_group_full({0, 0, 0, 0, 1, 1, 1, 1}));
    CHECK_FALSE(each_group_full({0, 1, 1, 1, 1}));
}

TEST_CASE("eye scan: the slot watcher accepts a frame only when it is stable") {
    std::vector<uint8_t> buf(4u << 20, 0);
    const std::vector<size_t> off = {0x1000 + kHeaderBytes, 0x100000 + kHeaderBytes};
    DmaArena arena(buf.data(), buf.size());
    SlotWatcher w;
    w.reset(arena, off);
    auto stamp = [&](size_t k, uint64_t t) { memcpy(&buf[off[k] - kHeaderBytes], &t, 8); };
    CHECK_FALSE(w.look(arena, 1000));
    CHECK(w.changed().empty());
    // Pixels without a new header are not a frame.
    buf[off[0]] ^= 0xff;
    CHECK_FALSE(w.look(arena, 1500));

    stamp(0, 123);
    CHECK(w.look(arena, 2000));
    REQUIRE(w.changed() == std::vector<size_t>{0});
    CHECK(w.stamp(0) == 123);
    CHECK_FALSE(w.ready(arena, 0, 2000, 0));   // The first look takes the fingerprint.
    CHECK_FALSE(w.look(arena, 3000));
    CHECK_FALSE(w.ready(arena, 0, 3000, 2000));
    CHECK(w.ready(arena, 0, 4000, 2000));
    buf[off[0] + kFrameBytes / 512 * 10] ^= 0xff;   // A sampled byte, so that the fingerprint sees it.
    CHECK_FALSE(w.confirm(arena, 0, 4000));
    CHECK(w.ready(arena, 0, 5000, 0));
    // The header changes during the copy.
    stamp(0, 124);
    CHECK_FALSE(w.confirm(arena, 0, 5000));
    CHECK(w.look(arena, 6000));
    CHECK_FALSE(w.ready(arena, 0, 6000, 0));
    CHECK(w.changed_ns(0) == 2000);
    CHECK(w.ready(arena, 0, 7000, 0));
    CHECK(w.confirm(arena, 0, 7000));
    CHECK(w.changed().empty());
    CHECK_FALSE(w.look(arena, 8000));

    // The slots come in the order of their timestamps.
    stamp(0, 301);
    stamp(1, 300);
    CHECK(w.look(arena, 9000));
    CHECK(w.changed() == std::vector<size_t>{1, 0});
    w.done(1);
    CHECK(w.changed() == std::vector<size_t>{0});
}

TEST_CASE("eye scan: the sampled lines show a change during and after the copy") {
    using Later = SlotWatcher::Later;
    std::vector<uint8_t> buf(4u << 20, 0);
    const std::vector<size_t> off = {0x1000 + kHeaderBytes, 0x100000 + kHeaderBytes};
    DmaArena arena(buf.data(), buf.size());
    SlotWatcher w;
    w.reset(arena, off);
    auto frame = [&](size_t k, uint64_t t) {
        memcpy(&buf[off[k] - kHeaderBytes], &t, 8);
        memset(&buf[off[k]], int(t), kFrameBytes);
        REQUIRE(w.look(arena, t * 1000));
    };
    frame(0, 1);
    frame(1, 2);
    w.sample(arena, 0);
    w.sample(arena, 1);
    CHECK(w.confirm_sample(arena, 0));
    CHECK(w.confirm_sample(arena, 1));
    CHECK(w.changed().empty());
    CHECK(w.look_again(arena, 0) == Later::Same);
    // Any 13 rows and the last row have a sampled line.
    for (size_t row : {size_t(0), size_t(100), size_t(200), kHeight - 13, kHeight - 1}) {
        CAPTURE(row);
        uint8_t *p = &buf[off[0] + row * kStride];
        const size_t bytes = std::min<size_t>(13, kHeight - row) * kStride;
        memset(p, 9, bytes);
        CHECK(w.look_again(arena, 0) == Later::Changed);
        CHECK(w.look_again(arena, 1) == Later::Same);
        memset(p, 1, bytes);
        CHECK(w.look_again(arena, 0) == Later::Same);
    }
    // A new frame that look() did not see yet is not a late change.
    const uint64_t next = 5;
    memcpy(&buf[off[0] - kHeaderBytes], &next, 8);
    memset(&buf[off[0]], 5, kFrameBytes);
    CHECK(w.look_again(arena, 0) == Later::Replaced);
    CHECK(w.look(arena, 5000));
    CHECK(w.header_ns(0) == 5000);

    // The pixels or the header change during the copy.
    w.sample(arena, 0);
    memset(&buf[off[0] + 200 * kStride], 6, 13 * kStride);
    CHECK_FALSE(w.confirm_sample(arena, 0));
    CHECK(w.same_header(arena, 0));
    w.sample(arena, 0);
    buf[off[0] - 1] ^= 1;
    CHECK_FALSE(w.confirm_sample(arena, 0));
    CHECK_FALSE(w.same_header(arena, 0));
    CHECK(w.changed() == std::vector<size_t>{0});
}

TEST_CASE("eye scan: only a frame that was read can show a late change") {
    using Later = SlotWatcher::Later;
    std::vector<uint8_t> buf(4u << 20, 0);
    const std::vector<size_t> off = {0x1000 + kHeaderBytes};
    DmaArena arena(buf.data(), buf.size());
    SlotWatcher w;
    w.reset(arena, off);
    auto frame = [&](uint64_t t) {
        memcpy(&buf[off[0] - kHeaderBytes], &t, 8);
        memset(&buf[off[0]], int(t), kFrameBytes);
        REQUIRE(w.look(arena, t * 1000));
    };
    frame(1);
    CHECK_FALSE(w.ready(arena, 0, 1000, 0));
    CHECK(w.confirm(arena, 0, 1000));
    CHECK(w.look_again(arena, 0) == Later::Same);
    memset(&buf[off[0]], 9, kFrameBytes);
    CHECK(w.look_again(arena, 0) == Later::Changed);
    // A new frame that no one wants goes over the one that was read.
    frame(2);
    w.done(0);
    CHECK(w.look_again(arena, 0) == Later::Replaced);
}

TEST_CASE("eye scan: the camera rate comes from the timestamps and follows a change") {
    CamRate r;
    uint64_t t = 1000000000ull;
    for (int i = 0; i < 120; i++, t += 16666667ull)
        r.push(t);
    CHECK(r.rate() == doctest::Approx(60.0).epsilon(0.01));
    // The camera goes to 10 fps: after 2 s, only the 10 fps frames are in the window.
    for (int i = 0; i < 21; i++, t += 100000000ull)
        r.push(t);
    CHECK(r.rate() == doctest::Approx(10.0).epsilon(0.05));
    // A frame out of order is skipped.
    CHECK(r.push(t - 500000000ull) == doctest::Approx(r.rate()));
    // A gap of more than 1 s starts again.
    r.push(t + 3000000000ull);
    CHECK(r.rate() == 0);
}

TEST_CASE("eye scan: the camera rate follows a change after two frames") {
    CamRate r;
    uint64_t t = 1000000000ull;
    auto frames = [&](int n, double fps) {
        for (int i = 0; i < n; i++)
            r.push(t += uint64_t(1e9 / fps));
    };
    for (const auto [from, to] : {std::pair{15.0, 90.0}, {90.0, 15.0}, {60.0, 72.0}, {96.0, 30.0}, {30.0, 80.0}}) {
        frames(200, from);
        CHECK(r.rate() == doctest::Approx(from).epsilon(0.01));
        frames(2, to);
        CHECK(r.rate() == doctest::Approx(to).epsilon(0.01));
        CHECK(r.take_missed() == 0);
    }
    // One long gap is two missed frames, and the rate stays.
    frames(200, 90);
    frames(1, 30);
    CHECK(r.take_missed() == 0);
    frames(1, 90);
    CHECK(r.take_missed() == 2);
    CHECK(r.rate() == doctest::Approx(90).epsilon(0.02));
}

TEST_CASE("eye scan: the frame period follows a faster camera at once") {
    CamRate r;
    uint64_t t = 1000000000ull;
    CHECK(r.period_ns() == 0);
    for (int i = 0; i < 30; i++)
        r.push(t += 66666667ull);
    CHECK(r.period_ns() == doctest::Approx(66666667.0).epsilon(0.001));
    // The mean over 2 s still shows the old rate, but the last gap shows the new one.
    r.push(t += 11111111ull);
    CHECK(r.rate() < 20);
    CHECK(r.period_ns() == 11111111ull);
    // One missed frame does not make the period long.
    for (int i = 0; i < 300; i++)
        r.push(t += 11111111ull);
    r.push(t += 22222222ull);
    CHECK(r.period_ns() < 11300000ull);
    // The period is not known after a gap of more than 1 s.
    r.push(t += 3000000000ull);
    CHECK(r.period_ns() == 0);
}

TEST_CASE("eye scan: pairs by timestamp") {
    StampPairer p;
    bool replaced = false;
    int dropped = -1;
    const uint64_t tol = 8000000;   // Half of a 60 fps period.
    // In sync, left first.
    p.put(0, 100000000, &replaced);
    CHECK(p.match(tol, &dropped) == StampPairer::Result::None);
    p.put(1, 100200000, &replaced);
    CHECK_FALSE(replaced);
    CHECK(p.match(tol, &dropped) == StampPairer::Result::Pair);
    CHECK(p.stamp(0) == 100000000);
    // The right camera skips a frame: the left frame is replaced without a pair.
    p.put(0, 116666667, &replaced);
    p.put(0, 133333333, &replaced);
    CHECK(replaced);
    // A right frame that is too far from the left one: the older side is dropped.
    p.put(1, 150000000, &replaced);
    CHECK(p.match(tol, &dropped) == StampPairer::Result::DroppedOne);
    CHECK(dropped == 0);
    p.put(0, 150100000, &replaced);
    CHECK(p.match(tol, &dropped) == StampPairer::Result::Pair);
}

TEST_CASE("eye scan: refine_start finds the first pixel behind a header") {
    // One frame with its 64-byte header, guessed one row and 64 bytes off, as the old crop did.
    std::vector<uint8_t> mem(2u << 20, 0);
    const size_t frame = 0x40000 + 64;
    for (size_t y = 0; y < kHeight; y++)
        for (size_t x = 0; x < kWidth; x++)
            mem[frame + y * kStride + x] = uint8_t(20 + (x * 3 + y * 7) % 50);
    const uint64_t stamp = 42;
    memcpy(&mem[frame - kHeaderBytes], &stamp, 8);
    const size_t guess = frame - kStride - kHeaderBytes;
    const size_t start = guess - kMarginRows * kStride;
    const size_t len = (kHeight + 2 * kMarginRows + 1) * kStride;
    const Refined r = refine_start(&mem[start], len, nullptr);
    CHECK(int64_t(guess) + r.shift == int64_t(frame));
    CHECK(r.pad_dirty < 0.001);
}

namespace {

// Two cameras and a reader in simulated time.
struct PlanSim {
    static constexpr uint64_t kPoll = 400000, kDelay = 4000000;
    WakePlan plan{kPoll};
    double fps = 90;
    uint64_t skew = 120000;          // The right camera writes this much later.
    int skip_right = 0;              // The right camera does not send this many frames.
    int64_t clock_error = 0;         // The timestamps are ahead of the real time by this much.
    uint64_t now = 1000000000, next = 1000000000, longest = 0, worst_wait = 0;
    uint64_t last[2] = {0, 0};
    std::vector<uint64_t> frames[2];   // The timestamps of the frames that the reader did not see yet.
    size_t looks = 0, seen[2] = {0, 0}, most_waiting = 0;

    void run(double seconds) {
        for (const uint64_t end = now + uint64_t(seconds * 1e9); now < end;) {
            for (; next < now + 100000000; next += uint64_t(1e9 / fps)) {
                frames[0].push_back(next);
                if (skip_right > 0)
                    skip_right--;
                else
                    frames[1].push_back(next);
            }
            looks++;
            for (int g = 0; g < 2; g++) {
                size_t n = 0;
                while (!frames[g].empty() && frames[g][0] + kDelay + (g ? skew : 0) <= now) {
                    worst_wait = std::max(worst_wait, now - frames[g][0] - kDelay - (g ? skew : 0));
                    plan.seen(g, frames[g][0] + uint64_t(clock_error), now);
                    last[g] = frames[g][0];
                    frames[g].erase(frames[g].begin());
                    seen[g]++;
                    n++;
                }
                most_waiting = std::max(most_waiting, n);
            }
            const bool have[2] = {last[0] > last[1], last[1] > last[0]};
            const uint64_t d = plan.sleep(now, false, have);
            longest = std::max(longest, d);
            now += d + 60000;   // The timer is a little late.
        }
    }
    void reset() { looks = longest = worst_wait = most_waiting = seen[0] = seen[1] = 0; }
};

}

TEST_CASE("eye scan: the wake plan sleeps until just before each frame") {
    for (const double fps : {15.0, 30.0, 60.0, 72.0, 80.0, 90.0, 96.0}) {
        PlanSim s;
        s.fps = fps;
        s.run(1);
        s.reset();
        s.run(10);
        CAPTURE(fps);
        CHECK(s.seen[1] >= size_t(fps * 10) - 1);
        CHECK(double(s.looks) < fps * 10 * 7);
        CHECK(s.longest < uint64_t(1e9 / fps));
        CHECK(s.worst_wait < 600000);
    }
}

TEST_CASE("eye scan: the wake plan does not need the right time in the timestamps") {
    for (const int64_t error : {8000000ll, 20000000ll, 30000000000ll, -900000000ll}) {
        PlanSim s;
        s.clock_error = error;
        s.run(1);
        s.reset();
        s.run(5);
        CAPTURE(error);
        CHECK(s.worst_wait < 600000);
        CHECK(double(s.looks) < 90 * 5 * 7);
    }
}

TEST_CASE("eye scan: the wake plan follows a new camera rate without lost frames") {
    const double rates[] = {15, 30, 60, 72, 80, 90, 96};
    for (const double from : rates) {
        for (const double to : rates) {
            PlanSim s;
            s.fps = from;
            s.run(2);
            s.fps = to;
            s.reset();
            s.run(1);
            CAPTURE(from);
            CAPTURE(to);
            CHECK(s.longest <= WakePlan::kMaxSleepNs);
            CHECK(s.most_waiting <= 3);   // The ring has four slots.
            s.reset();
            s.run(2);
            CHECK(s.worst_wait < 600000);
            CHECK(double(s.looks) < to * 2 * 7);
        }
    }
}

TEST_CASE("eye scan: the wake plan stays exact with a late, slow or stopped camera") {
    PlanSim s;
    s.skew = 3000000;
    s.run(2);
    s.reset();
    s.run(5);
    CHECK(s.worst_wait < 600000);
    CHECK(double(s.looks) < 90 * 5 * 11);
    // The right camera misses frames, and comes back.
    s.skip_right = 5;
    s.run(0.2);
    s.reset();
    s.run(2);
    CHECK(s.worst_wait < 600000);
    // Without frames the reader looks 200 times in a second.
    PlanSim t;
    t.run(1);
    t.next = t.now + 5000000000;
    t.frames[0].clear();
    t.frames[1].clear();
    t.run(0.5);
    t.reset();
    t.run(1);
    CHECK(t.looks <= 201);
}
