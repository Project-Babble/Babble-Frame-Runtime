#pragma once

// A simulated dsp_service with two eye cameras, which writes frames in real time into the ring layout of the headset.

#include "camera/eye/dsp_client.h"
#include "camera/eye/scan/eye_ring.h"
#include "core/clock.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace babble {

class EyeServiceSim {
public:
    enum class Order { HeaderFirst, HeaderLast };
    enum class Index { AfterFrame, BeforeFrame, None };   // When the index word moves to the slot.

    static constexpr uint32_t kBase = 0x234000;
    static constexpr size_t kTagColumn = 5;   // Each row holds the frame number in this column.

    std::atomic<double> fps{90};
    std::atomic<Order> order{Order::HeaderFirst};
    std::atomic<Index> index{Index::AfterFrame};
    std::atomic<uint32_t> latency_us{2000};   // From the camera timestamp to the write.
    std::atomic<uint32_t> jitter_us{0};       // The write starts up to this much later.
    std::atomic<uint32_t> pause_us{0};        // A pause in the middle of each `pause_every`th frame.
    std::atomic<uint32_t> pause_every{1};
    std::atomic<uint32_t> late_us[2] = {0, 0};      // One camera starts its write later.
    std::atomic<bool> running[2] = {true, true};    // A stopped camera writes no frames.
    std::atomic<uint64_t> skip_at[2] = {0, 0};      // This frame number is not written.
    std::atomic<uint64_t> bad_stamp_at[2] = {0, 0}; // This frame gets a timestamp 1 h ahead.
    std::atomic<int64_t> stamp_offset_ns{0};        // The clock of the cameras is ahead by this much.
    std::atomic<uint64_t> frames[2] = {0, 0};       // The number of the newest frame.

    explicit EyeServiceSim(std::string name) : name_(std::move(name)) {}
    ~EyeServiceSim() { stop(); }

    // False when the memory or the socket cannot be made.
    bool start() {
        mem_ = memfd_create("eye-sim", MFD_CLOEXEC);
        if (mem_ < 0 || ftruncate(mem_, DspClient::kCtrlOffset + off_t(DspClient::kRegionBytes)) != 0)
            return false;
        data_ = map(0);
        ctrl_ = map(DspClient::kCtrlOffset);
        if (!data_ || !ctrl_)
            return false;
        const float rate = float(fps.load());
        memcpy(ctrl_ + kBase + layout_.fps, &rate, 4);
        for (uint32_t idx : {layout_.idx_l, layout_.idx_r})
            memset(ctrl_ + kBase + idx, 0xff, 4);
        for (size_t i = 0; i < sizeof(pattern_); i++)
            pattern_[i] = uint8_t(30 + (i * 37 + i * i / 7) % 64);
        listen_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        memcpy(a.sun_path + 1, name_.data(), name_.size());
        const socklen_t len = socklen_t(offsetof(sockaddr_un, sun_path) + 1 + name_.size());
        if (bind(listen_, reinterpret_cast<sockaddr *>(&a), len) != 0 || listen(listen_, 4) != 0)
            return false;
        next_ = mono_ns() + 1000000;
        server_ = std::thread([this] { serve(); });
        for (int g = 0; g < 2; g++)
            camera_[g] = std::thread([this, g] { film(g); });
        return true;
    }

    void stop() {
        stop_ = true;
        if (listen_ >= 0)
            ::shutdown(listen_, SHUT_RDWR);
        for (std::thread *t : {&server_, &camera_[0], &camera_[1]})
            if (t->joinable())
                t->join();
        for (int fd : {listen_, client_, mem_})
            if (fd >= 0)
                ::close(fd);
        listen_ = client_ = mem_ = -1;
        for (uint8_t *p : {data_, ctrl_})
            if (p)
                munmap(p, DspClient::kRegionBytes);
        data_ = ctrl_ = nullptr;
    }

    // The number in the first row, or -1 when the rows come from different frames.
    static int tag(const Frame &f) {
        const uint8_t *p = f.data + kTagColumn;
        for (uint32_t y = 1; y < f.height; y++)
            if (p[y * f.stride] != p[0])
                return -1;
        return p[0];
    }

    // The control block is the same for all tests, and only the simulation writes to it.
    uint8_t *ctrl() { return ctrl_; }

private:
    uint8_t *map(off_t off) {
        void *p = mmap(nullptr, DspClient::kRegionBytes, PROT_READ | PROT_WRITE, MAP_SHARED, mem_, off);
        return p == MAP_FAILED ? nullptr : static_cast<uint8_t *>(p);
    }

