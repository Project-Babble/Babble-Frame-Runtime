#include "core/config.h"

#include "core/log.h"
#include "core/paths.h"
#include "defaults_json.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>

#include <fcntl.h>
#include <unistd.h>

namespace {
const babble::log::Logger LOG("config");
}

namespace babble {

std::optional<json> parse_json(const std::string &text, std::string *error) {
    try {
        return json::parse(text, nullptr, true, true);
    } catch (const json::exception &e) {
        if (error)
            *error = e.what();
        return std::nullopt;
    }
}

json merge_config(json defaults, const json &user) {
    defaults.merge_patch(user);
    return defaults;
}

namespace {

const char *kind(const json &j) {
    if (j.is_object()) return "object";
    if (j.is_array()) return "array";
    if (j.is_string()) return "string";
    if (j.is_boolean()) return "boolean";
    if (j.is_number()) return "number";
    return "null";
}

// These options can have more than one type, for example "ipd" can be "auto" or a value in metres.
bool flexible(const std::string &key) {
    for (const char *k : {"ipd", "one_euro", "pupil_one_euro_mm", "prereleases", "vendor", "product", "controls_on_start",
                          "strobe"})
        if (key == k)
            return true;
    return false;
}

void fix_types_at(json &cfg, const json &defaults, const std::string &path, std::vector<std::string> &fixed) {
    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        if (!cfg.contains(it.key()) || it.value().is_null() || flexible(it.key()))
            continue;
        json &v = cfg[it.key()];
        const std::string p = path + "/" + it.key();
        if (it.value().is_object() && v.is_object()) {
            fix_types_at(v, it.value(), p, fixed);
        } else if (std::string(kind(v)) != kind(it.value())) {
            fixed.push_back(p + ": " + kind(v) + ", expected " + kind(it.value()));
            v = it.value();
        }
    }
}

// Collects the JSON pointer of each leaf value in a JSON object.
void leaves(const json &j, const std::string &path, std::vector<std::string> &out) {
    for (auto it = j.begin(); it != j.end(); ++it) {
        const std::string p = path + "/" + it.key();
        if (it.value().is_object() && !it.value().empty())
            leaves(it.value(), p, out);
        else
            out.push_back(p);
    }
}

}

std::vector<std::string> fix_types(json &cfg, const json &defaults) {
    std::vector<std::string> fixed;
    if (cfg.is_object() && defaults.is_object())
        fix_types_at(cfg, defaults, "", fixed);
    return fixed;
}

std::vector<std::string> changed_settings(const json &from, const json &to, const std::string &path) {
    if (!from.is_object() || !to.is_object())
        return from == to ? std::vector<std::string>{} : std::vector<std::string>{path};
    std::vector<std::string> out;
    for (const auto &[key, v] : to.items()) {
        const std::string p = (json::json_pointer(path) / key).to_string();
        if (!from.contains(key)) {
            out.push_back(p);
            continue;
        }
        const auto inner = changed_settings(from[key], v, p);
        out.insert(out.end(), inner.begin(), inner.end());
    }
    for (const auto &[key, v] : from.items())
        if (!to.contains(key))
            out.push_back((json::json_pointer(path) / key).to_string());
    return out;
}

const json &section(const json &cfg, const char *key) {
    static const json empty = json::object();
    if (!cfg.is_object())
        return empty;
    auto it = cfg.find(key);
    return it != cfg.end() && it->is_object() ? *it : empty;
}

namespace {

enum class Layer { Missing, Loaded, Broken };

// Reads one user layer, merges it into config and puts the layer in *layer_out.
Layer merge_layer(const std::filesystem::path &file, json &config, std::string *error, json *layer_out = nullptr) {
    std::ifstream in(file);
    if (!in)
        return Layer::Missing;
    std::stringstream ss;
    ss << in.rdbuf();
    auto user = parse_json(ss.str(), error);
    if (!user)
        return Layer::Broken;
    if (!user->is_object()) {
        *error = "top level is not an object";
        return Layer::Broken;
    }
    config = merge_config(std::move(config), *user);
    if (layer_out)
        *layer_out = std::move(*user);
    return Layer::Loaded;
}

}

json safe_config(const json &cfg) {
    std::string err;
    json out = parse_json(kDefaultsJson, &err).value_or(json::object());
    std::vector<std::string> keep = {"/mouth_source", "/pc_address", "/dashboard/enabled", "/sources/face/camera"};
    for (const auto &[name, on] : section(out, "outputs").items())
        keep.push_back("/outputs/" + name);
    for (const auto &[name, source] : section(out, "sources").items())
        keep.push_back("/sources/" + name + "/tracking");
    for (const auto &id : keep) {
        const json::json_pointer ptr(id);
        if (cfg.contains(ptr) && out.contains(ptr) && std::string(kind(cfg[ptr])) == kind(out[ptr]))
            out[ptr] = cfg[ptr];
    }
    return out;
}

json modules(const json &cfg, const char *key) {
    json out = json::object();
    for (const auto &[name, m] : section(cfg, key).items()) {
        const bool ok = m.is_object() && (!m.contains("enabled") || m["enabled"].is_boolean()) &&
                        (!m.contains("type") || m["type"].is_string()) &&
                        (!m.contains("output") || m["output"].is_string());
        if (ok)
            out[name] = m;
        else
            LOG.error("config: ignoring /%s/%s: a module is an object with a boolean \"enabled\" and a text \"type\"", key,
                      name.c_str());
    }
    return out;
}

