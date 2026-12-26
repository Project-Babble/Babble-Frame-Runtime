#include "model/dsp_eye.h"

#include "core/log.h"
#include "core/sha256.h"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace babble {

namespace {
const log::Logger LOG("pipe.eye");

// The ring is uncached, so every store and load order needs a full barrier.
#if defined(__aarch64__)
inline void barrier() { asm volatile("dsb sy" ::: "memory"); }
#else
inline void barrier() { __sync_synchronize(); }
#endif

int receive_fd(const std::string &path, std::string *why) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        *why = "socket failed";
        return -1;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        ::close(s);
        *why = "socket path too long";
        return -1;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    // A broker that hangs must not hold the eye thread.
    const timeval limit{0, 100000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        ::close(s);
        *why = "no broker at " + path + " (" + std::strerror(errno) + ")";
        return -1;
    }
    char byte = 0;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    iovec iov{&byte, 1};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    const ssize_t n = recvmsg(s, &msg, MSG_CMSG_CLOEXEC);
    ::close(s);
    cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (n != 1 || !c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
        *why = "the broker sent no buffer";
        return -1;
    }
    int fd;
    std::memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}
}

uint64_t dsp_eye_model_id(const std::filesystem::path &stage1, const std::filesystem::path &stage2, uint32_t crop_px) {
    const auto a = Sha256::file_hex(stage1), b = Sha256::file_hex(stage2);
    if (!a || !b)
        return 0;
    return std::stoull(Sha256::hex(*a + " " + *b + " " + std::to_string(crop_px)).substr(0, 16), nullptr, 16);
}

DspGuest::Open DspEye::open(const std::string &socket_path, std::string *why) {
    close();
    int fd = receive_fd(socket_path, why);
    if (fd < 0)
        return Open::NoGuest;
    void *p = mmap(nullptr, kMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, kMapOffset);
    ::close(fd);
    if (p == MAP_FAILED) {
        *why = std::string("ring mmap failed (") + std::strerror(errno) + ")";
        return Open::NoGuest;
    }
    ring_ = static_cast<uint8_t *>(p);
    w_ = reinterpret_cast<volatile uint32_t *>(ring_);
    const uint32_t magic = w_[GMagic];
    if ((magic != kGuestMagic && magic != kOldGuestMagic) || !w_[GSelftest]) {
        *why = "no eye guest in the compute slot";
        close();
        return Open::NoGuest;
    }
    barrier();
    // A guest with another model gives wrong values, so do not write to it or read its results.
    const uint64_t model = magic == kGuestMagic ? guest_model() : 0;
    if (!model || model != model_id_) {
        char line[96];
        snprintf(line, sizeof line, "the guest has eye model %016" PRIx64 " and BFR has %016" PRIx64, model, model_id_);
        *why = line;
        close();
        return Open::WrongModel;
    }
    // Start after the last used sequence number so an old result never matches a new pair.
    seq_ = std::max(w_[HSeq], w_[GDoneSeq]);
    latest_ = kSlots;
    w_[HStop] = 0;
    w_[HMagic] = kHostMagic;
    barrier();
    return Open::Ok;
}

void DspEye::close() {
    if (ring_)
        munmap(ring_, kMapBytes);
    ring_ = nullptr;
    w_ = nullptr;
}

uint32_t DspEye::submit(const std::array<img::View, 2> &views, uint64_t now_ns) {
    // The guest works on one slot and can claim the newest one, so the third slot is always free.
    const uint32_t busy = w_[GBusy];
    uint32_t slot = 0;
    while (slot == latest_ || slot + 1 == busy)
        slot++;
    uint8_t *dst = ring_ + 0x1000 + slot * kSlotBytes;
    for (int v = 0; v < 2; v++) {
        // The views normally have no gaps, and then one copy is enough.
        const uint32_t rows = views[v].stride == 400 ? 400 : 1;
        for (uint32_t y = 0; y < 400; y += rows)
            std::memcpy(dst + v * 160000 + y * 400, views[v].data + size_t(y) * views[v].stride, size_t(rows) * 400);
        img::resize_area_linear(views[v], {dst + kSmallOffset + v * 96 * 96, 96, 96, 96}, mid_);
    }
    barrier();
    w_[HSlot] = slot;
    w_[HTsLo] = uint32_t(now_ns);
    w_[HTsHi] = uint32_t(now_ns >> 32);
    w_[HFlags] = kFlagSmall;
    barrier();
    w_[HSeq] = ++seq_;
    barrier();
    latest_ = slot;
    return seq_;
}

