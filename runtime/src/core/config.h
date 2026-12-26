#pragma once

#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace babble {

using json = nlohmann::json;

struct ConfigLoad {
    json config;                           // The defaults with the user file and the settings file merged over them.
    std::filesystem::path user_file;       // The path where the loader looked for the user file.
    bool user_loaded = false;
    std::string error;                     // This is not empty if the user file exists but the loader rejected it.
    std::filesystem::path settings_file;   // The path where the loader looked for the settings file.
    bool settings_loaded = false;
    std::string settings_error;
    // The keys that had a type different from the defaults, which the loader reset to the default value.
    std::vector<std::string> type_fixes;
    // The keys that had the default value of an old version, which the loader reset to the default value of now.
    std::vector<std::string> old_defaults;
    // The leaf keys that settings.json sets over config.json.
    std::vector<std::string> settings_overrides;
    // The old single "output" choice that the loader changed into the "outputs" switches, or "" if none.
    std::string legacy_output;
};

// Merges config.json and then settings.json over the defaults with RFC 7386, and reports and ignores a broken file.
ConfigLoad load_config(const std::optional<std::filesystem::path> &user_file_override,
                       const std::optional<std::filesystem::path> &settings_file_override = std::nullopt);

// Returns $XDG_CONFIG_HOME/babble-frame-runtime/settings.json.
std::filesystem::path default_settings_file();

// Writes a file completely and to the disk before it replaces the old one, and keeps the old file on an error.
bool replace_file(const std::filesystem::path &file, const std::string &text, std::string *error);

// Sets one value in the settings file and replaces the file atomically.
bool save_setting(const std::filesystem::path &settings_file, const json::json_pointer &where, const json &value,
                  std::string *error);

// The merge that load_config uses, which is public for the tests.
json merge_config(json defaults, const json &user);

// Changes the old single "output" choice of the newest layer that has one into the "outputs" switches, where a switch
// that any layer sets stays as it is. The layers are oldest first. It removes "output" from config and returns the old
// choice, or "" if no layer has one.
std::string migrate_output_choice(json &config, const std::vector<const json *> &layers);
// Moves a saved "pipelines.face.mirror" (the old global Mirror Image switch) to "sources.face.tracker_flip_h", the
// default horizontal flip of the Babble tracker, unless a layer already sets that. Returns true if it moved a value.
bool migrate_face_mirror(json &config, const std::vector<const json *> &layers);

// Resets the eye crops and the pupil crop if they have the exact default of a version before 1.4, which does not fit the
// eye image and models of now, and returns the keys that it reset.
std::vector<std::string> reset_old_defaults(json &config, const json &defaults);

// Resets each key of cfg that has a JSON kind different from defaults, and returns the keys that it reset.
std::vector<std::string> fix_types(json &cfg, const json &defaults);

// Returns the JSON pointer of each value that is different, new or missing in "to".
std::vector<std::string> changed_settings(const json &from, const json &to, const std::string &path = "");

// Returns a config section, or an empty object if the section is missing, and never inserts like operator[].
const json &section(const json &cfg, const char *key);

// Returns the defaults for a start after repeated crashes, and keeps from cfg only which tracking and outputs are on, the
// PC address and the USB camera choice.
json safe_config(const json &cfg);

// Returns the modules in a config section such as "sinks", and logs and leaves out each entry that is not a module.
json modules(const json &cfg, const char *key);

// Parses JSON that can contain comments, and returns nullopt on an error.
std::optional<json> parse_json(const std::string &text, std::string *error);

}