std::string migrate_output_choice(json &config, const std::vector<const json *> &layers) {
    std::string old;
    for (const json *layer : layers)
        if (layer->is_object() && layer->contains("output") && (*layer)["output"].is_string())
            old = (*layer)["output"].get<std::string>();
    if (old.empty())
        return "";
    if (config.contains("outputs") && config["outputs"].is_object())
        for (auto &[id, on] : config["outputs"].items())
            if (std::none_of(layers.begin(), layers.end(), [&](const json *l) { return section(*l, "outputs").contains(id); }))
                on = id == old;
    config.erase("output");
    return old;
}

bool migrate_face_mirror(json &config, const std::vector<const json *> &layers) {
    std::optional<bool> mirror;
    bool flip_set = false;
    for (const json *layer : layers) {
        const json &face = section(section(*layer, "pipelines"), "face");
        if (face.contains("mirror") && face["mirror"].is_boolean())
            mirror = face["mirror"].get<bool>();
        flip_set |= section(section(*layer, "sources"), "face").contains("tracker_flip_h");
    }
    if (config.contains("pipelines") && config["pipelines"].contains("face") && config["pipelines"]["face"].is_object())
        config["pipelines"]["face"].erase("mirror");
    if (!mirror || flip_set)
        return false;
    config["sources"]["face"]["tracker_flip_h"] = *mirror;
    return true;
}

std::vector<std::string> reset_old_defaults(json &config, const json &defaults) {
    // The eye image of the versions before 1.4 was 512x512, and their pupil model took a crop of 128 px.
    static const std::pair<const char *, json> kOld[] = {
        {"/sources/eye/crop/left", {16, 56, 400, 400}},
        {"/sources/eye/crop/right", {16, 0, 400, 400}},
        {"/pipelines/eye/pupil_crop_px", 128},
    };
    std::vector<std::string> reset;
    for (const auto &[id, old] : kOld) {
        const json::json_pointer ptr(id);
        if (!config.contains(ptr) || config[ptr] != old || !defaults.contains(ptr))
            continue;
        config[ptr] = defaults[ptr];
        reset.push_back(id);
    }
    return reset;
}

std::filesystem::path default_settings_file() { return paths::config_dir() / "settings.json"; }

bool replace_file(const std::filesystem::path &file, const std::string &text, std::string *error) {
    std::filesystem::path tmp = file;
    tmp += ".tmp";
    auto fail = [&](const std::string &what) {
        if (error)
            *error = what + ": " + strerror(errno);
        unlink(tmp.c_str());
        return false;
    };
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return fail("cannot write " + tmp.string());
    size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done += size_t(n);
    }
    const bool written = done == text.size() && fsync(fd) == 0;
    const int write_errno = errno;
    if (close(fd) != 0 || !written) {
        if (!written)
            errno = write_errno;
        return fail("cannot write " + tmp.string());
    }
    if (rename(tmp.c_str(), file.c_str()) != 0)
        return fail("cannot replace " + file.string());
    return true;
}

bool save_setting(const std::filesystem::path &settings_file, const json::json_pointer &where, const json &value,
                  std::string *error) {
    json doc = json::object();
    {
        std::ifstream in(settings_file);
        if (in) {
            std::stringstream ss;
            ss << in.rdbuf();
            std::string parse_error;
            auto parsed = parse_json(ss.str(), &parse_error);
            if (parsed && parsed->is_object()) {
                doc = std::move(*parsed);
            } else {
                // Keep the broken file for inspection so that the saved settings are not lost.
                std::filesystem::path bad = settings_file;
                bad += ".bad";
                std::error_code ec;
                std::filesystem::rename(settings_file, bad, ec);
                LOG.warn("config: %s was unreadable (%s); moved it to %s and started a new one", settings_file.c_str(),
                         parsed ? "top level is not an object" : parse_error.c_str(), bad.c_str());
            }
        }
    }
    doc[where] = value;
    return replace_file(settings_file, doc.dump(2) + "\n", error);
}

ConfigLoad load_config(const std::optional<std::filesystem::path> &user_file_override,
                       const std::optional<std::filesystem::path> &settings_file_override) {
    ConfigLoad out;
    std::string err;
    auto defaults = parse_json(kDefaultsJson, &err);
    if (!defaults) {
        // A parse failure of the compiled-in defaults is a build bug.
        LOG.error("built-in defaults.json is invalid: %s", err.c_str());
        out.config = json::object();
    } else {
        out.config = *defaults;   // The type check below also uses the defaults.
    }

    out.user_file = user_file_override ? *user_file_override : paths::config_dir() / "config.json";
    json user_layer;
    out.user_loaded = merge_layer(out.user_file, out.config, &out.error, &user_layer) == Layer::Loaded;
    out.settings_file = settings_file_override ? *settings_file_override : default_settings_file();
    json settings_layer;
    out.settings_loaded =
        merge_layer(out.settings_file, out.config, &out.settings_error, &settings_layer) == Layer::Loaded;
    if (out.settings_loaded)
        leaves(settings_layer, "", out.settings_overrides);
    out.legacy_output = migrate_output_choice(out.config, {&user_layer, &settings_layer});
    migrate_face_mirror(out.config, {&user_layer, &settings_layer});
    if (defaults) {
        out.type_fixes = fix_types(out.config, *defaults);
        out.old_defaults = reset_old_defaults(out.config, *defaults);
    }
    return out;
}

}
