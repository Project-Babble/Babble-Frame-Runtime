#include <doctest/doctest.h>

#include "core/clock.h"
#include "model/dsp_eye.h"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace babble;

namespace {
constexpr uint64_t kMs = 1000000ull;
constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();
using Mode = DspPolicy::Mode;

uint64_t period_of(double hz) { return uint64_t(1e9 / hz); }

// A model of the eye guest in virtual time: it works on one pair and then takes the newest pair that is waiting.
struct ModelGuest : DspGuest {
    uint64_t *clock;
    std::function<uint64_t(uint64_t start)> finish;   // This gives the finish time of a pair that starts at start.
    bool broker = true, magic = true, mapped = false, bad = false, wrong = false;
    int opens = 0;
    uint64_t open_ns = 0;       // The time that a connect takes.
    uint64_t reported_ns = 0;   // The guest time to report, or 0 for the real time.
    mutable uint32_t done = 0, cur = 0, waiting = 0;
    mutable uint64_t cur_start = 0, cur_end = 0, last_ns = 0;
    uint32_t seq = 0;

    explicit ModelGuest(uint64_t *c) : clock(c), finish([](uint64_t s) { return s + 5 * kMs; }) {}
    void advance() const {
        while (cur && cur_end <= *clock) {
            done = cur;
            last_ns = cur_end - cur_start;
            cur = 0;
            if (waiting)
                start(std::exchange(waiting, 0u), cur_end);
        }
    }
    void start(uint32_t s, uint64_t t) const {
        cur = s;
        cur_start = t;
        cur_end = finish(t);
    }
    Open open(const std::string &, std::string *why) override {
        opens++;
        *clock += open_ns;
        mapped = broker && magic && !wrong;
        if (!mapped)
            *why = "no broker";
        seq = std::max(seq, done);
        return mapped ? Open::Ok : broker && wrong ? Open::WrongModel : Open::NoGuest;
    }
    void close() override { mapped = false; }
    bool ready() const override { return mapped; }
    bool alive() const override { return magic && !wrong; }
    uint32_t submit(const std::array<img::View, 2> &, uint64_t) override {
        advance();
        *clock += 300000;   // The copy into the slot.
        if (cur)
            waiting = ++seq;
        else
            start(++seq, *clock);
        return seq;
    }
    uint32_t done_seq() const override {
        advance();
        return done;
    }
    bool idle() const override { return done_seq() == seq; }
    uint64_t guest_ns() const override { return reported_ns ? reported_ns : last_ns; }
    bool read(uint32_t s, EyeKit::Result &r, EyeKit::Timing *) const override {
        if (done_seq() != s)
            return false;
        r.lid = {1.0, bad ? std::numeric_limits<double>::quiet_NaN() : 1.0};
        return true;
    }
};

// Feeds frames at the camera rate through a one-frame slot and a DspRunner in virtual time, as the pipeline does.
struct Sim {
    uint64_t now = 0, next_arrival = 0, worst_latency = 0;
    ModelGuest *guest;
    DspRunner runner;
    uint64_t cpu_ns = 1300000;
    int drops = 0, pairs = 0;
    uint64_t sleeps = 0;

    explicit Sim(DspPolicy::Params p = {})
        : guest(new ModelGuest(&now)),
          runner(std::unique_ptr<DspGuest>(guest), "sim", p,
                 DspRunner::Clock{[this] { return now; }, [this](uint64_t ns) { now += ns, sleeps++; }}, "test") {}

    // Runs frames at hz until the time `until`, and the source reports `reported_hz` as the frame period.
    void run(double hz, uint64_t until, double reported_hz = 0) {
        const uint64_t period = period_of(hz);
        const uint64_t told = period_of(reported_hz ? reported_hz : hz);
        next_arrival = std::max(next_arrival, now);
        while (next_arrival < until) {
            uint64_t arrival = next_arrival;
            now = std::max(now, arrival);
            // The slot keeps only the newest frame, so every older frame that arrived while busy is lost.
            while (arrival + period <= now && arrival + period < until) {
                arrival += period;
                drops++;
            }
            next_arrival = arrival + period;
            now += 200000;   // The flip and the resize before the eye kit.
            EyeKit::Result kr;
            EyeKit::Timing kt;
            if (!runner.run({}, arrival, told, kr, kt)) {
                now += cpu_ns;
                runner.cpu_ran(cpu_ns);
            }
            now += 100000;   // The filters after the eye kit.
            pairs++;
            worst_latency = std::max(worst_latency, now - arrival);
        }
    }
    uint64_t on_dsp() const { return runner.counts().pairs.get(); }
};
}

TEST_CASE("dsp policy: the wait leaves room for the CPU at every camera rate") {
    DspPolicy p;
    // These are 3 ms of CPU time and a 1 ms margin over two frame periods, and the wait is between 1 ms and 30 ms.
    CHECK(p.wait_budget(period_of(15)) == 30 * kMs);
    CHECK(p.wait_budget(period_of(48)) == 30 * kMs);
    CHECK(p.wait_budget(period_of(72)) == 2 * period_of(72) - 4 * kMs);
    CHECK(p.wait_budget(period_of(90)) == 2 * period_of(90) - 4 * kMs);
    CHECK(p.wait_budget(2 * kMs) == kMs);
    CHECK(p.deadline(100 * kMs, period_of(72)) == 100 * kMs + 2 * period_of(72) - 4 * kMs);
}