bool DspEye::read(uint32_t seq, EyeKit::Result &r, EyeKit::Timing *t) const {
    if (w_[GDoneSeq] != seq)
        return false;
    barrier();
    // Another guest can take the slot during the wait and answer the same pair.
    if (!alive())
        return false;
    float o[2 * kViewOutputs];
    for (uint32_t i = 0; i < 2 * kViewOutputs; i++) {
        const uint32_t bits = w_[kOutputs + i];
        std::memcpy(&o[i], &bits, sizeof bits);
    }
    for (int v = 0; v < 2; v++) {
        const float *e = o + v * kViewOutputs;
        r.lid[v] = e[0];
        r.x[v] = e[1];
        r.y[v] = e[2];
        r.widen[v] = e[3];
        r.squint[v] = e[4];
        r.mm[v] = e[5];
    }
    if (t) {
        auto ns = [](uint32_t cycles) { return uint64_t(cycles / kDspGhz); };
        t->prep1 = ns(w_[GPrep1]);
        t->infer1 = ns(w_[GStage1]);
        t->prep2 = ns(w_[GPrep2]);
        t->infer2 = ns(w_[GStage2]);
    }
    return true;
}

bool DspPolicy::want_open(uint64_t now) const {
    if (now < next_open_ns_)
        return false;
    return mode_ == Mode::Offline || (mode_ == Mode::Probing && now - progress_ns_ > p_.reopen_ns);
}

void DspPolicy::opened(uint64_t now) {
    // A new connection must prove itself with probes before the pipeline waits for it.
    set(Mode::Probing, "connected");
    streak_ = 0;
    progress_ns_ = now;
    next_open_ns_ = now + p_.reopen_ns;
}

void DspPolicy::open_failed(uint64_t now, const char *why, bool rare) {
    set(Mode::Offline, why);
    next_open_ns_ = now + p_.retry_ns * (rare ? 10 : 1);
}

void DspPolicy::lost(uint64_t now, const char *why) {
    set(Mode::Offline, why);
    next_open_ns_ = now + p_.retry_ns;
}

uint64_t DspPolicy::wait_budget(uint64_t period_ns) const {
    // The input slot holds one frame, so a pair that ends before the frame after next costs no frame.
    const uint64_t spare = 2 * period_ns > cpu_ns_ + p_.margin_ns ? 2 * period_ns - cpu_ns_ - p_.margin_ns : 0;
    return std::clamp(spare, p_.min_wait_ns, p_.max_wait_ns);
}

void DspPolicy::cpu_ran(uint64_t ns) {
    // Follow a slower run at once and forget it in a few runs, so one slow run does not stop the use of the DSP.
    cpu_ns_ = ns > cpu_ns_ ? ns : cpu_ns_ - (cpu_ns_ - ns) / 8;
}

void DspPolicy::leave_active(uint64_t now, const char *why) {
    if (now - active_ns_ >= p_.steady_ns)
        hold_ns_ = 0;
    hold_ns_ = std::clamp(hold_ns_ * 2, p_.hold_ns, std::max(p_.hold_ns, p_.max_hold_ns));
    hold_until_ns_ = now + hold_ns_;
    set(Mode::Probing, why);
    streak_ = 0;
}

void DspPolicy::check_stall(uint64_t now, bool pending) {
    if (mode_ == Mode::Active && pending && now - progress_ns_ > p_.stall_ns)
        leave_active(now, "stalled");
}

