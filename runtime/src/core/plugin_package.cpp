#include "core/plugin_package.h"

#include "core/plugin_library.h"
#include "sink/steam_link.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>
#include <system_error>

namespace babble {

namespace fs = std::filesystem;

namespace {

constexpr uintmax_t kMaxManifestBytes = 64 * 1024;
constexpr size_t kMaxText = 200;   // Longer text does not fit on a page.
constexpr int kManifestVersion = 1;

// The ids are parts of paths and of JSON pointers, where a number is an index of a list and not a key.
bool valid_id(const std::string &s) {
    return !s.empty() && s.size() <= 64 && std::isalpha(static_cast<unsigned char>(s[0])) && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-';
    });
}

// Returns the value of a text key, and sets error if the value is not text.
std::string text(const json &j, const char *key, std::string &error) {
    const auto it = j.find(key);
    if (it == j.end())
        return "";
    if (!it->is_string()) {
        error = std::string("plugin.json: \"") + key + "\" is not text";
        return "";
    }
    std::string s = it->get<std::string>();
    if (s.size() > kMaxText)
        error = std::string("plugin.json: \"") + key + "\" is too long";
    return error.empty() ? s : "";
}

// Finds a file in the plugin folder. A plugin cannot name a file outside its folder.
std::string file_in(const fs::path &dir, const std::string &name, std::string &error) {
    std::error_code ec;
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
        error = "plugin.json: \"" + name + "\" is not a file name";
        return "";
    }
    if (!fs::is_regular_file(dir / name, ec)) {
        error = name + " is missing from the plugin folder";
        return "";
    }
    return (dir / name).string();
}

std::string library_in(const fs::path &dir, const std::string &name, std::string &error) {
    return name.empty() ? "" : file_in(dir, name.ends_with(".so") ? name : "lib" + name + ".so", error);
}

std::string check_options(json &options) {
    if (!options.is_array())
        return "plugin.json: \"options\" is not a list";
    std::set<std::string> ids;
    int devices = 0;
    for (json &o : options) {
        if (!o.is_object() || !o.contains("id") || !o["id"].is_string() || !valid_id(o["id"].get<std::string>()))
            return "plugin.json: an option has no valid \"id\"";
        const std::string id = o["id"].get<std::string>(), where = "plugin.json: option \"" + id + "\" ";
        if (!ids.insert(id).second)
            return where + "is there twice";
        std::string error;
        for (const char *key : {"label", "kind", "validate"})
            text(o, key, error);
        if (!error.empty())
            return error;
        const std::string kind = o.value("kind", "choice"), validate = o.value("validate", "");
        if (kind != "choice" && kind != "text" && kind != "device")
            return where + "has an unknown \"kind\"";
        if (o.contains("numeric") && !o["numeric"].is_boolean())
            return where + "has a \"numeric\" that is not true or false";
        if (kind == "device") {   // Without a choice, the plugin picks a device by itself.
            if (o.value("numeric", false))
                return where + "is a device, which cannot be a number";
            if (devices++)
                return "plugin.json has more than one option of the kind \"device\"";
            if (!o.contains("default"))
                o["default"] = "";
        }
        if (!validate.empty() && (kind != "text" || (validate != "port" && validate != "ipv4")))
            return where + "has an unknown \"validate\"";
        if (validate == "port")
            o["numeric"] = true;
        if (validate == "ipv4" && o.value("numeric", false))
            return where + "cannot be a number and an address";
        if (kind == "choice" && (!o.contains("values") || !o["values"].is_array() || o["values"].empty()))
            return where + "has no \"values\"";
        if (o.contains("labels") && (!o["labels"].is_array() || !std::all_of(o["labels"].begin(), o["labels"].end(),
                                                                             [](const json &l) {
                                                                                 return l.is_string() &&
                                                                                        l.get_ref<const std::string &>().size() <= kMaxText;
                                                                             })))
            return where + "has \"labels\" that are not text or are too long";
        if (!o.contains("default")) {
            if (kind != "choice")
                return where + "has no \"default\"";
            o["default"] = o["values"][0];
        }
        if (const std::string why = option_error(o, o["default"]); !why.empty())
            return where + "has a \"default\" that is " + why;
    }
    return "";
}

