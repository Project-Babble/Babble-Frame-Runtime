#include "platform/diagnostics.h"

#include "babble_version.h"
#include "camera/usb/usb_device.h"
#include "core/config.h"
#include "defaults_json.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <string_view>

#include <sys/utsname.h>
#include <unistd.h>

namespace babble::diag {

namespace {

namespace fs = std::filesystem;

std::string read_line(const fs::path &p) {
    std::ifstream in(p);
    std::string s;
    std::getline(in, s);
    return s;
}

// Returns a value from /etc/os-release without its quotes.
std::string os_release(const std::string &key) {
    std::ifstream in("/etc/os-release");
    std::string line;
    while (std::getline(in, line))
        if (line.rfind(key + "=", 0) == 0) {
            std::string v = line.substr(key.size() + 1);
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
                v = v.substr(1, v.size() - 2);
            return v;
        }
    return "";
}

// Returns true for config keys, such as upload credentials, whose values must not go in the log.
bool secret_path(const std::string &path) {
    const std::string leaf = path.substr(path.rfind('/') + 1);
    for (const char *w : {"key", "secret", "password", "token", "credential"})
        if (leaf.find(w) != std::string::npos)
            return true;
    return false;
}

std::string short_value(const nlohmann::json &v) {
    std::string s = v.dump();
    return s.size() > 120 ? s.substr(0, 117) + "..." : s;
}

void hide_secrets(nlohmann::json &j, const std::string &path) {
    for (auto it = j.begin(); it != j.end(); ++it) {
        const std::string p = path + "/" + it.key();
        if (it.value().is_object())
            hide_secrets(it.value(), p);
        else if (secret_path(p))
            it.value() = "(hidden)";
    }
}

void replace_all(std::string &text, const std::string &what, const std::string &with) {
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += with.size())
        text.replace(at, what.size(), with);
}

// Returns the length of the IPv4 address at the start of s, or 0.
size_t ipv4_length(std::string_view s) {
    size_t at = 0;
    for (int part = 0; part < 4; part++) {
        if (part && (at >= s.size() || s[at++] != '.'))
            return 0;
        const size_t first = at;
        int value = 0;
        while (at < s.size() && at - first < 3 && isdigit(uint8_t(s[at])))
            value = value * 10 + (s[at++] - '0');
        if (at == first || value > 255)
            return 0;
    }
    if (at < s.size() && s[at] == '.')   // It can be the end of a sentence.
        return at + 1 < s.size() && isdigit(uint8_t(s[at + 1])) ? 0 : at;
    return at < s.size() && isdigit(uint8_t(s[at])) ? 0 : at;
}

// Returns the length of the "vvvv:pppp:" of a USB camera id at the start of s when a serial follows, or 0.
size_t camera_id_length(std::string_view s) {
    if (s.size() < 11 || s[4] != ':' || s[9] != ':' || isspace(uint8_t(s[10])) || s[10] == '(')
        return 0;
    for (size_t i : {0, 1, 2, 3, 5, 6, 7, 8})
        if (!isxdigit(uint8_t(s[i])))
            return 0;
    return 10;
}

}

nlohmann::json without_secrets(nlohmann::json cfg) {
    if (cfg.is_object())
        hide_secrets(cfg, "");
    return cfg;
}

std::string hide_private(std::string text, const std::vector<std::string> &camera_ids) {
    for (const auto &id : camera_ids)   // A serial can have spaces, which the search below does not know.
        if (id.size() > 10 && id[4] == ':' && id[9] == ':')   // An id without a serial has "@" and the USB port here.
            replace_all(text, id, id.substr(0, 10) + "(hidden serial)");
    std::string out;
    std::vector<std::string> addresses;   // Each address keeps its number in the report.
    for (size_t at = 0; at < text.size();) {
        const std::string_view rest = std::string_view(text).substr(at);
        const char before = at ? text[at - 1] : ' ';
        const bool start = !isalnum(uint8_t(before)) && before != '.';
        if (const size_t n = start ? ipv4_length(rest) : 0) {
            const std::string a(rest.substr(0, n));
            if (a.rfind("127.", 0) == 0 || a == "0.0.0.0") {
                out += a;
            } else {
                const auto it = std::find(addresses.begin(), addresses.end(), a);
                out += "(hidden address " + std::to_string(it - addresses.begin() + 1) + ")";
                if (it == addresses.end())
                    addresses.push_back(a);
            }
            at += n;
        } else if (const size_t id = start && before != ':' ? camera_id_length(rest) : 0) {
            out += std::string(rest.substr(0, id)) + "(hidden serial)";
            at += std::min(rest.size(), rest.find_first_of(" \t\n\"',;/)", id));
        } else {
            out += text[at++];
        }
    }
    return out;
}

