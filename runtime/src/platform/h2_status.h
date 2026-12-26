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
    // The values below are read only for the DSP page, and these are the sensors of the whole DSP.
    std::optional<double> power_w, temperature_c;
    // The values that only root can read, so they are empty until the H2 service writes them to status.json.
    std::optional<int> hmx_mhz, memory_mhz, errors;
    std::string image, guest;
    bool operator==(const H2Status &) const = default;
};

// Reads the files below root, which is "/" except in tests, and reads the sensors and status.json only for the page.
H2Status read_h2_status(const std::filesystem::path &root, bool page);

// Reads the H2 status on its own thread, because a sensor can take some milliseconds.
class H2Monitor {
public:
    enum class Need { None, Row, Page };   // The Settings row needs the state, and the DSP page needs all values.
    ~H2Monitor() { stop(); }
    void start(ThreadSpec thread, std::filesystem::path root = "/");
    void stop();
    // Reads each 5 s for the row and each second for the page, and keeps the last values if nothing shows them.
    void need(Need n);
    H2Status status() const;

private:
    void run();

    std::filesystem::path root_;
    std::thread thread_;
    mutable std::mutex mutex_;   // This mutex guards the members below.
    std::condition_variable cv_;
    H2Status status_;
    bool stop_ = false;
    Need need_ = Need::None;
};

}
