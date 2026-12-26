#include "sink/osc_sink.h"

#include "core/clock.h"
#include "core/log.h"
#include "sink/osc.h"
#include "state/expression_state.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
const babble::log::Logger LOG("osc");
}

namespace babble {

namespace {
constexpr size_t kMaxDatagram = 1400;   // This is less than a 1500-byte MTU, so the network does not fragment it.
}

SharedSocket::~SharedSocket() {
    if (fd >= 0)
        close(fd);
}

void OscDestination::set(const sockaddr_in &to, std::shared_ptr<SharedSocket> via) {
    std::lock_guard lock(mutex_);
    valid_ = true;
    to_ = to;
    via_ = std::move(via);
    generation_++;
    cv_.notify_all();
}

void OscDestination::wait_set(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, timeout, [&] { return valid_; });
}

void OscDestination::clear() {
    std::lock_guard lock(mutex_);
    valid_ = false;
    via_.reset();
}

bool OscDestination::get(sockaddr_in *to, uint64_t *generation, std::shared_ptr<SharedSocket> *via) const {
    std::lock_guard lock(mutex_);
    if (!valid_)
        return false;
    *to = to_;
    *generation = generation_;
    if (via)
        *via = via_;
    return true;
}

OscSink::OscSink(const nlohmann::json &cfg, SinkDeps deps, std::shared_ptr<OscDestination> destination)
    : name_(deps.name), thread_spec_(thread_spec(deps.threads, cfg.value("thread", "osc"), "bbl-osc")),
      state_(deps.state), stats_(deps.stats), host_(cfg.value("host", "127.0.0.1")),
      prefix_(cfg.value("prefix", "")), port_(cfg.value("port", 8888)), max_rate_hz_(cfg.value("max_rate_hz", 0.0)),
      test_pattern_(cfg.value("test_pattern", false)), bundle_(cfg.value("bundle", false)),
      destination_(std::move(destination)) {
    if (cfg.contains("rename") && cfg["rename"].is_object())
        for (auto &[k, v] : cfg["rename"].items())
            if (v.is_string())
                rename_[k] = v.get<std::string>();
    if (cfg.contains("exclude") && cfg["exclude"].is_array())
        for (const auto &e : cfg["exclude"])
            if (e.is_string())
                exclude_.push_back(e.get<std::string>());
    stats_.add(name_ + ".msgs_per_s", &messages_);
    stats_.add(name_ + ".send_errors", &send_errors_);
}

OscSink::~OscSink() {
    stop();
    stats_.remove_prefix(name_ + ".");
}

bool OscSink::start() {
    dest_ = {};
    dest_.sin_family = AF_INET;
    dest_.sin_port = htons(uint16_t(port_));
    if (!destination_ && inet_pton(AF_INET, host_.c_str(), &dest_.sin_addr) != 1) {
        LOG.error("%s: '%s' is not an IPv4 address", name_.c_str(), host_.c_str());
        return false;
    }
    sock_ = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sock_ < 0) {
        LOG.error("%s: socket failed: %s", name_.c_str(), strerror(errno));
        return false;
    }
    stop_ = false;
    thread_ = start_thread(thread_spec_, [this] { run(); });
    if (!destination_)
        LOG.info("%s: sending OSC to %s:%d%s%s", name_.c_str(), host_.c_str(), port_,
                 prefix_.empty() ? "" : (" prefix " + prefix_).c_str(), test_pattern_ ? " (TEST PATTERN)" : "");
    return true;
}

void OscSink::stop() {
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    if (sock_ >= 0)
        close(sock_);
    sock_ = -1;
    connected_ = no_receiver_ = false;
}

void OscSink::add(std::vector<uint8_t> &message, float value) {
    osc::write_float(message.data() + message.size() - 4, value);
    if (!bundle_) {
        add_datagram(message.data(), message.size());
        datagrams_.back().second = 1;
        return;
    }
    if (!pending_.empty() && pending_.size() + 4 + message.size() > kMaxDatagram)
        end_bundle();
    if (pending_.empty()) {
        pending_.resize(osc::kBundleHeaderSize);
        osc::write_bundle_header(pending_.data());
    }
    const size_t at = pending_.size();
    pending_.resize(at + 4 + message.size());
    osc::write_element_size(pending_.data() + at, message.size());
    memcpy(pending_.data() + at + 4, message.data(), message.size());
    pending_values_++;
}

void OscSink::add_datagram(const uint8_t *data, size_t n) {
    batch_.insert(batch_.end(), data, data + n);
    datagrams_.emplace_back(batch_.size(), 0);
}

void OscSink::end_bundle() {
    if (pending_values_) {
        add_datagram(pending_.data(), pending_.size());
        datagrams_.back().second = pending_values_;
    }
    pending_.clear();
    pending_values_ = 0;
}

// Connects the socket to a receiver on this headset, because only a connected socket shows that nothing listens.
void OscSink::update_connection() {
    const bool local = !via_ && (ntohl(dest_.sin_addr.s_addr) >> 24) == 127;
    if (local == connected_ && (!local || (dest_.sin_addr.s_addr == connected_to_.sin_addr.s_addr &&
                                           dest_.sin_port == connected_to_.sin_port)))
        return;
    if (via_)
        return;   // This batch does not use the own socket.
    sockaddr_in to = dest_;
    if (!local)
        to.sin_family = AF_UNSPEC;   // This ends the connection.
    connected_ = connect(sock_, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) == 0 && local;
    connected_to_ = dest_;
    no_receiver_ = false;
}