void DspPolicy::in_time(uint64_t now) {
    in_time_ns_ = now;
    miss_avg_ -= miss_avg_ / 32;
    if (mode_ == Mode::Probing && ++streak_ >= p_.recover_pairs && now >= hold_until_ns_) {
        set(Mode::Active, "recovered");
        active_ns_ = now;
    }
}

void DspPolicy::late(uint64_t now) {
    if (mode_ == Mode::Probing) {
        streak_ = 0;
        return;
    }
    if (mode_ != Mode::Active)
        return;
    // A guest that misses most pairs cannot keep the frame rate, even if some pairs are in time.
    miss_avg_ += (1024 - miss_avg_) / 32;
    if (now - in_time_ns_ > p_.probe_after_ns || miss_avg_ > 448)
        leave_active(now, "too slow");
}

namespace {
bool finite(const EyeKit::Result &r) {
    for (int v = 0; v < 2; v++)
        for (double x : {r.lid[v], r.x[v], r.y[v], r.widen[v], r.squint[v], r.mm[v]})
            if (!std::isfinite(x))
                return false;
    return true;
}
}

DspRunner::DspRunner(std::unique_ptr<DspGuest> guest, std::string socket, const DspPolicy::Params &p, Clock clock,
                     std::string name)
    : guest_(std::move(guest)), socket_(std::move(socket)), name_(std::move(name)), policy_(p),
      clock_(std::move(clock)) {}

void DspRunner::add_stats(StatsRegistry &stats, const std::string &prefix) {
    stats.add(prefix + "dsp_pairs", &counts_.pairs);
    stats.add(prefix + "dsp_missed", &counts_.missed);
    stats.add(prefix + "dsp_probing", &counts_.probing);
    stats.add(prefix + "dsp_offline", &counts_.offline);
    stats.add(prefix + "dsp_probes", &counts_.probes);
    stats.add(prefix + "dsp_late", &counts_.late);
    stats.add(prefix + "dsp_skipped", &counts_.skipped);
    stats.add(prefix + "dsp_bad", &counts_.bad);
    stats.add(prefix + "dsp_mode", &counts_.mode);
    stats.add(prefix + "dsp_mode_changes", &counts_.mode_changes);
    stats.add(prefix + "dsp_latency", &latency_);
}

bool DspRunner::run(const std::array<img::View, 2> &views, uint64_t arrival_ns, uint64_t period_ns, EyeKit::Result &kr,
                    EyeKit::Timing &kt) {
    const uint64_t now = clock_.now();
    log_share(now);
    if (now - last_run_ns_ > 500000000ull)
        policy_.resumed(now);
    last_run_ns_ = now;
    if (off_) {
        off_ = false;
        note_ = nullptr;
    }
    if (policy_.want_open(now))
        open(now);
    if (guest_->ready() && !guest_->alive()) {
        guest_->close();
        same_model_ = -1;
        policy_.lost(now, "the guest stopped");
    }
    bool done_on_dsp = false;
    if (!guest_->ready()) {
        counts_.offline.add();
    } else {
        const uint32_t done = guest_->done_seq();
        if (done != seen_done_) {
            seen_done_ = done;
            policy_.progress(now);
        }
        if (missed_seq_ && int32_t(done - missed_seq_) >= 0) {
            counts_.late.add();
            missed_seq_ = 0;
        }
        policy_.check_stall(now, !guest_->idle());
        if (probe_seq_) {
            // A probe must be ready at the next frame, because the guest time leaves out its wait for the DSP.
            if (done == probe_seq_ && policy_.guest_fast(guest_->guest_ns(), period_ns))
                policy_.in_time(now);
            else
                policy_.late(now);
            probe_seq_ = 0;
        }
        if (policy_.mode() == DspPolicy::Mode::Active) {
            done_on_dsp = run_active(views, arrival_ns, period_ns, kr, kt);
        } else {
            // Probing sends the pair without a wait, so the CPU result is never late.
            round_trip_ns_ = fast_trip_ns_ = 0;   // Measure again in Active, because old round trips can stop its use.
            if (guest_->idle() && !probe_seq_) {
                probe_seq_ = guest_->submit(views, now);
                policy_.submitted_idle(now);
                counts_.probes.add();
            }
            counts_.probing.add();
        }
    }
    show_mode(clock_.now());
    return done_on_dsp;
}

