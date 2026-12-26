#include "camera/usb/usb_device.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace babble::usb {

namespace {

std::string read_line(const std::filesystem::path &p) {
    std::ifstream in(p);
    std::string s;
    std::getline(in, s);
    return s;
}

// Returns the USB devices in sysfs that the filter accepts.
std::vector<Found> scan(const std::function<bool(const std::filesystem::path &, const Found &)> &want) {
    namespace fs = std::filesystem;
    std::vector<Found> out;
    std::error_code ec;
    for (const auto &e : fs::directory_iterator("/sys/bus/usb/devices", ec)) {
        const auto vid = read_line(e.path() / "idVendor"), pid = read_line(e.path() / "idProduct");
        if (vid.empty() || pid.empty())
            continue;   // This is an interface, not a device.
        Found f;
        f.vendor = uint16_t(std::stoul(vid, nullptr, 16));
        f.product = uint16_t(std::stoul(pid, nullptr, 16));
        const auto bus = read_line(e.path() / "busnum"), dev = read_line(e.path() / "devnum");
        if (bus.empty() || dev.empty())
            continue;
        char node[64];
        snprintf(node, sizeof(node), "/dev/bus/usb/%03d/%03d", std::stoi(bus), std::stoi(dev));
        f.sysfs = e.path().string();
        f.node = node;
        f.manufacturer = read_line(e.path() / "manufacturer");
        f.product_name = read_line(e.path() / "product");
        f.serial = read_line(e.path() / "serial");
        if (want(e.path(), f))
            out.push_back(f);
    }
    std::sort(out.begin(), out.end(), [](const Found &a, const Found &b) { return a.sysfs < b.sysfs; });
    return out;
}

}

std::vector<Found> find(uint16_t vendor, uint16_t product) {
    return scan([&](const std::filesystem::path &, const Found &f) {
        return f.vendor == vendor && (!product || f.product == product);
    });
}

std::vector<Found> list_all() {
    return scan([](const std::filesystem::path &, const Found &) { return true; });
}

std::vector<Found> list_uvc() {
    namespace fs = std::filesystem;
    return scan([](const fs::path &dev, const Found &) {
        // The interfaces are siblings with the name "<device>:<config>.<interface>".
        const std::string prefix = dev.filename().string() + ":";
        std::error_code ec;
        for (const auto &i : fs::directory_iterator(dev, ec)) {
            const std::string name = i.path().filename().string();
            if (name.rfind(prefix, 0) == 0 && read_line(i.path() / "bInterfaceClass") == "0e" &&
                read_line(i.path() / "bInterfaceSubClass") == "02")
                return true;   // This is a video streaming interface.
        }
        return false;
    });
}

std::string device_id(const Found &f) {
    char vp[16];
    snprintf(vp, sizeof(vp), "%04x:%04x", f.vendor, f.product);
    if (!f.serial.empty())
        return std::string(vp) + ":" + f.serial;
    return std::string(vp) + "@" + std::filesystem::path(f.sysfs).filename().string();
}

std::string device_label(const Found &f) {
    std::string s = f.manufacturer;
    if (!f.product_name.empty())
        s += (s.empty() ? "" : " ") + f.product_name;
    if (s.empty()) {
        char vp[16];
        snprintf(vp, sizeof(vp), "%04x:%04x", f.vendor, f.product);
        s = std::string("USB camera ") + vp;
    }
    return s;
}


Device::~Device() { close(); }

bool Device::open(const Found &f, std::string *error) {
    close();
    fd_ = ::open(f.node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        if (error)
            *error = f.node + ": " + strerror(errno);
        return false;
    }
    sysfs_ = f.sysfs;
    return true;
}

void Device::close() {
    if (fd_ < 0)
        return;
    for (uint8_t iface : claimed_) {
        unsigned int i = iface;
        ioctl(fd_, USBDEVFS_RELEASEINTERFACE, &i);
    }
    claimed_.clear();
    ::close(fd_);
    fd_ = -1;
}

std::vector<uint8_t> Device::config_descriptor() const {
    Found f;
    f.sysfs = sysfs_;
    return usb::config_descriptor(f);
}

std::vector<uint8_t> config_descriptor(const Found &f) {
    // The sysfs "descriptors" file has the 18-byte device descriptor and then the configurations.
    std::ifstream in(f.sysfs + "/descriptors", std::ios::binary);
    std::vector<uint8_t> all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (all.size() <= 18)
        return {};
    return std::vector<uint8_t>(all.begin() + 18, all.end());
}

bool Device::claim(uint8_t iface, std::string *error) {
    unsigned int i = iface;
    if (ioctl(fd_, USBDEVFS_CLAIMINTERFACE, &i) != 0) {
        if (error)
            *error = "claim interface " + std::to_string(iface) + ": " + strerror(errno);
        return false;
    }
    claimed_.push_back(iface);
    return true;
}

void Device::release(uint8_t iface) {
    unsigned int i = iface;
    ioctl(fd_, USBDEVFS_RELEASEINTERFACE, &i);
    std::erase(claimed_, iface);
}