// Fills p from plugin.json and returns the reason why the plugin cannot run, or "".
std::string read_manifest(PluginPackage &p) {
    if (!valid_id(p.id))
        return "The folder name must start with a letter and can have only letters, digits, - and _";
    const fs::path file = p.dir / "plugin.json";
    std::error_code ec;
    if (!fs::is_regular_file(file, ec))   // To open a pipe can wait without an end.
        return "plugin.json cannot be read";
    const uintmax_t size = fs::file_size(file, ec);
    std::ifstream in(file);
    if (ec || !in)
        return "plugin.json cannot be read";
    if (size > kMaxManifestBytes)
        return "plugin.json is too large";
    std::stringstream ss;
    ss << in.rdbuf();
    std::string parse_error;
    const auto parsed = parse_json(ss.str(), &parse_error);
    if (!parsed || !parsed->is_object())
        return "plugin.json is not valid JSON";
    const json &j = *parsed;

    std::string error;
    if (const std::string name = text(j, "name", error); !name.empty())
        p.name = p.short_name = name;
    if (const std::string name = text(j, "short_name", error); !name.empty())
        p.short_name = name;
    p.version = text(j, "version", error);
    p.description = text(j, "description", error);
    const std::string provides = text(j, "provides", error);
    const std::string source = text(j, "source", error), model = text(j, "model", error),
                      library = text(j, "library", error);
    if (!error.empty())
        return error;
    if (!j.contains("manifest") || !j["manifest"].is_number_integer())
        return "plugin.json has no \"manifest\" version";
    if (j["manifest"] != kManifestVersion)
        return "This plugin needs another version of Babble";

    if (provides == "mouth") {
        p.kind = PluginPackage::Kind::Mouth;
        if (source.empty() && model.empty())
            return "plugin.json has no \"source\" and no \"model\"";
        p.source = library_in(p.dir, source, error);
        if (error.empty())
            p.model = library_in(p.dir, model, error);
    } else if (provides == "output") {
        p.kind = PluginPackage::Kind::Output;
        if (library.empty())
            return "plugin.json has no \"library\"";
        p.library = library_in(p.dir, library, error);
    } else {
        return "plugin.json: \"provides\" must be \"mouth\" or \"output\"";
    }
    if (!error.empty())
        return error;
    if (j.contains("fps")) {
        if (!j["fps"].is_number() || j["fps"].get<double>() <= 0 || j["fps"].get<double>() > 1000)
            return "plugin.json: \"fps\" is not a frame rate";
        p.fps = j["fps"].get<double>();
    }
    if (j.contains("files")) {
        if (!j["files"].is_array())
            return "plugin.json: \"files\" is not a list";
        for (const json &f : j["files"]) {
            file_in(p.dir, f.is_string() ? f.get<std::string>() : "", error);
            if (!error.empty())
                return error;
        }
    }
    p.options = j.value("options", json::array());
    error = check_options(p.options);
    if (error.empty() && p.device_option() && p.source.empty())
        error = "plugin.json: an option of the kind \"device\" needs a \"source\"";
    if (!error.empty())
        p.options = json::array();
    return error;
}

}

const json *PluginPackage::option(const std::string &option_id) const {
    for (const json &o : options)
        if (o["id"] == option_id)
            return &o;
    return nullptr;
}

const json *PluginPackage::device_option() const {
    for (const json &o : options)
        if (o.value("kind", "") == "device")
            return &o;
    return nullptr;
}

