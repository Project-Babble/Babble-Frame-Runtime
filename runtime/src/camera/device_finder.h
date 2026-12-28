#pragma once

#include "core/threading.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace babble {

// Asks a source plugin which devices it can use, through the C ABI in babble/device_plugin.h. A search runs on its own
// thread, and the devices are in result() as soon as the plugin finds them.
class DeviceFinder {
public:
    struct Device {
        std::string id, label, detail;
        bool found = false;   // False if an earlier search found the device and the last one did not.
    };
    struct Result {
        std::string plugin;             // The id of the plugin that the devices are for.
        std::vector<Device> devices;
        bool scanning = false, scanned = false;
        std::string error;              // The reason why the last search failed, or "".
    };

    explicit DeviceFinder(ThreadSpec thread, uint32_t timeout_ms = 5000)
        : thread_spec_(std::move(thread)), timeout_ms_(timeout_ms) {}
    ~DeviceFinder() { stop(); }

    // Starts a search with the library of a plugin. A search for another plugin stops first, and a second request for
    // the same plugin does nothing while its search runs.
    void scan(const std::string &plugin, const std::string &library, const nlohmann::json &config);
    // Stops the search and its thread. After this, scan() does nothing.
    void stop();
    Result result() const;

private:
    struct Request {
        std::string plugin, library, config;
    };
    struct Search;   // One call of the plugin.

    void run();
    // Returns the reason of a failure, or "".
    std::string search(const Request &r);

    ThreadSpec thread_spec_;
    uint32_t timeout_ms_;
    std::thread thread_;
    std::atomic<bool> cancel_{false};

    mutable std::mutex mutex_;   // This mutex guards the members below.
    std::condition_variable cv_;
    std::optional<Request> next_;
    bool stop_ = false;
    Result result_;
};

}
