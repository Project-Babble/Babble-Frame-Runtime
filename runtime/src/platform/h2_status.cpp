#include "platform/h2_status.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <utility>

namespace babble {

namespace fs = std::filesystem;

namespace {

// Returns the first line of a file, or an empty string.
std::string read_line(const fs::path &path) {
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

std::optional<double> read_number(const fs::path &path) {
    std::ifstream file(path);
    double v = 0;
    return file >> v ? std::optional(v) : std::nullopt;
}

bool has(const std::string &text, const char *part) { return text.find(part) != std::string::npos; }

// The H2 service gives only a text, so a text that is not known here counts as an error.
H2Status::State state_of(const std::string &line) {
    using S = H2Status::State;
    for (const char *part : {"The headset sleeps", "H2 is stopp", "H2 is switched off", "H2 is off after a sleep"})
        if (has(line, part))
            return S::Off;
    for (const char *part : {"H2 waits", "when you take the headset off", "after SteamVR restarts"})
        if (has(line, part))
            return S::Waiting;
    for (const char *part : {"H2 is starting", "It tries again"})
        if (has(line, part))
            return S::Starting;
    return S::Error;
}

// Reads the hottest DSP sensor and the power of the two DSP rails.
void read_sensors(const fs::path &sys_class, H2Status &out) {
    std::error_code ec;
    for (const auto &zone : fs::directory_iterator(sys_class / "thermal", ec)) {
        const std::string type = read_line(zone.path() / "type");
        if (!type.starts_with("nsphvx") && !type.starts_with("nsphmx"))
            continue;
        if (const auto t = read_number(zone.path() / "temp"))
            out.temperature_c = std::max(out.temperature_c.value_or(-273), std::round(*t / 1000));
    }
    std::optional<double> nsp1, nsp2;
    for (const auto &chip : fs::directory_iterator(sys_class / "hwmon", ec)) {
        if (!read_line(chip.path() / "name").starts_with("max34417"))
            continue;
        for (int i = 1; i <= 4; i++) {
            const std::string power = "power" + std::to_string(i), label = read_line(chip.path() / (power + "_label"));
            if (label == "nsp1" || label == "nsp2")
                (label == "nsp1" ? nsp1 : nsp2) = read_number(chip.path() / (power + "_average"));
        }
    }
    if (nsp1 && nsp2)
        out.power_w = std::round((*nsp1 + *nsp2) / 1e4) / 100;
}

// Reads the optional status.json, and ignores a file that is damaged or that the H2 service no longer writes.
void read_details(const fs::path &path, H2Status &out) {
    std::ifstream file(path);
    if (!file)
        return;
    const auto j = nlohmann::json::parse(file, nullptr, false);
    if (!j.is_object())
        return;
    auto number = [&](const char *key) -> std::optional<double> {
        const auto it = j.find(key);
        return it != j.end() && it->is_number() && std::fabs(it->get<double>()) < 1e9 ? std::optional(it->get<double>())
                                                                                      : std::nullopt;
    };
    auto rounded = [&](const char *key, double scale) -> std::optional<int> {
        const auto v = number(key);
        return v ? std::optional(int(std::lround(*v / scale))) : std::nullopt;
    };
    timespec now{};
    clock_gettime(CLOCK_BOOTTIME, &now);
    if (const auto at = number("boottime_s"); !at || std::fabs(double(now.tv_sec) - *at) > 30)
        return;
    out.hmx_mhz = rounded("hmx_khz", 1000);
    out.memory_mhz = rounded("memory_khz", 1000);
    out.errors = rounded("errors", 1);
    for (const auto &[key, text] : {std::pair{"image", &out.image}, {"guest", &out.guest}})
        if (const auto it = j.find(key); it != j.end() && it->is_string())
            *text = it->get<std::string>();
}

}

H2Status read_h2_status(const fs::path &root, bool page) {
    H2Status out;
    std::error_code ec;
    out.installed = fs::exists(root / "etc/systemd/system/babble-h2-boot.service", ec);
    if (!out.installed)
        return out;
    const fs::path run = root / "run/babble-h2";
    out.line = read_line(run / "state").substr(0, 400);   // A damaged file must not slow the dashboard down.
    // systemd keeps this folder for as long as the H2 supervisor runs.
    const std::string unit = read_line(run / "unit");
    const bool alive = !unit.empty() && !has(unit, "/") &&
                       fs::exists(root / "sys/fs/cgroup/system.slice" / (unit + ".service"), ec);
    if (!out.line.empty())
        out.state = state_of(out.line);
    else if (alive)
        out.state = fs::exists(root / "run/babble-eye/ring.sock", ec) ? H2Status::State::Running
                                                                      : H2Status::State::Starting;
    if (page && alive)
        read_details(run / "status.json", out);
    if (page)
        read_sensors(root / "sys/class", out);
    return out;
}

void H2Monitor::start(ThreadSpec thread, fs::path root) {
    stop();
    root_ = std::move(root);
    stop_ = false;
    need_ = Need::None;
    thread_ = start_thread(std::move(thread), [this] { run(); });
}

void H2Monitor::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void H2Monitor::need(Need n) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::exchange(need_, n) == n)
            return;
    }
    cv_.notify_all();
}

H2Status H2Monitor::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void H2Monitor::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    // The first read tells if Settings has a DSP row.
    for (bool first = true; !stop_; first = false) {
        const Need need = need_;
        auto changed = [&] { return stop_ || need_ != need; };
        if (need != Need::None || first) {
            lock.unlock();
            H2Status fresh = read_h2_status(root_, need == Need::Page);
            lock.lock();
            status_ = std::move(fresh);
        }
        if (need == Need::None)
            cv_.wait(lock, changed);
        else
            cv_.wait_for(lock, std::chrono::seconds(need == Need::Page ? 1 : 5), changed);
    }
}

}