    void serve() {
        while (!stop_) {
            const int c = accept(listen_, nullptr, nullptr);
            if (c < 0)
                return;
            char b = 0;
            iovec io{&b, 1};
            alignas(cmsghdr) char cb[CMSG_SPACE(sizeof(int))] = {};
            msghdr m{};
            m.msg_iov = &io;
            m.msg_iovlen = 1;
            m.msg_control = cb;
            m.msg_controllen = sizeof(cb);
            cmsghdr *cm = CMSG_FIRSTHDR(&m);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &mem_, sizeof(int));
            sendmsg(c, &m, MSG_NOSIGNAL);
            if (client_ >= 0)
                ::close(client_);
            client_ = c;
        }
    }

    // Both cameras use one schedule, so that a change of the rate keeps them together.
    uint64_t time_of(uint64_t n) {
        std::lock_guard lock(mutex_);
        while (first_ + times_.size() <= n) {
            times_.push_back(next_);
            next_ += uint64_t(1e9 / fps);
            if (times_.size() > 64) {
                times_.pop_front();
                first_++;
            }
        }
        return n < first_ ? 0 : times_[n - first_];
    }

    void wait_until(uint64_t t) {
        while (!stop_) {
            const uint64_t now = mono_ns();
            if (now >= t)
                return;
            sleep_ns(std::min<uint64_t>(t - now, 20000000));
        }
    }

    void film(int g) {
        uint32_t rng = 12345 + uint32_t(g);
        const uint32_t ring = g ? layout_.ring_r : layout_.ring_l, idx = g ? layout_.idx_r : layout_.idx_l;
        uint64_t written = 0;
        for (uint64_t n = 1; !stop_; n++) {
            const uint64_t t = time_of(n);
            rng = rng * 1664525u + 1013904223u;
            const uint32_t jitter = jitter_us ? (rng >> 8) % (jitter_us + 1) : 0;
            wait_until(t + (latency_us + jitter + late_us[g]) * 1000ull);
            if (stop_ || !running[g] || n == skip_at[g])
                continue;
            uint8_t header[eyescan::kHeaderBytes] = {};
            uint64_t stamp = t + (mono_raw_ns() - mono_ns()) + uint64_t(stamp_offset_ns.load());
            if (n == bad_stamp_at[g])
                stamp += 3600ull * 1000000000ull;
            memcpy(header, &stamp, 8);
            memcpy(header + 8, &n, 8);
            const uint32_t slot = uint32_t(written++ % eyescan::kSlotsPerCamera);
            uint8_t *h = data_ + kBase + ring + size_t(slot) * layout_.slot_stride;
            if (index == Index::BeforeFrame)
                set_index(idx, slot);
            if (order == Order::HeaderFirst)
                memcpy(h, header, sizeof(header));
            write_rows(h + sizeof(header), n, 0, eyescan::kHeight / 2);
            if (pause_us && n % pause_every == 0)
                sleep_ns(pause_us * 1000ull);
            write_rows(h + sizeof(header), n, eyescan::kHeight / 2, eyescan::kHeight);
            if (order == Order::HeaderLast)
                memcpy(h, header, sizeof(header));
            if (index == Index::AfterFrame)
                set_index(idx, slot);
            frames[g] = n;
        }
    }

    void set_index(uint32_t idx, uint32_t slot) {
        __atomic_store_n(reinterpret_cast<uint32_t *>(ctrl_ + kBase + idx), slot, __ATOMIC_RELEASE);
    }

    void write_rows(uint8_t *frame, uint64_t n, size_t from, size_t to) {
        for (size_t y = from; y < to; y++) {
            uint8_t *row = frame + y * eyescan::kStride;
            memcpy(row, pattern_ + (n * 29 + y) % 512, eyescan::kWidth);
            row[kTagColumn] = uint8_t(n);
        }
    }

    const std::string name_;
    const DspClient::Layout layout_;
    int mem_ = -1, listen_ = -1, client_ = -1;
    uint8_t *data_ = nullptr, *ctrl_ = nullptr;
    uint8_t pattern_[1024] = {};
    std::atomic<bool> stop_{false};
    std::thread server_, camera_[2];
    std::mutex mutex_;
    std::deque<uint64_t> times_;
    uint64_t first_ = 0, next_ = 0;
};

}
