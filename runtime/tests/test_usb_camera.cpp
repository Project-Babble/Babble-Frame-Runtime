// These tests run the camera code against simulated USB and V4L2 devices.
#include <doctest/doctest.h>

#include "camera/usb/babble_usb_source.h"
#include "camera/usb/uvc_camera.h"
#include "camera/v4l2/v4l2_capture.h"

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace babble;

namespace {

// Answers the usbfs requests of one camera with the descriptors of a file in the test data.
struct FakeCamera {
    explicit FakeCamera(const std::string &descriptors)
        : dir(std::filesystem::temp_directory_path() / ("babble_usb_" + std::to_string(getpid()))) {
        std::filesystem::create_directories(dir);
        std::filesystem::copy_file(std::string(BABBLE_TEST_DATA_DIR) + "/" + descriptors, dir / "descriptors",
                                   std::filesystem::copy_options::overwrite_existing);
        found.node = "/dev/null";
        found.sysfs = dir.string();
        active = this;
    }
    ~FakeCamera() {
        active = nullptr;
        std::filesystem::remove_all(dir);
    }

    int request(unsigned long req, void *arg) {
        switch (req) {
        case USBDEVFS_CONTROL: {
            auto &t = *static_cast<usbdevfs_ctrltransfer *>(arg);
            controls++;
            if (on_control)
                on_control();
            if (t.bRequestType & 0x80)
                memcpy(t.data, probe, t.wLength);
            else
                memcpy(probe, t.data, t.wLength);
            return t.wLength;
        }
        case USBDEVFS_SUBMITURB:
            queue.push_back(static_cast<usbdevfs_urb *>(arg));
            return 0;
        case USBDEVFS_REAPURBNDELAY:
            if (queue.empty() || !complete || !complete(*queue.front())) {
                usleep(1000);   // The poll of /dev/null does not wait, so wait here.
                errno = EAGAIN;
                return -1;
            }
            *static_cast<usbdevfs_urb **>(arg) = queue.front();
            queue.pop_front();
            return 0;
        case USBDEVFS_DISCARDURB:
            std::erase(queue, static_cast<usbdevfs_urb *>(arg));
            return 0;
        case USBDEVFS_GET_SPEED: return speed;
        default: return 0;
        }
    }

    static inline FakeCamera *active = nullptr;
    std::filesystem::path dir;
    usb::Found found;
    uint8_t probe[64] = {};
    int controls = 0;
    int speed = USB_SPEED_HIGH;
    std::function<void()> on_control;
    std::function<bool(usbdevfs_urb &)> complete;   // Fills a transfer and returns true when it is complete.
    std::deque<usbdevfs_urb *> queue;
};

// Answers the V4L2 requests of a camera that returns each buffer with the error flag.
struct BrokenV4l2 {
    BrokenV4l2() { active = this; }
    ~BrokenV4l2() { active = nullptr; }
    int request(unsigned long req, void *arg) {
        if (req == VIDIOC_QUERYCAP) {
            static_cast<v4l2_capability *>(arg)->capabilities = V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_STREAMING;
        } else if (req == VIDIOC_S_FMT) {
            static_cast<v4l2_format *>(arg)->fmt.pix_mp.plane_fmt[0].sizeimage = 4096;
        } else if (req == VIDIOC_QUERYBUF) {
            static_cast<v4l2_buffer *>(arg)->m.planes[0].length = 4096;
        } else if (req == VIDIOC_DQBUF) {
            usleep(5000);
            static_cast<v4l2_buffer *>(arg)->flags = V4L2_BUF_FLAG_ERROR;
        }
        return 0;
    }
    static inline BrokenV4l2 *active = nullptr;
};

// Writes one UVC payload into packet k of an isochronous transfer.
void put_packet(usbdevfs_urb &urb, int k, int fid, bool eof, uint8_t value, int status = 0) {
    uint8_t *p = static_cast<uint8_t *>(urb.buffer);
    for (int i = 0; i < k; i++)
        p += urb.iso_frame_desc[i].length;
    p[0] = 2;
    p[1] = uint8_t(fid | (eof ? 2 : 0));
    p[2] = value;
    urb.iso_frame_desc[k].actual_length = 3;
    urb.iso_frame_desc[k].status = unsigned(status);
}

}

// Replaces the C library function for the test program, and only a simulated camera gets its requests.
extern "C" int ioctl(int fd, unsigned long req, ...) noexcept {
    va_list args;
    va_start(args, req);
    void *arg = va_arg(args, void *);
    va_end(args);
    if (FakeCamera::active && _IOC_TYPE(req) == 'U')
        return FakeCamera::active->request(req, arg);
    if (BrokenV4l2::active && _IOC_TYPE(req) == 'V')
        return BrokenV4l2::active->request(req, arg);
    return int(syscall(SYS_ioctl, fd, req, arg));
}

TEST_CASE("a frame with a lost isochronous packet is dropped") {
    FakeCamera fake("hd_camera_1e45_0209_descriptors.bin");
    uvc::Camera cam;
    std::string err;
    REQUIRE_MESSAGE(cam.open(fake.found, {uvc::FormatKind::Mjpeg, 320, 240, 30}, &err), err);
    REQUIRE(cam.iso());
    int transfers = 0;
    fake.complete = [&](usbdevfs_urb &urb) {
        if (transfers++)
            return false;
        put_packet(urb, 0, 0, false, 1);
        put_packet(urb, 1, 0, false, 2, -EPROTO);
        put_packet(urb, 2, 0, true, 3);
        put_packet(urb, 3, 1, false, 4);
        put_packet(urb, 4, 1, true, 5);
        return true;
    };
    std::vector<std::vector<uint8_t>> frames;
    REQUIRE(cam.read(1, [&](const uint8_t *d, size_t n) { frames.emplace_back(d, d + n); }, &err));
    CHECK(frames == std::vector<std::vector<uint8_t>>{{4, 5}});
    CHECK(cam.dropped() == 1);
}