bool Device::set_interface(uint8_t iface, uint8_t alt) {
    usbdevfs_setinterface s{iface, alt};
    return ioctl(fd_, USBDEVFS_SETINTERFACE, &s) == 0;
}

bool Device::clear_halt(uint8_t endpoint) {
    unsigned int ep = endpoint;
    return ioctl(fd_, USBDEVFS_CLEAR_HALT, &ep) == 0;
}

bool Device::full_speed() const { return ioctl(fd_, USBDEVFS_GET_SPEED, nullptr) == USB_SPEED_FULL; }

int Device::control(uint8_t request_type, uint8_t request, uint16_t value, uint16_t index, uint8_t *data,
                    uint16_t length, unsigned timeout_ms) {
    usbdevfs_ctrltransfer t{};
    t.bRequestType = request_type;
    t.bRequest = request;
    t.wValue = value;
    t.wIndex = index;
    t.wLength = length;
    t.timeout = timeout_ms;
    t.data = data;
    const int r = ioctl(fd_, USBDEVFS_CONTROL, &t);
    return r < 0 ? -errno : r;
}

BulkReader::BulkReader(Device &dev, uint8_t endpoint, size_t transfer_bytes, int count)
    : dev_(dev), endpoint_(endpoint), bytes_(transfer_bytes) {
    for (int i = 0; i < count; i++) {
        urbs_.push_back(std::make_unique<usbdevfs_urb>());
        buffers_.emplace_back(transfer_bytes);
    }
}

BulkReader::~BulkReader() { stop(); }

bool BulkReader::submit(usbdevfs_urb *urb) {
    const size_t i = size_t(reinterpret_cast<uintptr_t>(urb->usercontext));
    *urb = {};
    urb->type = USBDEVFS_URB_TYPE_BULK;
    urb->endpoint = endpoint_;
    urb->buffer = buffers_[i].data();
    urb->buffer_length = int(bytes_);
    urb->usercontext = reinterpret_cast<void *>(i);
    if (ioctl(dev_.fd(), USBDEVFS_SUBMITURB, urb) != 0)
        return false;
    in_flight_++;
    return true;
}

bool BulkReader::start(std::string *error) {
    for (size_t i = 0; i < urbs_.size(); i++) {
        urbs_[i]->usercontext = reinterpret_cast<void *>(i);
        if (!submit(urbs_[i].get())) {
            if (error)
                *error = std::string("submit bulk transfer: ") + strerror(errno);
            stop();
            return false;
        }
    }
    return true;
}

bool BulkReader::wait(int timeout_ms, const std::function<void(const uint8_t *, size_t)> &on_data,
                      std::string *error) {
    // usbfs shows completed transfers as POLLOUT.
    pollfd p{dev_.fd(), POLLOUT, 0};
    const int r = poll(&p, 1, timeout_ms);
    if (r < 0 && errno != EINTR) {
        if (error)
            *error = std::string("poll: ") + strerror(errno);
        return false;
    }
    if (p.revents & (POLLERR | POLLHUP)) {
        if (error)
            *error = "device disconnected";
        return false;
    }
    // A failed transfer can complete at once again, so stop after each transfer had one turn.
    for (size_t n = 0; n < urbs_.size(); n++) {
        usbdevfs_urb *urb = nullptr;
        if (ioctl(dev_.fd(), USBDEVFS_REAPURBNDELAY, &urb) != 0) {
            if (errno == EAGAIN)
                return true;
            if (error)
                *error = errno == ENODEV ? std::string("device disconnected") : std::string("reap: ") + strerror(errno);
            return false;
        }
        in_flight_--;
        if (urb->status == -ENODEV || urb->status == -ESHUTDOWN) {
            if (error)
                *error = "device disconnected";
            return false;
        }
        if (urb->status != 0)
            on_data(nullptr, 0);
        else if (urb->actual_length > 0)
            on_data(static_cast<const uint8_t *>(urb->buffer), size_t(urb->actual_length));
        // Clear a stalled endpoint and continue to read.
        if (urb->status == -EPIPE)
            dev_.clear_halt(endpoint_);
        if (!submit(urb)) {
            if (error)
                *error = errno == ENODEV ? std::string("device disconnected")
                                         : std::string("resubmit bulk transfer: ") + strerror(errno);
            return false;
        }
    }
    return true;
}

void BulkReader::stop() {
    if (!dev_.is_open()) {
        in_flight_ = 0;
        return;
    }
    for (auto &u : urbs_)
        ioctl(dev_.fd(), USBDEVFS_DISCARDURB, u.get());
    // Reap all submitted transfers, so that the kernel does not write into the buffers.
    for (int tries = 0; in_flight_ > 0 && tries < 50; tries++) {
        usbdevfs_urb *urb = nullptr;
        if (ioctl(dev_.fd(), USBDEVFS_REAPURBNDELAY, &urb) == 0) {
            in_flight_--;
            continue;
        }
        if (errno != EAGAIN)
            break;
        usleep(2000);
    }
    in_flight_ = 0;
}

