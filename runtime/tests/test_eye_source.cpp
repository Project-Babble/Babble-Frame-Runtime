// These tests run ScanEyeSource in real time against a simulated dsp_service.
#include <doctest/doctest.h>

#include "camera/eye/scan/scan_eye_source.h"
#include "eye_service_sim.h"

#include <cmath>
#include <functional>
#include <vector>

using namespace babble;
using json = nlohmann::json;

namespace {

std::string service_name() {
    static int n = 0;
    return "babble-eye-sim-" + std::to_string(getpid()) + "-" + std::to_string(n++);
}

// The source with a main loop that is faster than the one of the runtime, so that the tests are short.
struct Reader {
    explicit Reader(const std::string &service, const json &extra = json::object()) {
        cfg = {{"service", service}, {"poll_interval_us", 400}, {"ctrl_base_candidates", {"0x234000"}}};
        cfg.update(extra);
        src = std::make_unique<ScanEyeSource>(cfg, SourceDeps{"eye", threads, slot, stats});
    }

    // Collects pairs until `done` returns true, and returns false after `seconds`.
    bool run(double seconds, const std::function<bool()> &done) {
        const uint64_t end = mono_ns() + uint64_t(seconds * 1e9);
        while (mono_ns() < end) {
            src->tick(mono_ns());
            if (auto f = slot.wait_take(std::chrono::milliseconds(2))) {
                const int l = EyeServiceSim::tag(*f->left), r = EyeServiceSim::tag(*f->right);
                torn += (l < 0) + (r < 0);
                crossed += l >= 0 && r >= 0 && l != r;
                last_ns = mono_ns();
                pairs.push_back(std::move(*f));
                if (pairs.size() > 4)
                    pairs.erase(pairs.begin());   // The frames must go back to the pool.
                count++;
            }
            if (done())
                return true;
        }
        return false;
    }
    bool run_pairs(size_t n, double seconds) {
        const size_t want = count + n;
        return run(seconds, [&] { return count >= want; });
    }
    json stat() { return json::parse(stats.render()); }

    json cfg, threads = json::object();
    LatestSlot<StereoFrame> slot;
    StatsRegistry stats;
    std::vector<StereoFrame> pairs;
    size_t count = 0, torn = 0, crossed = 0;
    uint64_t last_ns = 0;
    std::unique_ptr<ScanEyeSource> src;
};

}

TEST_CASE("eye source: gives complete pairs from the known place and stops") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    REQUIRE(sim.start());
    Reader r(name);
    REQUIRE(r.run_pairs(60, 5));
    CHECK(r.torn == 0);
    CHECK(r.crossed == 0);
    const StereoFrame &f = r.pairs.back();
    CHECK(f.left->width == 400);
    CHECK(f.left->height == 400);
    CHECK(f.left->origin == FrameOrigin::EyeL);
    CHECK(f.right->origin == FrameOrigin::EyeR);
    CHECK(f.left->arrival_ns >= f.left->capture_ns + 2000000);
    CHECK(f.left->arrival_ns < f.left->capture_ns + 100000000);
    CHECK(r.src->streaming());

    r.src->set_tracking(false);
    r.run(0.05, [] { return false; });
    CHECK(r.src->activity() == SourceActivity::Off);
    r.src->set_tracking(true);
    CHECK(r.run_pairs(10, 5));
}

TEST_CASE("eye source: a crop takes its part of the picture") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    REQUIRE(sim.start());
    Reader r(name, {{"crop", {{"left", {10, 0, 300, 200}}, {"right", {0, 0, 400, 400}}}}});
    REQUIRE(r.run_pairs(5, 5));
    CHECK(r.pairs.back().left->width == 200);
    CHECK(r.pairs.back().left->height == 300);
    CHECK(r.pairs.back().right->size == 400 * 400);
    CHECK(r.torn == 0);
    CHECK(r.crossed == 0);
}

TEST_CASE("eye source: refuses a crop that is not in the picture") {
    for (const json &crop : {json{0, -8, 400, 400}, json{-1, 0, 400, 400}, json{0, 4294967288u, 400, 400},
                             json{0, 0, 0, 400}, json{1, 0, 400, 400}, json{"0", 0, 400, 400}, json{0, 0, 400}}) {
        Reader r(service_name(), {{"crop", {{"left", crop}}}});
        CHECK(r.src->activity() == SourceActivity::Fault);
        CHECK(r.src->last_error() == "eye crop left is outside the frame");
    }
}

