#pragma once

#include "core/threading.h"

#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace babble {

// The state of the H2 hypervisor on the compute DSP, as the files of its service and the sensors give it.
struct H2Status {
    enum class State { Off, Starting, Waiting, Running, Error };   // Waiting needs the user or SteamVR.
    bool installed = false;
    State state = State::Off;
    std::string line;   // The reason from the H2 service, or empty if H2 runs or gives no reason.
    // The sensors of the whole DSP, which are read only while the DSP page shows.
    std::optional<double> power_w, temperature_c;
    // The values that only root can read, so they are empty until the H2 service writes them to status.json.
    std::optional<int> hmx_mhz, memory_mhz, errors;
    std::string image, guest;
    bool operator==(const H2Status &) const = default;
};

// Reads the files below root, which is "/" except in tests, and changes nothing.
H2Status read_h2_status(const std::filesystem::path &root, bool sensors);

// Reads the H2 status on its own thread, because a sensor can take some milliseconds.
class H2Monitor {
public:
    ~H2Monitor() { stop(); }
    void start(ThreadSpec thread, std::filesystem::path root = "/");
    void stop();
    // Tells the reader if the DSP page shows, which needs the sensors and a new value each second.
    void show(bool on);
    H2Status status() const;

private:
    void run();

    std::filesystem::path root_;
    std::thread thread_;
    mutable std::mutex mutex_;   // This mutex guards the members below.
    std::condition_variable cv_;
    H2Status status_;
    bool stop_ = false, shown_ = false;
};

}
