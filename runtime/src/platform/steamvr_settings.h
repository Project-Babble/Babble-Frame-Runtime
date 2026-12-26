#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace babble {

class SteamVrClient;

// Keeps the last value of each setting in SteamVR, and writes them to a state file for the next start.
class KnownValues {
public:
    // SteamVR can lose a new value if it ends before it saves its own file, so write a value only after this time.
    static constexpr uint64_t kSaveDelayNs = 30000000000ull;

    explicit KnownValues(std::filesystem::path state_file);
    const std::map<std::string, nlohmann::json> &values() const { return values_; }
    void set(const std::string &id, const nlohmann::json &value, uint64_t now_ns);
    void tick(uint64_t now_ns);   // Writes the file when it is time.
    void disconnected();          // Goes back to the values in the file, because SteamVR can also start with older ones.

private:
    std::filesystem::path state_file_;
    std::map<std::string, nlohmann::json> values_, saved_;
    uint64_t save_at_ns_ = 0;   // The time of the next write, or 0.
};

// Copies runtime settings to the driver section of SteamVR Settings, and polls that section for user changes.
class SteamVrSettingsBridge {
public:
    struct Entry {
        std::string key;   // The name in the SteamVR section.
        std::string id;    // A JSON pointer into the runtime config.
        enum class Type { Bool, Int, String } type = Type::Int;   // The type follows the type of the config value.
    };

    // Returns the entries whose id exists in cfg with a usable type, and logs and skips the others.
    static std::vector<Entry> entries_from_config(const nlohmann::json &cfg);

    // The state file keeps the last values in SteamVR, so that a change without a running runtime is not lost.
    SteamVrSettingsBridge(SteamVrClient &vr, std::string section, std::vector<Entry> entries,
                          std::filesystem::path state_file);

    // Returns true if SteamVR has a value that is different from the last one that the runtime saw there.
    static bool changed_in_steamvr(const Entry &e, const std::map<std::string, nlohmann::json> &known,
                                   const std::optional<nlohmann::json> &now);

    // Returns the settings that changed in SteamVR since the last call, and only the main thread can call it.
    std::vector<std::pair<std::string, nlohmann::json>> poll(const nlohmann::json &cfg, uint64_t now_ns);
    // Copies a setting that the runtime changed to SteamVR.
    void push(const std::string &id, const nlohmann::json &value);

    bool empty() const { return entries_.empty(); }

private:
    std::optional<nlohmann::json> read(const Entry &e);
    bool write(const Entry &e, const nlohmann::json &value);

    SteamVrClient &vr_;
    std::string section_;
    std::vector<Entry> entries_;
    uint64_t connection_ = 0;
    uint64_t next_poll_ns_ = 0;
    KnownValues known_;
};

}
