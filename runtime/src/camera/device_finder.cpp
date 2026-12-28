#include "camera/device_finder.h"

#include "core/clock.h"
#include "core/log.h"
#include "core/plugin_library.h"

#include <babble/device_plugin.h>

#include <algorithm>
#include <cstring>

namespace {
const babble::log::Logger LOG("source");
}

namespace babble {

namespace {

constexpr size_t kMaxDevices = 64, kMaxText = 200;

// Device names can come from the network, so make them safe for one line on the page and for JSON.
std::string clean(const char *text) {
    std::string s = text ? std::string(text, strnlen(text, kMaxText)) : "";
    for (char &c : s)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
            c = ' ';
    using json = nlohmann::json;
    return json::parse(json(s).dump(-1, ' ', false, json::error_handler_t::replace)).get<std::string>();
}

}

struct DeviceFinder::Search {
    DeviceFinder &finder;
    std::string plugin;
    uint64_t end_ns;
    std::vector<std::string> seen;   // Lock mutex_ of the finder to use seen and error.
    std::string error;

    static void log(void *ctx, int level, const char *message) {
        auto *self = static_cast<Search *>(ctx);
        if (level == BABBLE_LOG_ERROR) {
            std::lock_guard lock(self->finder.mutex_);
            self->error = clean(message);
        }
        log_plugin_line(self->plugin, level, message);
    }
    static int stopping(void *ctx) {
        auto *self = static_cast<Search *>(ctx);
        return self->finder.cancel_ || mono_ns() >= self->end_ns ? 1 : 0;
    }
    static void found(void *ctx, const babble_device_v1 *d) {
        auto *self = static_cast<Search *>(ctx);
        // A changed id would not work as a setting, so ignore such a device.
        if (!d || !d->id || !*d->id || strnlen(d->id, kMaxText + 1) > kMaxText || clean(d->id) != d->id) {
            LOG.warn("%s: ignoring a device with a bad id", self->plugin.c_str());
            return;
        }
        Device next{d->id, clean(d->label), clean(d->detail), true};
        if (next.label.empty())
            next.label = next.id;
        std::lock_guard lock(self->finder.mutex_);
        if (self->finder.result_.plugin != self->plugin)
            return;   // The user opened the list of another plugin.
        auto &devices = self->finder.result_.devices;
        const auto it = std::find_if(devices.begin(), devices.end(), [&](const Device &x) { return x.id == next.id; });
        if (it == devices.end() && devices.size() >= kMaxDevices)
            return;
        if (std::find(self->seen.begin(), self->seen.end(), next.id) == self->seen.end())
            self->seen.push_back(next.id);
        if (it == devices.end())
            devices.push_back(std::move(next));
        else
            *it = std::move(next);
    }
};

void DeviceFinder::scan(const std::string &plugin, const std::string &library, const nlohmann::json &config) {
    std::lock_guard lock(mutex_);
    if (stop_ || (result_.scanning && result_.plugin == plugin))
        return;
    if (result_.plugin != plugin) {
        cancel_ = true;   // This only has an effect on a search that runs.
        result_ = {};
        result_.plugin = plugin;
    }
    result_.scanning = true;
    next_ = Request{plugin, library, config.dump()};
    if (!thread_.joinable())
        thread_ = start_thread(thread_spec_, [this] { run(); });
    cv_.notify_one();
}

void DeviceFinder::stop() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        cancel_ = true;
    }
    cv_.notify_one();
    if (thread_.joinable())
        thread_.join();
}

DeviceFinder::Result DeviceFinder::result() const {
    std::lock_guard lock(mutex_);
    return result_;
}

void DeviceFinder::run() {
    for (;;) {
        Request r;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] { return stop_ || next_; });
            if (stop_)
                return;
            r = std::move(*next_);
            next_.reset();
            cancel_ = false;
        }
        const std::string error = search(r);
        std::lock_guard lock(mutex_);
        if (result_.plugin != r.plugin || next_)
            continue;   // The user opened the list of another plugin.
        result_.scanning = false;
        result_.scanned = true;
        result_.error = error;
        const auto n = std::count_if(result_.devices.begin(), result_.devices.end(), [](const Device &d) { return d.found; });
        if (error.empty())
            LOG.info("%s: the search found %d device(s)", r.plugin.c_str(), int(n));
        else
            LOG.warn("%s: the search for devices failed: %s", r.plugin.c_str(), error.c_str());
    }
}

std::string DeviceFinder::search(const Request &r) {
    PluginLibrary library;   // This does not load the library a second time if the source of the plugin runs.
    std::string error;
    void *fn = library.open(r.library, BABBLE_DEVICES_PLUGIN_ENTRY, &error);
    if (!fn) {
        LOG.warn("%s: %s", r.plugin.c_str(), error.c_str());
        return "This plugin cannot search for devices";
    }
    const babble_devices_v1 *api = reinterpret_cast<babble_devices_plugin_v1_fn>(fn)();
    if (!api || api->abi != BABBLE_DEVICES_ABI || !api->find)
        return "Made for another version of Babble";
    Search s{*this, r.plugin, mono_ns() + uint64_t(timeout_ms_) * 1000000ull, {}, {}};
    const babble_devices_host_v1 host{BABBLE_DEVICES_ABI, &s, Search::log, Search::stopping, Search::found};
    const int status = api->find(&host, r.config.c_str(), timeout_ms_);
    std::lock_guard lock(mutex_);
    if (status != 0)
        return s.error.empty() ? "The search for devices failed" : s.error;
    if (result_.plugin == r.plugin && !cancel_)   // The devices that did not answer again are gone.
        for (Device &d : result_.devices)
            d.found = std::find(s.seen.begin(), s.seen.end(), d.id) != s.seen.end();
    return "";
}

}
