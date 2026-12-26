#include "core/plugin_library.h"

#include "core/log.h"
#include "core/paths.h"

#include <babble/plugin_common.h>

#include <map>
#include <mutex>
#include <system_error>

#include <dlfcn.h>

namespace {
const babble::log::Logger LOG("plugin");
}

namespace babble {

namespace fs = std::filesystem;

PluginLibrary::~PluginLibrary() {
    if (handle_)
        dlclose(handle_);
}

fs::path PluginLibrary::user_dir() { return paths::data_dir() / "plugins"; }

fs::path PluginLibrary::driver_dir() { return paths::exe_path().parent_path() / "plugins"; }

fs::path PluginLibrary::resolve(const std::string &library) {
    if (library.find('/') != std::string::npos || library.ends_with(".so"))
        return paths::expand_home(library);
    const std::string file = "lib" + library + ".so";
    std::error_code ec;
    const fs::path user = user_dir() / file;
    return fs::exists(user, ec) ? user : driver_dir() / file;
}

void *PluginLibrary::open(const std::string &library, const char *entry, std::string *error) {
    if (library.empty()) {
        *error = "a plugin needs a \"library\"";
        return nullptr;
    }
    path_ = resolve(library);
    handle_ = dlopen(path_.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle_) {
        const char *why = dlerror();
        *error = "cannot load " + path_.string() + ": " + (why ? why : "unknown error");
        return nullptr;
    }
    void *fn = dlsym(handle_, entry);
    if (!fn)
        *error = path_.string() + " has no " + entry + ", so it is not this kind of plugin";
    return fn;
}

void log_plugin_line(const std::string &name, int level, const char *message) {
    const char *m = message ? message : "";
    switch (level) {
    case BABBLE_LOG_DEBUG: LOG.debug("%s: %s", name.c_str(), m); break;
    case BABBLE_LOG_WARN: LOG.warn("%s: %s", name.c_str(), m); break;
    case BABBLE_LOG_ERROR: LOG.error("%s: %s", name.c_str(), m); break;
    default: LOG.info("%s: %s", name.c_str(), m); break;
    }
}

namespace {
std::mutex error_mutex;
std::map<std::string, std::string> errors;
}

void set_plugin_error(const std::string &kind, const std::string &name, const std::string &text) {
    std::lock_guard<std::mutex> lock(error_mutex);
    if (text.empty())
        errors.erase(kind + "." + name);
    else
        errors[kind + "." + name] = text;
}

std::string plugin_error(const std::string &kind, const std::string &name) {
    std::lock_guard<std::mutex> lock(error_mutex);
    const auto it = errors.find(kind + "." + name);
    return it == errors.end() ? "" : it->second;
}

std::string make_plugin_state_dir(const std::string &kind, const std::string &name) {
    const fs::path dir = paths::state_dir() / "plugins" / (kind + "." + name);
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir.string();
}

}
