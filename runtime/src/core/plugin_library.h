#pragma once

#include <filesystem>
#include <string>

namespace babble {

// A shared library with a plugin, which stays loaded for the life of this object.
class PluginLibrary {
public:
    PluginLibrary() = default;
    ~PluginLibrary();
    PluginLibrary(const PluginLibrary &) = delete;
    PluginLibrary &operator=(const PluginLibrary &) = delete;

    // The plugin folder of the user, which an update of the driver does not touch.
    static std::filesystem::path user_dir();
    // The plugin folder in the driver, for the plugins that are packaged with it.
    static std::filesystem::path driver_dir();
    // Finds lib<name>.so for a bare name, first in user_dir() and then in driver_dir(). A value with a '/' or with
    // ".so" at the end is a path, where "~/" is the home folder.
    static std::filesystem::path resolve(const std::string &library);

    // Loads the library and returns the address of its entry function, or returns null and sets error.
    void *open(const std::string &library, const char *entry, std::string *error);
    const std::filesystem::path &path() const { return path_; }

private:
    void *handle_ = nullptr;
    std::filesystem::path path_;
};

// Writes a log line of a plugin with the name of its config entry.
void log_plugin_line(const std::string &name, int level, const char *message);

// Keeps the reason why the plugin of a config entry did not start, or clears it with "". The kind is "source",
// "pipeline" or "sink". The Plugins page shows it.
void set_plugin_error(const std::string &kind, const std::string &name, const std::string &text);
std::string plugin_error(const std::string &kind, const std::string &name);

// Makes the state folder of a plugin and returns its path. The kind keeps modules with the same config key apart.
std::string make_plugin_state_dir(const std::string &kind, const std::string &name);

}