std::vector<PluginPackage> find_plugin_packages(const std::vector<fs::path> &dirs) {
    std::vector<PluginPackage> out;
    for (size_t i = 0; i < dirs.size(); i++) {
        std::error_code ec;
        for (fs::directory_iterator it(dirs[i], ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code file_ec;
            if (!fs::exists(it->path() / "plugin.json", file_ec))
                continue;   // Libraries without a folder are only for config.json.
            PluginPackage p;
            p.id = p.name = p.short_name = it->path().filename().string();
            p.dir = it->path();
            p.removable = i == 0;
            if (find_package(out, p.id))
                continue;
            try {
                p.error = read_manifest(p);
            } catch (const json::exception &e) {   // One bad plugin must not stop the runtime.
                p.options = json::array();
                p.error = std::string("plugin.json: ") + e.what();
            }
            out.push_back(std::move(p));
        }
    }
    std::sort(out.begin(), out.end(), [](const PluginPackage &a, const PluginPackage &b) {
        return a.name != b.name ? a.name < b.name : a.id < b.id;
    });
    return out;
}

std::vector<PluginPackage> find_plugin_packages() {
    return find_plugin_packages({PluginLibrary::user_dir(), PluginLibrary::driver_dir()});
}

const PluginPackage *find_package(const std::vector<PluginPackage> &packages, const std::string &id) {
    for (const PluginPackage &p : packages)
        if (p.id == id)
            return &p;
    return nullptr;
}

std::string option_error(const json &opt, const json &value) {
    const std::string kind = opt.value("kind", "choice"), validate = opt.value("validate", "");
    if (kind == "choice") {
        for (const json &v : opt.value("values", json::array()))
            if (v == value)
                return "";
        return "not one of the choices";
    }
    if (opt.value("numeric", false) && !value.is_number_integer())
        return "not a number";
    if (!opt.value("numeric", false) && !value.is_string())
        return "not text";
    if (kind == "device" && value.get_ref<const std::string &>().size() > kMaxText)
        return "too long";
    if (validate == "port" && !value.is_number_integer())
        return "not a number";
    if (validate == "ipv4" && !value.is_string())
        return "not text";
    if (validate == "port" && (value.get<int64_t>() < 1 || value.get<int64_t>() > 65535))
        return "not a port from 1 to 65535";
    if (validate == "ipv4" && !valid_pc_address(value.get<std::string>()))
        return "not an IPv4 address";
    return "";
}

json package_config(const PluginPackage &p, const json &saved) {
    json out = json::object();
    for (const json &o : p.options) {
        const std::string id = o["id"].get<std::string>();
        const bool use = saved.is_object() && saved.contains(id) && option_error(o, saved[id]).empty();
        out[id] = use ? saved[id] : o["default"];
    }
    return out;
}

void apply_mouth_package(json &cfg, const PluginPackage &p) {
    const json config = package_config(p, section(section(cfg, "plugins"), p.id.c_str()));
    if (!p.source.empty()) {
        json &s = cfg["sources"]["face"];
        s["type"] = "plugin";
        s["library"] = p.source;
        s["config"] = config;
        if (p.fps > 0)   // "fps" is the rate that a recording of the camera has.
            s["fps"] = s["process_fps"] = p.fps;
    }
    if (!p.model.empty()) {
        json &m = cfg["pipelines"]["face"];
        m["type"] = "plugin";
        m["from"] = "face";
        m["library"] = p.model;
        m["config"] = config;
    }
}

bool add_output_package(json &cfg, PluginPackage &p) {
    const json &sinks = section(cfg, "sinks");
    for (const auto &[name, sink] : sinks.items())
        if (sink.is_object() && sink.contains("type") && (name == p.id || sink.value("output", "") == p.id)) {
            p.error = "Rename its folder: Babble already has an output with this name";
            return false;
        }
    json options = p.options;
    for (json &o : options)
        o["key"] = "config/" + o["id"].get<std::string>();
    const json config = package_config(p, section(section(sinks, p.id.c_str()), "config"));
    cfg["sinks"][p.id] = {{"type", "plugin"},
                          {"library", p.library},
                          {"output", p.id},
                          {"config", config},
                          {"module", {{"label", p.name}, {"hint", p.description}, {"options", options}}}};
    if (!section(cfg, "outputs").contains(p.id))
        cfg["outputs"][p.id] = false;
    return true;
}

}