TEST_CASE("dsp policy: the CPU plan follows a slow run at once and forgets it in a few runs") {
    DspPolicy p;
    p.cpu_ran(6 * kMs);
    CHECK(p.cpu_ns() == 6 * kMs);
    p.cpu_ran(kMs);
    CHECK(p.cpu_ns() > 5 * kMs);
    for (int i = 0; i < 40; i++)
        p.cpu_ran(kMs);
    CHECK(p.cpu_ns() < kMs + kMs / 10);
}

TEST_CASE("dsp policy: a new connection probes before the pipeline waits for it") {
    DspPolicy p;
    CHECK(p.want_open(0));
    p.opened(0);
    CHECK(p.mode() == Mode::Probing);
    p.in_time(1 * kMs);
    p.in_time(2 * kMs);
    p.late(3 * kMs);   // A late probe starts the count again.
    p.in_time(4 * kMs);
    p.in_time(5 * kMs);
    CHECK(p.mode() == Mode::Probing);
    p.in_time(6 * kMs);
    CHECK(p.mode() == Mode::Active);
}

TEST_CASE("dsp policy: a short slowdown keeps the DSP and a long one moves to probing") {
    auto active = [] {
        DspPolicy p;
        p.opened(0);
        for (int i = 1; i <= 3; i++)
            p.in_time(i * kMs);
        REQUIRE(p.mode() == Mode::Active);
        return p;
    };
    DspPolicy p = active();
    // One late pair in ten for 10 s stays on the DSP.
    uint64_t t = 10 * kMs;
    for (int i = 0; i < 720; i++, t += 14 * kMs)
        i % 10 ? p.in_time(t) : p.late(t);
    CHECK(p.mode() == Mode::Active);
    // A run of 15 late pairs (200 ms at 72 Hz) stays on the DSP, and a run of 30 does not.
    for (int i = 0; i < 15; i++, t += 14 * kMs)
        p.late(t);
    CHECK(p.mode() == Mode::Active);
    for (int i = 0; i < 15; i++, t += 14 * kMs)
        p.late(t);
    CHECK(p.mode() == Mode::Probing);
    // No pair in time for over 1 s also moves to probing.
    p = active();
    p.in_time(900 * kMs);
    p.late(1800 * kMs);
    CHECK(p.mode() == Mode::Active);
    p.late(1901 * kMs);
    CHECK(p.mode() == Mode::Probing);
}

TEST_CASE("dsp policy: a guest that finishes nothing is stalled") {
    DspPolicy p;
    p.opened(0);
    for (int i = 1; i <= 3; i++)
        p.in_time(i * kMs);
    p.progress(10 * kMs);
    p.check_stall(400 * kMs, false);   // The guest has no pair, so it is not stalled.
    CHECK(p.mode() == Mode::Active);
    p.check_stall(200 * kMs, true);
    CHECK(p.mode() == Mode::Active);
    p.check_stall(261 * kMs, true);
    CHECK(p.mode() == Mode::Probing);
    CHECK(std::string(p.why()) == "stalled");
}

TEST_CASE("dsp policy: connect attempts wait for the retry and reopen times") {
    DspPolicy p;
    p.open_failed(0);
    CHECK_FALSE(p.want_open(999 * kMs));
    CHECK(p.want_open(1000 * kMs));
    p.opened(1000 * kMs);
    CHECK_FALSE(p.want_open(3999 * kMs));   // A probing guest that is still stalled reconnects after reopen_ns.
    CHECK(p.want_open(4001 * kMs));
    p.progress(4001 * kMs);
    CHECK_FALSE(p.want_open(5000 * kMs));
    p.lost(5000 * kMs, "gone");
    CHECK(p.mode() == Mode::Offline);
    CHECK_FALSE(p.want_open(5500 * kMs));
    CHECK(p.want_open(6000 * kMs));
}