TEST_CASE("a camera that stops sending or decoding is found") {
    constexpr uint64_t s = 1'000'000'000ull;
    StreamWatch slow(100 * s);
    CHECK_FALSE(slow.fault(104 * s));   // The first frame can take longer.
    CHECK(slow.fault(106 * s));

    StreamWatch w(100 * s);
    w.frame(101 * s);
    w.decoded(101 * s, true);
    CHECK_FALSE(w.fault(102 * s));
    CHECK(w.fault(104 * s));
    // Frames that nothing decodes, because of the rate limit, are not a fault.
    for (uint64_t t = 104; t < 110; t++)
        w.frame(t * s);
    CHECK_FALSE(w.fault(110 * s));
    // One bad frame is not a fault, but only bad frames are.
    w.decoded(110 * s, false);
    w.decoded(111 * s, true);
    w.frame(113 * s);
    CHECK_FALSE(w.fault(113 * s));
    w.decoded(113 * s, false);
    w.frame(116 * s);
    w.decoded(116 * s, false);
    CHECK(w.fault(116 * s));
}

TEST_CASE("a read returns when each transfer fails at once") {
    FakeCamera fake("babble_tracker_descriptors.bin");
    uvc::Camera cam;
    std::string err;
    REQUIRE_MESSAGE(cam.open(fake.found, {uvc::FormatKind::Mjpeg, 240, 240, 30}, &err), err);
    int transfers = 0;
    fake.complete = [&](usbdevfs_urb &urb) {
        urb.status = -EPROTO;
        return ++transfers < 1000;
    };
    REQUIRE(cam.read(1, [](const uint8_t *, size_t) {}, &err));
    CHECK(transfers == 4);
}

TEST_CASE("a stop ends the open of a camera after the current request") {
    FakeCamera fake("babble_tracker_descriptors.bin");
    std::atomic<bool> stop{false};
    fake.on_control = [&] { stop = true; };
    uvc::Camera cam;
    std::string err;
    CHECK_FALSE(cam.open(fake.found, {uvc::FormatKind::Mjpeg, 240, 240, 30}, &err, &stop));
    CHECK(fake.controls == 1);
    CHECK(fake.queue.empty());
}

TEST_CASE("an isochronous transfer is short at each bus speed") {
    CHECK(uvc::packets_per_transfer(1, false) == 32);   // 4 ms
    CHECK(uvc::packets_per_transfer(2, false) == 32);   // 8 ms
    CHECK(uvc::packets_per_transfer(4, false) == 8);
    CHECK(uvc::packets_per_transfer(1, true) == 8);
    CHECK(uvc::packets_per_transfer(0, true) == 8);
    CHECK(uvc::packets_per_transfer(255, true) == 1);
    for (const auto &[speed, packets] : {std::pair{USB_SPEED_HIGH, 32}, {USB_SPEED_FULL, 8}}) {
        FakeCamera fake("hd_camera_1e45_0209_descriptors.bin");
        fake.speed = speed;
        uvc::Camera cam;
        std::string err;
        REQUIRE_MESSAGE(cam.open(fake.found, {uvc::FormatKind::Mjpeg, 320, 240, 30}, &err), err);
        REQUIRE(fake.queue.size() == 4);
        CHECK(fake.queue.front()->number_of_packets == packets);
    }
}

TEST_CASE("a frame with a failed bulk transfer is dropped") {
    FakeCamera fake("babble_tracker_descriptors.bin");
    uvc::Camera cam;
    std::string err;
    REQUIRE_MESSAGE(cam.open(fake.found, {uvc::FormatKind::Mjpeg, 240, 240, 30}, &err), err);
    REQUIRE_FALSE(cam.iso());
    int transfers = 0;
    fake.complete = [&](usbdevfs_urb &urb) {
        const int n = transfers++;
        if (n > 3)
            return false;
        // Transfer 1 fails in the first frame, and transfer 3 is the second frame.
        const uint8_t payload[] = {2, uint8_t((n == 3 ? 1 : 0) | (n >= 2 ? 2 : 0)), uint8_t(n)};
        memcpy(urb.buffer, payload, sizeof(payload));
        urb.actual_length = sizeof(payload);
        urb.status = n == 1 ? -EPROTO : 0;
        return true;
    };
    std::vector<std::vector<uint8_t>> frames;
    for (int i = 0; i < 4; i++)
        REQUIRE(cam.read(1, [&](const uint8_t *d, size_t n) { frames.emplace_back(d, d + n); }, &err));
    CHECK(frames == std::vector<std::vector<uint8_t>>{{3}});
    CHECK(cam.dropped() == 1);
}

#if BABBLE_FRUNK_MOUTH
TEST_CASE("a V4L2 camera that returns only damaged frames is lost") {
    BrokenV4l2 fake;
    const auto node = std::filesystem::temp_directory_path() / ("babble_v4l2_" + std::to_string(getpid()));
    std::ofstream(node) << std::string(4096, '\0');
    {
        V4l2Capture::Params p;
        p.node = node.string();
        p.width = p.height = 64;
        p.silence_timeout_ns = 50'000'000;
        V4l2Capture cam(p);
        REQUIRE(cam.open());
        REQUIRE(cam.start({}));
        for (int i = 0; i < 200 && cam.state() == SourceState::Streaming; i++)
            usleep(5000);
        CHECK(cam.state() == SourceState::Lost);
        CHECK(cam.error_buffers.get() > 2);
    }
    std::filesystem::remove(node);
}
#endif