TEST_CASE("eye source: a service that does not answer does not block the main thread") {
    const std::string name = service_name();
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path + 1, name.data(), name.size());
    const socklen_t len = socklen_t(offsetof(sockaddr_un, sun_path) + 1 + name.size());
    REQUIRE(bind(fd, reinterpret_cast<sockaddr *>(&a), len) == 0);
    REQUIRE(listen(fd, 0) == 0);
    {
        // The second reader finds a full queue.
        Reader r[2] = {Reader(name), Reader(name)};
        const uint64_t t0 = mono_ns();
        for (Reader &x : r) {
            x.src->tick(mono_ns());
            CHECK(x.src->activity() == SourceActivity::Starting);
            CHECK_FALSE(x.src->streaming());
        }
        sleep_ns(100000000);
        for (Reader &x : r)
            x.src->shutdown();
        CHECK(mono_ns() - t0 < 600000000);
    }
    ::close(fd);
}

TEST_CASE("eye source: does not stream before it found the ring") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    sim.running[0] = sim.running[1] = false;
    REQUIRE(sim.start());
    Reader r(name);
    r.run(0.4, [] { return false; });
    CHECK(std::string(r.src->state_name()) == "Searching");
    CHECK_FALSE(r.src->streaming());
    CHECK(r.src->activity() == SourceActivity::Starting);
    sim.running[0] = sim.running[1] = true;
    CHECK(r.run_pairs(1, 3));
    CHECK(r.src->streaming());
}

TEST_CASE("eye source: a pause in the middle of a frame gives no torn frames") {
    for (const auto order : {EyeServiceSim::Order::HeaderFirst, EyeServiceSim::Order::HeaderLast}) {
        const std::string name = service_name();
        EyeServiceSim sim(name);
        sim.order = order;
        sim.pause_us = 1500;
        sim.pause_every = 2;
        REQUIRE(sim.start());
        Reader r(name);
        REQUIRE(r.run_pairs(60, 5));
        CHECK(r.torn == 0);
        CHECK(r.crossed == 0);
        CHECK(r.stat()["eye.torn_frames"] == 0);
    }
}

TEST_CASE("eye source: an index word that is wrong does not stop the frames") {
    for (const auto index : {EyeServiceSim::Index::BeforeFrame, EyeServiceSim::Index::None}) {
        const std::string name = service_name();
        EyeServiceSim sim(name);
        sim.index = index;
        sim.pause_us = 1500;
        REQUIRE(sim.start());
        Reader r(name);
        // The first torn frames make the reader wait longer, but it does not look at each frame again.
        REQUIRE(r.run(10, [&] { return r.stat()["eye.torn_frames"] > 0; }));
        REQUIRE(r.run_pairs(40, 5));
        const size_t torn = r.torn;
        REQUIRE(r.run_pairs(40, 5));
        CHECK(r.torn <= torn + 1);
    }
}

TEST_CASE("eye source: an index word that becomes wrong later is found with the first torn frame") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    REQUIRE(sim.start());
    Reader r(name);
    REQUIRE(r.run_pairs(60, 5));
    CHECK(r.torn == 0);
    CHECK(r.stat()["eye.torn_frames"] == 0);
    sim.pause_us = 1500;
    sim.index = EyeServiceSim::Index::BeforeFrame;
    REQUIRE(r.run(10, [&] { return r.stat()["eye.torn_frames"] > 0; }));
    REQUIRE(r.run_pairs(40, 5));
    const size_t torn = r.torn;
    REQUIRE(r.run_pairs(40, 5));
    CHECK(r.torn <= torn + 1);
}