void DspRunner::open(uint64_t now) {
    std::string why;
    const DspGuest::Open got = guest_->open(socket_, &why);
    const bool wrong = got == DspGuest::Open::WrongModel;
    same_model_ = wrong ? 0 : got == DspGuest::Open::Ok ? 1 : -1;
    note_ = wrong ? "The DSP guest and BFR have different eye models." : nullptr;
    if (got == DspGuest::Open::Ok) {
        policy_.opened(now);
        probe_seq_ = missed_seq_ = 0;
        round_trip_ns_ = fast_trip_ns_ = 0;
        seen_done_ = guest_->done_seq();
        error_.clear();
        return;
    }
    if (why != error_)
        LOG.info("pipeline %s: no DSP eye guest: %s", name_.c_str(), why.c_str());
    error_ = why;
    const uint64_t end = clock_.now();
    // A broker that hangs holds the pipeline, and a wrong guest stays wrong until H2 starts again.
    policy_.open_failed(end, wrong ? "wrong eye model" : "no guest", wrong || end - now > 20000000ull);
}

bool DspRunner::run_active(const std::array<img::View, 2> &views, uint64_t arrival_ns, uint64_t period_ns,
                           EyeKit::Result &kr, EyeKit::Timing &kt) {
    const uint64_t t0 = clock_.now();
    // Wait only until the CPU must start, so a slow DSP never costs a camera frame.
    const uint64_t deadline = policy_.deadline(arrival_ns, period_ns);
    // Skip a wait that is shorter than a normal round trip, so one late pair does not make the next pairs late.
    if (t0 + round_trip_ns_ > deadline) {
        policy_.late(t0);
        counts_.skipped.add();
        counts_.missed.add();
        return false;
    }
    if (guest_->idle())
        policy_.submitted_idle(t0);
    const uint32_t seq = guest_->submit(views, t0);
    // Sleep one time until just before the fastest recent result, because each poll wakes the CPU.
    if (const uint64_t now = clock_.now(), early = t0 + fast_trip_ns_ * 15 / 16; early > now)
        clock_.sleep(std::min(early, deadline) - now);
    while (guest_->done_seq() != seq && clock_.now() < deadline)
        clock_.sleep(100000);
    const uint64_t end = clock_.now();
    if (guest_->read(seq, kr, &kt)) {
        seen_done_ = seq;
        policy_.progress(end);
        if (finite(kr)) {
            policy_.in_time(end);
            counts_.pairs.add();
            latency_.add(end - t0);
            const uint64_t trip = end - t0;
            round_trip_ns_ = round_trip_ns_ ? (round_trip_ns_ * 15 + trip) / 16 : trip;
            dsp_ns_ = round_trip_ns_;
            // Follow a faster pair at once and slower pairs slowly, so the sleep seldom ends late.
            fast_trip_ns_ = !fast_trip_ns_ || trip < fast_trip_ns_ ? trip : fast_trip_ns_ + (trip - fast_trip_ns_) / 64;
            return true;
        }
        counts_.bad.add();
    } else {
        missed_seq_ = seq;
    }
    policy_.late(end);
    counts_.missed.add();
    return false;
}

void DspRunner::show_mode(uint64_t now) {
    const DspPolicy::Mode m = policy_.mode();
    if (m != shown_mode_) {
        shown_mode_ = m;
        counts_.mode.set(uint64_t(m));
        counts_.mode_changes.add();
        since_ns_ = now;
    }
    state_why_ = policy_.why();
    if (!since_ns_)
        since_ns_ = now;
    // Log at most one line each second, and log the mode that is current at that time.
    if (m == logged_mode_ || now - mode_log_ns_ < 1000000000ull)
        return;
    logged_mode_ = m;
    mode_log_ns_ = now;
    static const char *const names[] = {"on the CPU", "on the DSP", "on the CPU while probing the DSP"};
    LOG.info("pipeline %s: eye kit %s (%s)", name_.c_str(), names[int(m)], policy_.why());
}