std::vector<std::string> session_info(const nlohmann::json &cfg, const fs::path &models_dir) {
    std::vector<std::string> out;
    utsname u{};
    uname(&u);
    double uptime = 0;
    if (FILE *f = fopen("/proc/uptime", "r")) {
        if (fscanf(f, "%lf", &uptime) != 1)
            uptime = 0;
        fclose(f);
    }
    out.push_back(std::string("version ") + BABBLE_VERSION_DISPLAY + ", profile " + BABBLE_PROFILE_NAME + ", pid " +
                  std::to_string(getpid()));
    out.push_back(std::string("system ") + u.sysname + " " + u.release + " " + u.machine + ", " +
                  os_release("PRETTY_NAME") + " (build " + os_release("BUILD_ID") + "), up " +
                  std::to_string(int(uptime / 60)) + " min");

    // Log the changes that the config makes to the built-in defaults.
    std::string err;
    auto defaults = parse_json(kDefaultsJson, &err);
    if (defaults) {
        const auto patch = nlohmann::json::diff(*defaults, cfg);
        if (patch.empty())
            out.push_back("config: all defaults");
        for (const auto &op : patch) {
            const std::string what = op.value("op", "");
            const std::string path = op.value("path", "");
            if (what == "remove")
                out.push_back("config: " + path + " removed");
            else if (secret_path(path))
                out.push_back("config: " + path + " set (not logged)");
            else
                out.push_back("config: " + path + " = " + short_value(op.value("value", nlohmann::json())));
        }
    }

    std::error_code ec;
    std::vector<std::string> models;
    for (const auto &e : fs::directory_iterator(models_dir, ec))
        if (e.path().extension() == ".pte")
            models.push_back(e.path().filename().string() + " (" +
                             std::to_string((e.file_size(ec) + 512 * 1024) / (1024 * 1024)) + " MB)");
    std::sort(models.begin(), models.end());
    std::string m;
    for (const auto &s : models)
        m += (m.empty() ? "" : ", ") + s;
    out.push_back("models in " + models_dir.string() + ": " + (m.empty() ? "none" : m));

    std::string devices;
    for (const auto &d : usb::list_all()) {
        char vp[16];
        snprintf(vp, sizeof(vp), "%04x:%04x", d.vendor, d.product);
        if (d.vendor == 0x1d6b)
            continue;   // Skip the Linux root hubs.
        devices += (devices.empty() ? "" : ", ") + std::string(vp) + " " + usb::device_label(d);
    }
    out.push_back("usb devices: " + (devices.empty() ? std::string("none") : devices));
    return out;
}

std::vector<std::string> thread_report() {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto &t : fs::directory_iterator("/proc/self/task", ec)) {
        const std::string tid = t.path().filename().string();
        const std::string comm = read_line(t.path() / "comm");
        const std::string wchan = read_line(t.path() / "wchan");
        std::string state = "?", cpus = "?";
        std::ifstream st(t.path() / "status");
        std::string line;
        while (std::getline(st, line)) {
            if (line.rfind("State:", 0) == 0)
                state = line.substr(line.find_first_not_of(" \t", 6));
            else if (line.rfind("Cpus_allowed_list:", 0) == 0)
                cpus = line.substr(line.find_first_not_of(" \t", 18));
        }
        out.push_back("thread " + tid + " " + comm + ": " + state + ", waiting in " +
                      (wchan.empty() || wchan == "0" ? "-" : wchan) + ", cpus " + cpus);
    }
    return out;
}

fs::path write_file(const fs::path &dir, const std::string &text, int keep) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const time_t now = time(nullptr);
    tm local{};
    localtime_r(&now, &local);
    char name[64];
    strftime(name, sizeof(name), "diag-%Y%m%d-%H%M%S.txt", &local);
    const fs::path path = dir / name;
    {
        std::ofstream f(path);
        f << text;
        if (!f)
            return {};
    }
    // Keep only the newest `keep` files.
    std::vector<fs::path> all;
    for (const auto &e : fs::directory_iterator(dir, ec))
        if (e.path().filename().string().rfind("diag-", 0) == 0)
            all.push_back(e.path());
    std::sort(all.begin(), all.end());
    for (size_t i = 0; i + size_t(keep) < all.size(); i++)
        fs::remove(all[i], ec);
    return path;
}

}