void IsoReader::UrbFree::operator()(usbdevfs_urb *u) const { ::operator delete(u); }

IsoReader::IsoReader(Device &dev, uint8_t endpoint, size_t packet_bytes, int packets, int count)
    : dev_(dev), endpoint_(endpoint), packet_bytes_(packet_bytes), packets_(packets) {
    // The URB ends with an array of one packet descriptor for each packet.
    const size_t urb_bytes = sizeof(usbdevfs_urb) + size_t(packets) * sizeof(usbdevfs_iso_packet_desc);
    for (int i = 0; i < count; i++) {
        urbs_.emplace_back(static_cast<usbdevfs_urb *>(::operator new(urb_bytes)));
        memset(urbs_.back().get(), 0, urb_bytes);
        buffers_.emplace_back(packet_bytes * size_t(packets));
    }
}

IsoReader::~IsoReader() { stop(); }

bool IsoReader::submit(usbdevfs_urb *urb) {
    const size_t i = size_t(reinterpret_cast<uintptr_t>(urb->usercontext));
    memset(urb, 0, sizeof(usbdevfs_urb) + size_t(packets_) * sizeof(usbdevfs_iso_packet_desc));
    urb->type = USBDEVFS_URB_TYPE_ISO;
    urb->endpoint = endpoint_;
    urb->flags = USBDEVFS_URB_ISO_ASAP;
    urb->buffer = buffers_[i].data();
    urb->buffer_length = int(buffers_[i].size());
    urb->number_of_packets = packets_;
    urb->usercontext = reinterpret_cast<void *>(i);
    for (int k = 0; k < packets_; k++)
        urb->iso_frame_desc[k].length = unsigned(packet_bytes_);
    if (ioctl(dev_.fd(), USBDEVFS_SUBMITURB, urb) != 0)
        return false;
    in_flight_++;
    return true;
}

bool IsoReader::start(std::string *error) {
    for (size_t i = 0; i < urbs_.size(); i++) {
        urbs_[i]->usercontext = reinterpret_cast<void *>(i);
        if (!submit(urbs_[i].get())) {
            if (error)
                *error = std::string("submit isochronous transfer: ") + strerror(errno);
            stop();
            return false;
        }
    }
    return true;
}

bool IsoReader::wait(int timeout_ms, const std::function<void(const uint8_t *, size_t)> &on_data,
                     std::string *error) {
    pollfd p{dev_.fd(), POLLOUT, 0};
    const int r = poll(&p, 1, timeout_ms);
    if (r < 0 && errno != EINTR) {
        if (error)
            *error = std::string("poll: ") + strerror(errno);
        return false;
    }
    if (p.revents & (POLLERR | POLLHUP)) {
        if (error)
            *error = "device disconnected";
        return false;
    }
    // A failed transfer can complete at once again, so stop after each transfer had one turn.
    for (size_t n = 0; n < urbs_.size(); n++) {
        usbdevfs_urb *urb = nullptr;
        if (ioctl(dev_.fd(), USBDEVFS_REAPURBNDELAY, &urb) != 0) {
            if (errno == EAGAIN)
                return true;
            if (error)
                *error = errno == ENODEV ? std::string("device disconnected") : std::string("reap: ") + strerror(errno);
            return false;
        }
        in_flight_--;
        if (urb->status == -ENODEV || urb->status == -ESHUTDOWN) {
            if (error)
                *error = "device disconnected";
            return false;
        }
        // The data of packet k starts at k times the packet size, whatever the length of the packets before it.
        // Empty packets are normal.
        const auto *base = static_cast<const uint8_t *>(urb->buffer);
        for (int k = 0; k < urb->number_of_packets; k++) {
            const auto &d = urb->iso_frame_desc[k];
            if (d.status != 0)
                on_data(nullptr, 0);
            else if (d.actual_length > 0)
                on_data(base + size_t(k) * packet_bytes_, d.actual_length);
        }
        if (!submit(urb)) {
            if (error)
                *error = errno == ENODEV ? std::string("device disconnected")
                                         : std::string("resubmit isochronous transfer: ") + strerror(errno);
            return false;
        }
    }
    return true;
}

void IsoReader::stop() {
    if (!dev_.is_open()) {
        in_flight_ = 0;
        return;
    }
    for (auto &u : urbs_)
        ioctl(dev_.fd(), USBDEVFS_DISCARDURB, u.get());
    // Reap all submitted transfers, so that the kernel does not write into the buffers.
    for (int tries = 0; in_flight_ > 0 && tries < 50; tries++) {
        usbdevfs_urb *urb = nullptr;
        if (ioctl(dev_.fd(), USBDEVFS_REAPURBNDELAY, &urb) == 0) {
            in_flight_--;
            continue;
        }
        if (errno != EAGAIN)
            break;
        usleep(2000);
    }
    in_flight_ = 0;
}

}
