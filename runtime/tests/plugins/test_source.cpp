// A source plugin with a device list for the tests, which acts as the "mode" word in its config says.
#include <babble/device_plugin.h>
#include <babble/source_plugin.h>

#include <chrono>
#include <cstring>
#include <string>
#include <thread>

namespace {

struct Source {
    const babble_source_host_v1 *host;
    std::string mode;
    int opens = 0;
    uint8_t pixels[4 * 10] = {};   // Two 4x4 views side by side with 2 bytes of padding in each row.
};

void *create(const babble_source_host_v1 *host, const char *, const char *config) {
    if (strstr(config, "refuse")) {
        host->log(host->ctx, BABBLE_LOG_ERROR, "test refusal");
        return nullptr;
    }
    auto *s = new Source{host, "ok", 0, {}};
    for (const char *mode : {"mono", "absent", "open_error", "read_error", "silent", "bad_frame"})
        if (strstr(config, mode))
            s->mode = mode;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 10; x++)
            s->pixels[y * 10 + x] = uint8_t(x < 4 ? 10 + y : x < 8 ? 20 + y : 255);
    return s;
}

int open(void *self) {
    auto *s = static_cast<Source *>(self);
    s->opens++;
    if (s->mode == "absent")
        return 0;
    if (s->mode == "open_error") {
        s->host->log(s->host->ctx, BABBLE_LOG_ERROR, "test open error");
        return -1;
    }
    return 1;
}

int read(void *self, uint32_t) {
    auto *s = static_cast<Source *>(self);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const babble_image_v1 left{s->pixels, 4, 4, 10}, right{s->pixels + 4, 4, 4, 10}, bad{s->pixels, 4, 4, 2};
    if (s->mode == "silent")
        return 0;
    if (s->mode == "bad_frame") {
        s->host->submit(s->host->ctx, &bad, nullptr, 0);
        s->host->submit(s->host->ctx, nullptr, &right, 0);
        return 0;
    }
    s->host->submit(s->host->ctx, &left, s->mode == "mono" ? nullptr : &right, 0);
    if (s->mode == "read_error") {
        s->host->log(s->host->ctx, BABBLE_LOG_ERROR, "test read error");
        return -1;
    }
    return 0;
}

void close(void *self) {
    auto *s = static_cast<Source *>(self);
    s->host->log(s->host->ctx, BABBLE_LOG_INFO, "test close");
}

void destroy(void *self) { delete static_cast<Source *>(self); }

const babble_source_v1 kPlugin = {BABBLE_SOURCE_ABI, "test_source", "1", create, open, read, close, destroy};

int find(const babble_devices_host_v1 *host, const char *config, uint32_t) {
    auto found = [&](const char *id, const char *label, const char *detail) {
        const babble_device_v1 d{id, label, detail};
        host->found(host->ctx, &d);
    };
    if (strstr(config, "find_error")) {
        host->log(host->ctx, BABBLE_LOG_ERROR, "test find error");
        return -1;
    }
    if (strstr(config, "find_none"))
        return 0;
    found("cam1", "Camera 1", "192.0.2.1");
    if (strstr(config, "find_one"))
        return 0;
    found("cam2", nullptr, nullptr);
    found("cam1", "Camera 1", "192.0.2.9");         // The address changed.
    found("", "no id", nullptr);
    found("bad\nid", "bad id", nullptr);
    found("cam3", "Bad\xff\nname", nullptr);
    while (strstr(config, "find_slow") && !host->stopping(host->ctx))
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return 0;
}

const babble_devices_v1 kDevices = {BABBLE_DEVICES_ABI, find};
}

extern "C" BABBLE_PLUGIN_EXPORT const babble_source_v1 *babble_source_plugin_v1(void) { return &kPlugin; }
extern "C" BABBLE_PLUGIN_EXPORT const babble_devices_v1 *babble_devices_plugin_v1(void) { return &kDevices; }