TEST_CASE("eye source: a long stall of the reader gives no torn frames") {
    // The tap runs on the reader thread, so its sleep stalls the reader until the writer uses the oldest slot again.
    struct Tap : IFrameTap {
        bool tap_wanted() const override { return true; }
        void tap_frames(const std::string &, const StereoFrame &f) override {
            torn += (EyeServiceSim::tag(*f.left) < 0) + (EyeServiceSim::tag(*f.right) < 0);
            if (++count > 50 && count % 12 == 0)
                sleep_ns(80000000ull + stalls++ % 8 * 500000ull);
        }
        std::atomic<size_t> count{0}, torn{0}, stalls{0};
    } tap;
    const std::string name = service_name();
    EyeServiceSim sim(name);
    sim.fps = 60;
    sim.order = EyeServiceSim::Order::HeaderLast;
    sim.pause_us = 1500;
    REQUIRE(sim.start());
    Reader r(name);
    r.src->set_frame_tap(&tap);
    REQUIRE(r.run(20, [&] { return tap.stalls >= 24; }));
    CHECK(tap.torn.load() == 0);
    CHECK(r.stat()["eye.torn_frames"] == 0);
    CHECK(r.stat()["eye.unchecked_frames"] > 0);
    r.src->shutdown();
}

TEST_CASE("eye source: one bad timestamp costs one frame") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    REQUIRE(sim.start());
    Reader r(name);
    REQUIRE(r.run_pairs(10, 5));
    const uint64_t bad = sim.frames[0] + 5;
    sim.bad_stamp_at[0] = bad;
    REQUIRE(r.run(1, [&] { return sim.frames[0] >= bad; }));
    CHECK(r.run_pairs(20, 0.6));
    const json s = r.stat();
    CHECK(s["eye.bad_stamps"] == 1);
    CHECK(s["eye.stale_frames"] == 0);
}

TEST_CASE("eye source: a camera clock with another time does not stop the frames") {
    for (const int64_t start : {100000000ll, -2000000000ll, 0ll}) {
        CAPTURE(start);
        const std::string name = service_name();
        EyeServiceSim sim(name);
        sim.stamp_offset_ns = start;
        REQUIRE(sim.start());
        Reader r(name);
        REQUIRE(r.run_pairs(20, 5));
        // The clock jumps ahead, back and to the right time.
        for (const int64_t offset : {30000000000ll, -5000000000ll, 0ll}) {
            CAPTURE(offset);
            sim.stamp_offset_ns = offset;
            REQUIRE(r.run_pairs(20, 0.6));
            const Frame &f = *r.pairs.back().left;
            CHECK(f.capture_ns <= f.arrival_ns);
            CHECK(f.capture_ns + 100000000 > f.arrival_ns);
            CHECK(r.src->camera_fps() == doctest::Approx(90).epsilon(0.1));
        }
        CHECK(r.torn + r.crossed == 0);
        CHECK(r.stat()["eye.restarts"] == 0);
    }
}

TEST_CASE("eye source: the camera rate is known at the start and follows a change") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    sim.fps = 30;
    REQUIRE(sim.start());
    Reader r(name);
    REQUIRE(r.run(3, [&] { return r.src->streaming(); }));
    CHECK(r.src->camera_fps() == doctest::Approx(30).epsilon(0.1));
    REQUIRE(r.run_pairs(10, 3));
    CHECK(r.src->camera_fps() == doctest::Approx(30).epsilon(0.1));
    const uint64_t change = mono_ns();
    sim.fps = 90;
    CHECK(r.run(1, [&] { return std::fabs(r.src->camera_fps() - 90) < 9; }));
    CHECK(mono_ns() - change < 400000000);
    sim.fps = 15;
    REQUIRE(r.run_pairs(12, 3));
    CHECK(r.src->camera_fps() == doctest::Approx(15).epsilon(0.1));
    CHECK(r.stat()["eye.missed_frames"] == 0);
}

TEST_CASE("eye source: the rate divisor skips pairs, and a tap still gets all of them") {
    struct Tap : IFrameTap {
        bool tap_wanted() const override { return wanted; }
        void tap_frames(const std::string &, const StereoFrame &f) override {
            torn += EyeServiceSim::tag(*f.left) < 0 || EyeServiceSim::tag(*f.left) != EyeServiceSim::tag(*f.right);
            count++;
        }
        std::atomic<bool> wanted{false};
        std::atomic<size_t> count{0}, torn{0};
    } tap;
    const std::string name = service_name();
    EyeServiceSim sim(name);
    REQUIRE(sim.start());
    Reader r(name, {{"rate_divisor", 3}});
    r.src->set_frame_tap(&tap);
    std::vector<int> tags;
    while (tags.size() < 10 && r.run_pairs(1, 3))
        tags.push_back(EyeServiceSim::tag(*r.pairs.back().left));
    REQUIRE(tags.size() == 10);
    CHECK(uint8_t(tags[9] - tags[0]) == 27);
    CHECK(tap.count == 0);
    CHECK(r.torn == 0);
    tap.wanted = true;
    const size_t before = r.count;
    REQUIRE(r.run(3, [&] { return tap.count >= 30; }));
    CHECK(r.count - before <= 12);
    CHECK(tap.torn == 0);
    r.src->shutdown();
}