// True when the kernel reported that nothing listens on the port, which clears the report.
bool OscSink::refused(int fd) {
    int error = 0;
    socklen_t len = sizeof(error);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == ECONNREFUSED;
}

void OscSink::flush() {
    end_bundle();
    const size_t n = datagrams_.size();
    if (!n)
        return;
    update_connection();
    const bool connected = connected_ && !via_;
    const int fd = via_ ? via_->fd : sock_;
    no_receiver_ = no_receiver_ && connected;
    iov_.resize(n);
    msgs_.assign(n, {});
    for (size_t i = 0, at = 0; i < n; at = datagrams_[i++].first) {
        iov_[i] = {batch_.data() + at, datagrams_[i].first - at};
        msgs_[i].msg_hdr.msg_iov = &iov_[i];
        msgs_[i].msg_hdr.msg_iovlen = 1;
        if (!connected) {
            msgs_[i].msg_hdr.msg_name = &dest_;
            msgs_[i].msg_hdr.msg_namelen = sizeof(dest_);
        }
    }
    bool again = false;   // This datagram failed because of an earlier one.
    for (size_t i = 0; i < n;) {
        // While nothing listens, one datagram for each batch is enough to see a new receiver.
        const size_t want = no_receiver_ ? 1 : n - i;
        const int sent = sendmmsg(fd, &msgs_[i], unsigned(want), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent > 0) {
            size_t values = 0;
            for (int k = 0; k < sent; k++)
                values += datagrams_[i++].second;
            messages_.tick(values);
            again = false;
            if (no_receiver_ && refused(fd))
                break;
            no_receiver_ = connected && size_t(sent) < want;
        } else if (connected && errno == ECONNREFUSED && !again) {
            no_receiver_ = again = true;
        } else {
            // Drop the datagram if it fails, because the next update replaces it.
            send_failed();
            i++;
            again = false;
        }
    }
    batch_.clear();
    datagrams_.clear();
}

void OscSink::send_failed() {
    const int error = errno;
    send_errors_.add();
    uint64_t now = mono_ns();
    if (now - last_error_log_ns_ > 5000000000ull) {
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &dest_.sin_addr, ip, sizeof(ip));
        LOG.warn("%s: send to %s:%d failed: %s", name_.c_str(), ip, ntohs(dest_.sin_port), strerror(error));
        last_error_log_ns_ = now;
    }
}

void OscSink::run() {
    const uint64_t min_period_ns = max_rate_hz_ > 0 ? uint64_t(1e9 / max_rate_hz_) : 0;
    uint64_t seq = 0, last_batch_ns = 0, generation = 0;
    std::vector<uint64_t> last_sent_t;   // The t_ns of the last value that the sink sent for each signal.
    std::vector<std::vector<uint8_t>> messages;   // The OSC message for each signal, or empty if it is excluded.
    ExpressionState::Snapshot snap;

    while (!stop_) {
        if (test_pattern_) {
            // Send the test pattern at about 120 Hz.
            sleep_ns(8333333);
        } else {
            seq = state_.wait_update(seq, std::chrono::milliseconds(200));
        }
        if (stop_)
            break;
        uint64_t now = mono_ns();
        if (min_period_ns && now - last_batch_ns < min_period_ns)
            continue;
        last_batch_ns = now;

        bool resend_all = false;
        if (destination_) {
            uint64_t g = 0;
            if (!destination_->get(&dest_, &g, &via_)) {
                destination_->wait_set(std::chrono::milliseconds(200));   // Updates do not wake the thread without a receiver.
                continue;
            }
            resend_all = g != generation;
            generation = g;
        }

        state_.snapshot(snap);
        if (messages.size() != snap.names.size()) {
            // Make the messages again if the number of signals changes.
            messages.clear();
            for (const auto &nm : snap.names) {
                // Never send a signal whose name starts with '_', because it is an internal signal.
                if (nm.starts_with('_') || std::find(exclude_.begin(), exclude_.end(), nm) != exclude_.end()) {
                    messages.emplace_back();
                    continue;
                }
                auto r = rename_.find(nm);
                uint8_t buf[256];
                const size_t n = osc::encode_float(prefix_ + "/" + (r != rename_.end() ? r->second : nm), 0, buf, sizeof(buf));
                messages.emplace_back(buf, buf + n);   // A name that is too long gives an empty message.
            }
            last_sent_t.assign(snap.names.size(), 0);
        }
        if (resend_all)   // Send each current value once to a new receiver or path.
            std::fill(last_sent_t.begin(), last_sent_t.end(), 0);

        for (size_t i = 0; i < snap.signals.size(); i++) {
            if (messages[i].empty())
                continue;
            if (test_pattern_) {
                double t = double(now) / 1e9;
                float v = float(0.5 + 0.5 * std::sin(t * 1.5 + double(i) * 0.7));
                // The EyeX and EyeY signals use the range -1 to 1, and the other signals use 0 to 1.
                const std::string &nm = snap.names[i];
                if (nm.size() > 4 && (nm.ends_with("EyeX") || nm.ends_with("EyeY")))
                    v = v * 2.0f - 1.0f;
                add(messages[i], v);
                continue;
            }
            const Signal &s = snap.signals[i];
            if (s.t_ns == 0 || s.t_ns == last_sent_t[i])
                continue;   // The signal has no value or did not change after the last send.
            last_sent_t[i] = s.t_ns;
            add(messages[i], s.value);
        }
        flush();
        via_.reset();   // Do not keep the socket of a path open between batches.
    }
}

}