void DspRunner::turn_off(const char *note) {
    if (off_ && note_ == note)
        return;
    off_ = true;
    note_ = note;
    guest_->close();
    const uint64_t now = clock_.now();
    policy_.lost(now, "turned off");
    probe_seq_ = missed_seq_ = 0;
    share_ = same_model_ = -1;
    dsp_ns_ = cpu_ns_ = 0;
    show_mode(now);
}

namespace {
bool idle(uint64_t now, uint64_t last_pair_ns) {
    return !last_pair_ns || now > last_pair_ns + DspRunner::kIdleNs;
}
}

DspRunner::Info DspRunner::info(uint64_t now, uint64_t last_pair_ns) const {
    Info i;
    if (idle(now, last_pair_ns))
        return i;
    i.pairs = true;
    const auto mode = DspPolicy::Mode(counts_.mode.get());
    i.on_dsp = mode == DspPolicy::Mode::Active;
    if (const int same = same_model_; same >= 0)
        i.same_model = same == 1;
    if (const uint64_t ns = i.on_dsp ? dsp_ns_ : cpu_ns_)
        i.pair_ns = ns;
    if (share_ >= 0 && mode != DspPolicy::Mode::Offline)   // Without a guest there is nothing to miss.
        i.missed = missed_;
    return i;
}

std::string DspRunner::state_line(uint64_t now, uint64_t last_pair_ns, bool h2_down) const {
    if (idle(now, last_pair_ns))
        return "The eye cameras are not running.";
    if (const char *note = note_)
        return std::string("On the CPU. ") + note;
    const uint64_t since = since_ns_;
    const uint64_t minutes = since && now > since ? (now - since) / 60000000000ull : 0;
    char time[32], line[160];
    if (minutes)
        snprintf(time, sizeof time, "for %" PRIu64 " min", minutes);
    else
        snprintf(time, sizeof time, "now");
    const auto mode = DspPolicy::Mode(counts_.mode.get());
    if (mode == DspPolicy::Mode::Offline && h2_down)
        return "On the CPU. H2 gives no eye guest.";
    if (mode != DspPolicy::Mode::Active)
        snprintf(line, sizeof line, "On the CPU %s: %s. %s", time, state_why_.load(),
                 mode == DspPolicy::Mode::Probing ? "Still testing the DSP." : "Still looks for the DSP.");
    else if (share_ >= 0)
        snprintf(line, sizeof line, "On the DSP %s, with %d%% of the pairs in the last minute.", time, share_.load());
    else
        snprintf(line, sizeof line, "On the DSP %s.", time);
    return line;
}

// Logs where the pairs of the last minute ran.
void DspRunner::log_share(uint64_t now) {
    if (!log_ns_)
        log_ns_ = now;
    if (now - log_ns_ < 60000000000ull)
        return;
    log_ns_ = now;
    const std::array<uint64_t, 6> c{counts_.pairs.get(),   counts_.missed.get(), counts_.probing.get(),
                                    counts_.offline.get(), counts_.late.get(),   counts_.mode_changes.get()};
    std::array<uint64_t, 6> d;
    for (size_t i = 0; i < d.size(); i++)
        d[i] = c[i] - logged_[i];
    logged_ = c;
    const uint64_t total = d[0] + d[1] + d[2] + d[3];
    if (!total)
        return;
    missed_ = d[1];
    share_ = int(100 * d[0] / total);
    auto u = [](uint64_t v) { return (unsigned long long)v; };
    LOG.info("pipeline %s: %.1f%% of %llu pairs on the DSP; on the CPU %llu after a miss, %llu while probing, %llu "
             "offline; %llu missed pairs finished later; %llu mode changes",
             name_.c_str(), 100.0 * d[0] / total, u(total), u(d[1]), u(d[2]), u(d[3]), u(d[4]), u(d[5]));
}

}