TEST_CASE("eye source: each pair has the time to the next forwarded pair, also at a new camera rate") {
    for (const uint32_t divisor : {1u, 2u}) {
        CAPTURE(divisor);
        const std::string name = service_name();
        EyeServiceSim sim(name);
        sim.fps = 15;
        REQUIRE(sim.start());
        Reader r(name, {{"rate_divisor", divisor}});
        REQUIRE(r.run_pairs(10 / divisor, 5));
        CHECK(double(r.pairs.back().period_ns) == doctest::Approx(divisor * 1e9 / 15).epsilon(0.1));
        sim.fps = 90;
        // The first pair after the first short gap shows the new rate.
        uint64_t before = r.pairs.back().capture_ns;
        bool changed = false;
        for (int i = 0; i < 10 && !changed; i++) {
            REQUIRE(r.run_pairs(1, 1));
            const StereoFrame &f = r.pairs.back();
            changed = f.capture_ns - before < divisor * 40000000ull;
            before = f.capture_ns;
            if (changed)
                CHECK(double(f.period_ns) == doctest::Approx(divisor * 1e9 / 90).epsilon(0.1));
        }
        CHECK(changed);
    }
}

TEST_CASE("eye source: the frames come back soon after the cameras stopped") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    REQUIRE(sim.start());
    Reader r(name);
    REQUIRE(r.run_pairs(10, 5));
    sim.running[0] = sim.running[1] = false;
    r.run(2.5, [] { return false; });
    CHECK_FALSE(r.src->streaming());
    sim.running[0] = sim.running[1] = true;
    CHECK(r.run_pairs(10, 0.8));
    CHECK(r.src->streaming());
}

TEST_CASE("eye source: a failed search is a fault, and the frames still start at once") {
    const std::string name = service_name();
    EyeServiceSim sim(name);
    sim.running[0] = sim.running[1] = false;
    REQUIRE(sim.start());
    Reader r(name, {{"search_timeout_s", 0}});
    REQUIRE(r.run(4, [&] { return r.src->activity() == SourceActivity::Fault; }));
    CHECK(std::string(r.src->state_name()) == "Backoff");
    r.run(0.05, [] { return false; });
    CHECK(r.src->last_error() == "eye frame ring not found (no_candidates)");
    sim.running[0] = sim.running[1] = true;
    CHECK(r.run_pairs(10, 1));
    CHECK(r.src->last_error().empty());
}

TEST_CASE("eye source: connects again when the service starts again") {
    const std::string name = service_name();
    auto sim = std::make_unique<EyeServiceSim>(name);
    REQUIRE(sim->start());
    Reader r(name, {{"reopen_backoff_ms", {{"min", 200}, {"max", 400}}}});
    REQUIRE(r.run_pairs(10, 5));
    sim = std::make_unique<EyeServiceSim>(name);
    r.run(0.1, [] { return false; });
    REQUIRE(sim->start());
    CHECK(r.run_pairs(10, 4));
}

TEST_CASE("eye source: sees that the service closed the connection while it waits for the next search") {
    const std::string name = service_name();
    auto sim = std::make_unique<EyeServiceSim>(name);
    sim->running[0] = sim->running[1] = false;
    REQUIRE(sim->start());
    Reader r(name, {{"search_timeout_s", 0}, {"reopen_backoff_ms", {{"min", 200}, {"max", 60000}}}});
    // The waits grow to several seconds.
    REQUIRE(r.run(30, [&] { return r.stat()["eye.searches"] >= 5; }));
    REQUIRE(r.run(5, [&] { return std::string(r.src->state_name()) == "Backoff"; }));
    sim = std::make_unique<EyeServiceSim>(name);
    REQUIRE(sim->start());
    CHECK(r.run_pairs(10, 1.5));
}
