#pragma once

#include "core/config.h"

#include <filesystem>
#include <string>
#include <vector>

namespace babble {

// A plugin that is a folder with a plugin.json file, which the Babble tab shows on the Plugins page.
// To read the folder does not load any code of the plugin.
struct PluginPackage {
    enum class Kind { Mouth, Output };

    std::string id;                  // The name of the folder.
    std::filesystem::path dir;
    bool removable = false;          // True for the folder of the user, and false for the driver folder.
    std::string name, short_name, version, description;
    Kind kind = Kind::Mouth;
    std::string source, model;       // The libraries of a mouth plugin as full paths. One of them can be empty.
    std::string library;             // The library of an output plugin as a full path.
    double fps = 0;                  // The camera rate of a mouth plugin, or 0 if the file does not give it.
    json options = json::array();    // The settings, as the "options" of an output module but with an "id" for each.
    std::string error;               // The reason why the user cannot turn it on, or "".

    bool usable() const { return error.empty(); }
    // Returns the option with this id, or null.
    const json *option(const std::string &option_id) const;
    // Returns the option of the kind "device", or null.
    const json *device_option() const;
};

// Finds the plugin folders in each directory, sorted by name. If an id is in more than one, the first directory wins.
// A folder with a bad plugin.json is in the result with its error.
std::vector<PluginPackage> find_plugin_packages(const std::vector<std::filesystem::path> &dirs);
// The same for the plugin folder of the user and the one of the driver.
std::vector<PluginPackage> find_plugin_packages();

const PluginPackage *find_package(const std::vector<PluginPackage> &packages, const std::string &id);

// Returns why a value does not suit an option of a plugin or an output module, or "" if it does.
std::string option_error(const json &option, const json &value);

// Returns the settings of a plugin: the values in saved that are valid, and the defaults for the others.
json package_config(const PluginPackage &p, const json &saved);

// Replaces the "face" source and pipeline with the libraries of a mouth plugin. The settings of the user are in
// "plugins.<id>".
void apply_mouth_package(json &cfg, const PluginPackage &p);

// Adds an output plugin as a sink that is off by default, with the settings of the user from "sinks.<id>.config".
// Returns false and sets the error of the package if an output already has this id.
bool add_output_package(json &cfg, PluginPackage &p);

}