TEST_CASE("dsp runner: a healthy guest takes almost every pair at every camera rate") {
    for (double hz : {15.0, 30.0, 48.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        s.run(hz, 10000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.on_dsp() >= uint64_t(s.pairs) - 4);
        CHECK(s.runner.policy().mode() == Mode::Active);
    }
}

TEST_CASE("dsp runner: a guest that takes most of a frame period still takes almost every pair") {
    // Worn at 72 Hz the real guest waits for Valve, so its round trip is about 11 ms with a tail to 14 ms.
    for (auto [hz, ms, tail] : {std::array<double, 3>{72, 11, 14}, {90, 9, 12}}) {
        CAPTURE(hz);
        Sim s;
        int n = 0;
        s.guest->finish = [&, ms = ms, tail = tail](uint64_t t) { return t + uint64_t((++n % 10 == 0 ? tail : ms) * kMs); };
        s.run(hz, 20000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.on_dsp() >= uint64_t(s.pairs) * 99 / 100);
        CHECK(s.worst_latency < 2 * period_of(hz));
        MESSAGE(hz, " Hz: ", s.on_dsp(), " of ", s.pairs, " on the DSP, missed ", s.runner.counts().missed.get(),
                ", probing ", s.runner.counts().probing.get());
    }
}

TEST_CASE("dsp runner: without a guest the CPU keeps the camera rate and connects once each second") {
    for (double hz : {15.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        s.guest->broker = false;
        s.run(hz, 10000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.on_dsp() == 0);
        CHECK(s.runner.counts().offline.get() == uint64_t(s.pairs));
        CHECK(s.guest->opens >= 10);
        CHECK(s.guest->opens <= 11);
    }
}

TEST_CASE("dsp runner: slow pairs are run on the CPU and the DSP stays in use") {
    for (double hz : {15.0, 48.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        int n = 0;
        s.guest->finish = [&](uint64_t t) { return t + (++n % 20 == 0 ? 40 : 5) * kMs; };
        s.run(hz, 20000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.runner.policy().mode() == Mode::Active);
        CHECK(s.runner.counts().mode_changes.get() == 2);   // These are Offline to Probing and Probing to Active.
        CHECK(s.on_dsp() > uint64_t(s.pairs) * 75 / 100);
        CHECK(s.runner.counts().late.get() > 0);   // The slow pairs finish on the DSP after the CPU ran them.
    }
}

TEST_CASE("dsp runner: a 200 ms pause does not leave the DSP") {
    for (double hz : {15.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        // The guest finishes nothing from 5.0 s to 5.2 s.
        s.guest->finish = [](uint64_t t) {
            const uint64_t end = t + 5 * kMs;
            return end > 5000 * kMs && t < 5200 * kMs ? 5200 * kMs + 5 * kMs : end;
        };
        s.run(hz, 10000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.runner.counts().mode_changes.get() == 2);
        CHECK(s.runner.counts().missed.get() <= uint64_t(0.25 * hz) + 1);
    }
}

TEST_CASE("dsp runner: a 2 s pause moves to probing and comes back soon after") {
    for (double hz : {15.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        s.guest->finish = [](uint64_t t) {
            const uint64_t end = t + 5 * kMs;
            return end > 5000 * kMs && t < 7000 * kMs ? 7000 * kMs + 5 * kMs : end;
        };
        s.run(hz, 7000 * kMs);
        CHECK(s.runner.policy().mode() == Mode::Probing);
        const uint64_t before = s.on_dsp();
        s.run(hz, 7500 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.runner.policy().mode() == Mode::Active);
        // The pipeline is back on the DSP within a few pairs of the end of the pause.
        CHECK(s.on_dsp() - before >= uint64_t(0.5 * hz) - 6);
    }
}

TEST_CASE("dsp runner: a hung guest costs no camera frames and is reconnected every few seconds") {
    for (double hz : {15.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        s.guest->finish = [](uint64_t t) { return t > 3000 * kMs ? kNever : t + 5 * kMs; };
        s.run(hz, 20000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.runner.policy().mode() == Mode::Probing);
        CHECK(s.guest->opens >= 5);   // These are the first connect and one reconnect each 3 s.
        CHECK(s.guest->opens <= 7);
    }
}

TEST_CASE("dsp runner: a guest that stops and starts again is used again") {
    Sim s;
    s.run(72, 3000 * kMs);
    REQUIRE(s.runner.policy().mode() == Mode::Active);
    s.guest->magic = false;
    s.run(72, 6000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Offline);
    s.guest->magic = true;
    const uint64_t before = s.on_dsp();
    s.run(72, 8000 * kMs);
    CHECK(s.drops == 0);
    CHECK(s.runner.policy().mode() == Mode::Active);
    CHECK(s.on_dsp() - before > 60);   // The connect at 7 s finds the guest, so most of the last second is on the DSP.
}

TEST_CASE("dsp runner: a guest that is too slow for the rate stays on the CPU without flapping") {
    // These guests finish each pair inside the wait, but cannot keep up with the frame rate.
    for (auto [hz, ms] : {std::array<double, 2>{72, 20}, {90, 11}}) {
        CAPTURE(hz);
        Sim s;
        s.guest->finish = [ms = ms](uint64_t t) { return t + uint64_t(ms * kMs); };
        s.run(hz, 20000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.runner.policy().mode() == Mode::Probing);
        CHECK(s.runner.counts().mode_changes.get() <= 1);
    }
}

TEST_CASE("dsp runner: a guest that slows down for good moves to the CPU, and back when it is fast again") {
    Sim s;
    s.run(72, 3000 * kMs);
    REQUIRE(s.runner.policy().mode() == Mode::Active);
    s.guest->finish = [](uint64_t t) { return t + 20 * kMs; };
    s.run(72, 6000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Probing);
    CHECK(std::string(s.runner.policy().why()) == "too slow");
    s.guest->finish = [](uint64_t t) { return t + 5 * kMs; };
    s.run(72, 7000 * kMs);
    CHECK(s.drops == 0);
    CHECK(s.runner.policy().mode() == Mode::Active);
}

TEST_CASE("dsp runner: a round trip longer than the guest time does not flap") {
    // The real guest reports about 5 ms of compute, but its round trip is longer because it waits for Valve.
    for (double hz : {60.0, 72.0, 90.0})
        for (double rtt : {10.8, 11.5, 14.0, 18.0, 27.0}) {
            CAPTURE(hz);
            CAPTURE(rtt);
            Sim s;
            s.cpu_ns = 2 * kMs;
            s.guest->reported_ns = 5 * kMs;
            s.guest->finish = [rtt = rtt](uint64_t t) { return t + uint64_t(rtt * kMs); };
            s.run(hz, 60000 * kMs);
            CHECK(s.drops == 0);
            CHECK(s.runner.counts().mode_changes.get() <= 8);
            if (uint64_t((rtt + 0.6) * kMs) < period_of(hz)) {
                CHECK(s.runner.counts().mode_changes.get() == 2);
                CHECK(s.on_dsp() >= uint64_t(s.pairs) * 99 / 100);
            }
        }
}

TEST_CASE("dsp runner: controller work moves the eyes to the CPU a few times and not again and again") {
    // The round trip is 27 ms for 1.5 s in every 3 s, and the guest still reports 5 ms.
    for (double hz : {60.0, 72.0, 90.0}) {
        CAPTURE(hz);
        Sim s;
        s.cpu_ns = 2 * kMs;
        s.guest->reported_ns = 5 * kMs;
        s.guest->finish = [](uint64_t t) { return t + (t / kMs % 3000 < 1500 ? 27 : 9) * kMs; };
        s.run(hz, 120000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.runner.counts().mode_changes.get() <= 20);
        MESSAGE(hz, " Hz: mode changes in 2 minutes ", s.runner.counts().mode_changes.get());
    }
}

TEST_CASE("dsp runner: the hold after a failure grows and becomes short after a steady stay") {
    DspPolicy p;
    uint64_t t = 0;
    p.opened(t);
    auto recover = [&] {
        const uint64_t from = t;
        while (p.mode() == Mode::Probing)
            p.in_time(t += 14 * kMs);
        return t - from;
    };
    auto fail = [&] {
        while (p.mode() == Mode::Active)
            p.late(t += 14 * kMs);
    };
    CHECK(recover() == 3 * 14 * kMs);   // A new connection has no hold.
    for (uint64_t hold : {1000, 2000, 4000, 8000, 16000, 30000, 30000}) {
        fail();
        const uint64_t took = recover();
        CHECK(took >= hold * kMs);
        CHECK(took < (hold + 14) * kMs);
    }
    for (int i = 0; i < 3000; i++)
        p.in_time(t += 14 * kMs);
    fail();
    CHECK(recover() < 1014 * kMs);
}

TEST_CASE("dsp runner: one slow pair costs only a few pairs") {
    for (double hz : {60.0, 72.0, 90.0})
        for (double rtt : {10.8, 11.5, 12.5})
            for (double cpu : {2.0, 3.5, 5.0}) {
                const double r = hz == 90 ? 9.0 : rtt;
                CAPTURE(hz);
                CAPTURE(r);
                CAPTURE(cpu);
                Sim s;
                s.cpu_ns = uint64_t(cpu * kMs);
                s.guest->reported_ns = 5 * kMs;
                bool hit = false;
                s.guest->finish = [&](uint64_t t) {
                    const bool slow = !hit && t > 5000 * kMs;
                    hit |= slow;
                    return t + uint64_t((slow ? 26.8 : r) * kMs);
                };
                s.run(hz, 4900 * kMs);
                const uint64_t missed = s.runner.counts().missed.get();
                s.run(hz, 9000 * kMs);
                CHECK(s.drops == 0);
                CHECK(s.runner.counts().missed.get() - missed <= 4);
                CHECK(s.runner.counts().mode_changes.get() == 2);
            }
}

TEST_CASE("dsp runner: a result that is not a number runs on the CPU") {
    Sim s;
    s.run(72, 3000 * kMs);
    REQUIRE(s.runner.policy().mode() == Mode::Active);
    const uint64_t before = s.on_dsp();
    s.guest->bad = true;
    s.run(72, 3200 * kMs);
    CHECK(s.on_dsp() == before);
    CHECK(s.runner.counts().bad.get() > 10);
    CHECK(s.runner.counts().missed.get() >= s.runner.counts().bad.get());
    s.guest->bad = false;
    s.run(72, 6000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Active);
}

TEST_CASE("dsp runner: a wait uses few wakeups and adds little time") {
    // The round trips are spread over 9 ms to 13 ms, or change at once from 11 ms to 6 ms.
    for (bool step : {false, true}) {
        CAPTURE(step);
        Sim s;
        uint64_t n = 0;
        s.guest->finish = [&](uint64_t t) {
            const uint64_t ns = step ? (t < 10000 * kMs ? 11 : 6) * kMs : 9 * kMs + (n * 7919 % 4000) * 1000;
            n++;
            return t + ns;
        };
        s.run(72, 20000 * kMs);
        CHECK(s.drops == 0);
        CHECK(s.on_dsp() >= uint64_t(s.pairs) * 99 / 100);
        CHECK(s.sleeps < uint64_t(s.pairs) * 40);
        const double each = double(s.sleeps) / s.pairs;
        MESSAGE(each, " sleeps for each pair");
    }
}

TEST_CASE("dsp runner: the wait ends soon after the guest is done") {
    Sim s;
    uint64_t done_at = 0, late = 0, pairs = 0;
    int n = 0;
    s.guest->finish = [&](uint64_t t) { return done_at = t + (9 + (n++ * 3) % 5) * kMs; };
    for (int i = 0; i < 1000; i++) {
        s.run(72, s.next_arrival + 1);
        if (i < 100 || s.now < done_at + 100000)   // The filters after the eye kit take 0.1 ms.
            continue;
        late += s.now - 100000 - done_at;
        pairs++;
    }
    REQUIRE(pairs > 800);
    CHECK(late / pairs < 150000);
}

TEST_CASE("dsp runner: the state line tells where the eyes run") {
    Sim s;
    auto line = [&] { return s.runner.state_line(s.now, s.now); };
    CHECK(s.runner.state_line(s.now, 0) == "The eye cameras are not running.");
    // The first pair can still run when another thread asks.
    CHECK(s.runner.state_line(5000000 * kMs, 5000000 * kMs).starts_with("On the CPU now"));
    s.guest->broker = false;
    s.run(72, 500 * kMs);
    CHECK(line() == "On the CPU now: no guest. Still looks for the DSP.");
    CHECK(s.runner.state_line(s.now, s.now, true) == "On the CPU. H2 gives no eye guest.");
    s.guest->broker = true;
    s.run(72, 3000 * kMs);
    CHECK(s.runner.state_line(s.now, s.now, true) == "On the DSP now.");
    s.run(72, 200000 * kMs);
    CHECK(line() == "On the DSP for 3 min, with 100% of the pairs in the last minute.");
    s.guest->finish = [](uint64_t t) { return t + 40 * kMs; };
    s.run(72, 330000 * kMs);
    CHECK(line() == "On the CPU for 2 min: too slow. Still testing the DSP.");
    s.runner.turn_off("The DSP is turned off.");
    CHECK(line() == "On the CPU. The DSP is turned off.");
    CHECK_FALSE(s.guest->mapped);
    s.guest->finish = [](uint64_t t) { return t + 5 * kMs; };
    s.run(72, 330100 * kMs);
    CHECK(line() == "On the CPU now: turned off. Still looks for the DSP.");
    s.run(72, 333000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Active);
}

TEST_CASE("dsp runner: the values for the DSP page follow the processor and the guest") {
    Sim s;
    s.run(72, 3000 * kMs);
    DspRunner::Info i = s.runner.info(s.now, s.now);
    CHECK(i.on_dsp);
    CHECK(i.same_model == true);
    CHECK_FALSE(i.missed);   // No full minute passed.
    REQUIRE(i.pair_ns);
    CHECK(*i.pair_ns > 5 * kMs);   // The guest needs 5 ms.
    CHECK(*i.pair_ns < 7 * kMs);
    s.run(72, 130000 * kMs);
    CHECK(s.runner.info(s.now, s.now).missed == 0);
    s.guest->wrong = true;
    s.run(72, 145000 * kMs);
    i = s.runner.info(s.now, s.now);
    CHECK_FALSE(i.on_dsp);
    CHECK(i.same_model == false);
    CHECK_FALSE(i.missed);
    CHECK(i.pair_ns == s.cpu_ns);
    s.runner.turn_off("The DSP is turned off.");
    i = s.runner.info(s.now, s.now);
    CHECK_FALSE(i.on_dsp);
    CHECK_FALSE(i.same_model);
    CHECK_FALSE(i.pair_ns);
    CHECK_FALSE(i.missed);
}

TEST_CASE("dsp runner: without new pairs for 1 s the state and the values are not shown") {
    Sim s;
    s.run(72, 130000 * kMs);
    const uint64_t last = s.now;
    CHECK(s.runner.info(last + 900 * kMs, last).pairs);
    CHECK(s.runner.info(last + 900 * kMs, last).missed == 0);
    CHECK(s.runner.state_line(last + 900 * kMs, last).starts_with("On the DSP for 2 min"));
    CHECK(s.runner.state_line(last + 1100 * kMs, last) == "The eye cameras are not running.");
    const uint64_t later = last + 600000 * kMs;
    CHECK(s.runner.state_line(later, last) == "The eye cameras are not running.");
    CHECK(s.runner.state_line(later, last, true) == "The eye cameras are not running.");
    const DspRunner::Info i = s.runner.info(later, last);
    CHECK_FALSE(i.pairs);
    CHECK_FALSE(i.on_dsp);
    CHECK_FALSE(i.same_model);
    CHECK_FALSE(i.pair_ns);
    CHECK_FALSE(i.missed);
}

TEST_CASE("dsp runner: a guest for another eye model is never used and the settings row says so") {
    Sim s;
    s.guest->wrong = true;
    s.run(72, 5000 * kMs);
    CHECK(s.drops == 0);
    CHECK(s.on_dsp() == 0);
    CHECK(s.guest->seq == 0);
    CHECK(s.runner.policy().mode() == Mode::Offline);
    const std::string line = "On the CPU. The DSP guest and BFR have different eye models.";
    CHECK(s.runner.state_line(s.now, s.now) == line);
    CHECK(s.runner.state_line(s.now, s.now, true) == line);
    // The right guest is used soon after it starts, and a change back to a wrong one stops the use at once.
    CHECK(s.guest->opens == 1);   // The broker logs each connect, so BFR asks only once in 10 s.
    s.guest->wrong = false;
    s.run(72, 12000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Active);
    CHECK(s.runner.state_line(s.now, s.now) == "On the DSP now.");
    const uint64_t before = s.on_dsp();
    s.guest->wrong = true;
    s.run(72, 14000 * kMs);
    CHECK(s.on_dsp() == before);
    CHECK(s.runner.state_line(s.now, s.now) == line);
}

TEST_CASE("dsp runner: one late pair after a pause does not leave the DSP") {
    Sim s;
    s.run(72, 3000 * kMs);
    REQUIRE(s.runner.policy().mode() == Mode::Active);
    // The headset is off for 10 s, and the first pair after that is late.
    s.now += 10000 * kMs;
    const uint64_t from = s.now;
    s.guest->finish = [from](uint64_t t) { return t + (t < from + 5 * kMs ? 40 : 5) * kMs; };
    s.run(72, from + 2000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Active);
    CHECK(s.runner.counts().mode_changes.get() == 2);
}

TEST_CASE("dsp runner: long round trips at a low camera rate do not block a fast guest at a high rate") {
    Sim s;
    s.guest->finish = [](uint64_t t) { return t + 22 * kMs; };
    s.run(30, 5000 * kMs);
    REQUIRE(s.runner.policy().mode() == Mode::Active);
    s.guest->finish = [](uint64_t t) { return t + 5 * kMs; };
    s.run(90, 10000 * kMs);
    const uint64_t before = s.on_dsp();
    s.run(90, 20000 * kMs);
    CHECK(s.runner.policy().mode() == Mode::Active);
    CHECK(s.on_dsp() - before > 890);
}

TEST_CASE("dsp runner: one slow run on the CPU does not leave the DSP") {
    for (double cpu : {15.0, 26.0}) {
        CAPTURE(cpu);
        Sim s;
        s.guest->finish = [](uint64_t t) { return t + (t > 5010 * kMs && t < 5020 * kMs ? 40 : 11) * kMs; };
        s.run(72, 5010 * kMs);
        s.cpu_ns = uint64_t(cpu * kMs);
        s.run(72, 5020 * kMs);
        s.cpu_ns = 1300000;
        const uint64_t missed = s.runner.counts().missed.get();
        s.run(72, 10000 * kMs);
        MESSAGE(cpu, " ms on the CPU: ", s.runner.counts().missed.get() - missed, " more missed pairs");
        CHECK(s.runner.counts().mode_changes.get() == 2);
        CHECK(s.runner.counts().missed.get() - missed <= 12);
    }
}

TEST_CASE("dsp runner: a broker that hangs costs few camera frames") {
    Sim s;
    s.guest->broker = false;
    s.guest->open_ns = 100 * kMs;
    s.run(72, 60000 * kMs);
    CHECK(s.drops <= 50);
}

TEST_CASE("dsp eye: a broker that sends nothing holds the caller for only a short time") {
    const std::string path =
        (std::filesystem::temp_directory_path() / ("babble-dsp-mute-" + std::to_string(getpid()))).string();
    unlink(path.c_str());
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
    REQUIRE(bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0);
    REQUIRE(listen(fd, 1) == 0);
    DspEye d(1);
    std::string why;
    const uint64_t t0 = mono_ns();
    CHECK(d.open(path, &why) == DspGuest::Open::NoGuest);
    CHECK(mono_ns() - t0 < 500 * kMs);
    CHECK(why == "the broker sent no buffer");
    ::close(fd);
    unlink(path.c_str());
}

TEST_CASE("dsp runner: camera rate changes keep the rate, also before the source sees them") {
    Sim s;
    s.run(15, 3000 * kMs);
    s.run(90, 3500 * kMs, 15);   // The source still reports 15 fps for up to 0.5 s.
    s.run(90, 6000 * kMs);
    s.run(30, 6500 * kMs, 90);
    s.run(30, 9000 * kMs);
    s.run(72, 9500 * kMs, 30);
    s.run(72, 12000 * kMs);
    CHECK(s.drops == 0);
    CHECK(s.runner.policy().mode() == Mode::Active);
    CHECK(s.runner.counts().mode_changes.get() == 2);
}

namespace {
constexpr uint64_t kModel = 0x0123456789abcdefull;

// A fake eye guest and broker on a memfd, with the same wire layout as the real guest.
struct WireGuest {
    int fd = -1, listen_fd = -1;
    uint8_t *map = nullptr;
    volatile uint32_t *w = nullptr;
    std::string path;
    std::atomic<bool> quit{false}, hang{false};
    std::atomic<int> delay_us{2000};
    std::thread guest, broker;

    WireGuest() {
        fd = memfd_create("dsp-eye-test", MFD_CLOEXEC);
        REQUIRE(ftruncate(fd, DspEye::kMapOffset + off_t(DspEye::kMapBytes)) == 0);
        map = static_cast<uint8_t *>(
            mmap(nullptr, DspEye::kMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, DspEye::kMapOffset));
        REQUIRE(map != MAP_FAILED);
        w = reinterpret_cast<volatile uint32_t *>(map);
        w[DspEye::GSelftest] = 1;
        w[DspEye::GModelHi] = uint32_t(kModel >> 32);
        w[DspEye::GModelLo] = uint32_t(kModel);
        w[DspEye::GMagic] = DspEye::kGuestMagic;
        path = (std::filesystem::temp_directory_path() / ("babble-dsp-test-" + std::to_string(getpid()))).string();
        unlink(path.c_str());
        listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
        REQUIRE(bind(listen_fd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0);
        REQUIRE(listen(listen_fd, 4) == 0);
        guest = std::thread([this] { run_guest(); });
        broker = std::thread([this] { run_broker(); });
    }
    ~WireGuest() {
        quit = true;
        guest.join();
        broker.join();
        ::close(listen_fd);
        unlink(path.c_str());
        munmap(map, DspEye::kMapBytes);
        ::close(fd);
    }
    void run_guest() {
        uint32_t done = 0;
        while (!quit) {
            const uint32_t seq = w[DspEye::HSeq], slot = w[DspEye::HSlot];
            if (hang || w[DspEye::HMagic] != DspEye::kHostMagic || seq == done) {
                usleep(50);
                continue;
            }
            w[DspEye::GBusy] = slot + 1;
            usleep(delay_us);
            const float out[12] = {float(seq), 1, 2, 3, 4, 5, float(map[0x1000 + slot * DspEye::kSlotBytes]), 7, 8, 9,
                                   10, 11};
            std::memcpy(const_cast<uint32_t *>(w + DspEye::kOutputs), out, sizeof out);
            w[DspEye::GTotal] = uint32_t(delay_us * 1843);
            __sync_synchronize();
            done = seq;
            w[DspEye::GDoneSeq] = seq;
            w[DspEye::GBusy] = 0;
        }
    }
    void run_broker() {
        while (!quit) {
            pollfd p{listen_fd, POLLIN, 0};
            if (poll(&p, 1, 20) != 1)
                continue;
            int c = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
            char byte = 'B';
            iovec iov{&byte, 1};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
            msghdr m{};
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = control;
            m.msg_controllen = sizeof control;
            cmsghdr *h = CMSG_FIRSTHDR(&m);
            h->cmsg_level = SOL_SOCKET;
            h->cmsg_type = SCM_RIGHTS;
            h->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(h), &fd, sizeof fd);
            sendmsg(c, &m, 0);
            ::close(c);
        }
    }
};

std::array<img::View, 2> test_views(std::vector<uint8_t> &px, uint8_t value) {
    px.assign(400 * 400, value);
    const img::View v{px.data(), 400, 400, 400};
    return {v, v};
}

bool wait_done(DspEye &d, uint32_t seq) {
    for (int i = 0; i < 2000 && d.done_seq() != seq; i++)
        usleep(100);
    return d.done_seq() == seq;
}
}

TEST_CASE("dsp eye: open fails without a broker and without a guest") {
    DspEye d(kModel);
    std::string why;
    CHECK(d.open("/nonexistent/babble-dsp.sock", &why) == DspGuest::Open::NoGuest);
    CHECK(why.find("no broker") == 0);
    WireGuest g;
    g.w[DspEye::GMagic] = 0;
    CHECK(d.open(g.path, &why) == DspGuest::Open::NoGuest);
    CHECK(why == "no eye guest in the compute slot");
    CHECK_FALSE(d.ready());
}

TEST_CASE("dsp eye: a guest with an old wire or another model is refused before the host writes to it") {
    WireGuest g;
    std::string why;
    auto refused = [&](uint64_t model) {
        DspEye d(model);
        const bool wrong = d.open(g.path, &why) == DspGuest::Open::WrongModel;
        return wrong && !d.ready() && g.w[DspEye::HMagic] == 0 && g.w[DspEye::HSeq] == 0;
    };
    CHECK(refused(kModel + 1));
    CHECK(why == "the guest has eye model 0123456789abcdef and BFR has 0123456789abcdf0");
    CHECK(refused(0));
    // The guest of BFR 1.3 has the old magic word and leaves the model words at 0.
    g.w[DspEye::GMagic] = DspEye::kOldGuestMagic;
    CHECK(refused(kModel));
    g.w[DspEye::GModelHi] = 0;
    g.w[DspEye::GModelLo] = 0;
    CHECK(refused(kModel));
    CHECK(refused(0));
    g.w[DspEye::GMagic] = DspEye::kGuestMagic;
    CHECK(refused(0));
    // Another guest that takes the slot later also ends the connection.
    g.w[DspEye::GModelHi] = uint32_t(kModel >> 32);
    g.w[DspEye::GModelLo] = uint32_t(kModel);
    DspEye d(kModel);
    REQUIRE(d.open(g.path, &why) == DspGuest::Open::Ok);
    CHECK(d.alive());
    g.w[DspEye::GModelLo] = 0;
    CHECK_FALSE(d.alive());
}

TEST_CASE("dsp eye: the model id changes with each model file and with the crop") {
    namespace fs = std::filesystem;
    const fs::path a = fs::temp_directory_path() / ("babble-dsp-id-a-" + std::to_string(getpid()));
    const fs::path b = fs::temp_directory_path() / ("babble-dsp-id-b-" + std::to_string(getpid()));
    std::ofstream(a) << "abc";
    std::ofstream(b) << "";
    const uint64_t id = dsp_eye_model_id(a, b, 96);
    CHECK(id == 0x557381b1b61357a7ull);
    CHECK(dsp_eye_model_id(b, a, 96) != id);
    CHECK(dsp_eye_model_id(a, b, 128) != id);
    CHECK(dsp_eye_model_id(a, "/nonexistent/model.pte", 96) == 0);
    fs::remove(a);
    fs::remove(b);
}

TEST_CASE("dsp eye: a pair goes through the wire and comes back with its result") {
    WireGuest g;
    DspEye d(kModel);
    std::string why;
    REQUIRE(d.open(g.path, &why) == DspGuest::Open::Ok);
    std::vector<uint8_t> px;
    const uint32_t seq = d.submit(test_views(px, 77), mono_ns());
    REQUIRE(wait_done(d, seq));
    EyeKit::Result r;
    REQUIRE(d.read(seq, r, nullptr));
    CHECK(r.lid[0] == double(seq));
    CHECK(r.lid[1] == 77.0);   // The guest read the first pixel of the slot that the host filled.
    CHECK(r.squint == std::array<double, 2>{4, 10});
    CHECK(r.mm == std::array<double, 2>{5, 11});
    CHECK(d.idle());
    CHECK(d.guest_ns() > kMs);
    // A result of another guest is refused, also for the right pair.
    g.w[DspEye::GModelLo] = 0;
    CHECK_FALSE(d.read(seq, r, nullptr));
    g.w[DspEye::GModelLo] = uint32_t(kModel);
    CHECK(d.read(seq, r, nullptr));
    // A second connection starts after the last sequence number.
    DspEye d2(kModel);
    REQUIRE(d2.open(g.path, &why) == DspGuest::Open::Ok);
    const uint32_t seq2 = d2.submit(test_views(px, 1), mono_ns());
    CHECK(seq2 == seq + 1);
}

TEST_CASE("dsp eye: a new pair never goes into the slot of the guest or the newest pair") {
    WireGuest g;
    DspEye d(kModel);
    std::string why;
    REQUIRE(d.open(g.path, &why) == DspGuest::Open::Ok);
    g.delay_us = 20000;
    std::vector<uint8_t> px;
    d.submit(test_views(px, 1), mono_ns());
    for (int i = 0; i < 100 && !g.w[DspEye::GBusy]; i++)
        usleep(100);
    const uint32_t busy = g.w[DspEye::GBusy];
    REQUIRE(busy);
    uint32_t last = g.w[DspEye::HSlot];
    for (int i = 0; i < 6; i++) {
        d.submit(test_views(px, uint8_t(i)), mono_ns());
        const uint32_t slot = g.w[DspEye::HSlot];
        CHECK(slot + 1 != busy);
        CHECK(slot != last);
        last = slot;
    }
}

TEST_CASE("dsp eye: the runner uses a real guest and falls back when it hangs or stops") {
    WireGuest g;
    DspRunner r(std::make_unique<DspEye>(kModel), g.path, {},
                DspRunner::Clock{mono_ns, [](uint64_t ns) { sleep_ns(ns); }}, "test");
    std::vector<uint8_t> px;
    const auto views = test_views(px, 5);
    auto pairs = [&](int n) {
        int on_dsp = 0;
        uint64_t arrival = mono_ns();
        for (int i = 0; i < n; i++, arrival += period_of(72)) {
            const uint64_t now = mono_ns();
            if (now < arrival)
                sleep_ns(arrival - now);
            EyeKit::Result kr;
            EyeKit::Timing kt;
            if (r.run(views, arrival, period_of(72), kr, kt))
                on_dsp++;
            else
                r.cpu_ran(kMs);
            CHECK(mono_ns() <= arrival + 2 * period_of(72));   // The pair ends before the frame after next.
        }
        return on_dsp;
    };
    CHECK(pairs(72) >= 66);
    CHECK(r.policy().mode() == Mode::Active);
    g.hang = true;
    pairs(36);
    CHECK(r.policy().mode() == Mode::Probing);
    g.hang = false;
    CHECK(pairs(100) >= 28);   // The hold after the hang is 1 s.
    CHECK(r.policy().mode() == Mode::Active);
    g.w[DspEye::GMagic] = 0;
    CHECK(pairs(10) == 0);
    CHECK(r.policy().mode() == Mode::Offline);
}
