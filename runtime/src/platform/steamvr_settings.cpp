#include "platform/steamvr_settings.h"

#include "core/clock.h"
#include "core/config.h"
#include "core/log.h"
#include "platform/steamvr_client.h"

#include <openvr.h>

#include <cmath>
#include <fstream>

namespace {
const babble::log::Logger LOG("settings");
}

namespace babble {

using json = nlohmann::json;

namespace {

using Type = SteamVrSettingsBridge::Entry::Type;

std::optional<Type> type_of(const json &v) {
    if (v.is_boolean())
        return Type::Bool;
    if (v.is_number())
        return Type::Int;
    if (v.is_string())
        return Type::String;
    return std::nullopt;
}

// Returns the value as SteamVR stores it for this entry, or nullopt if the type does not match.
std::optional<json> normalize(Type t, const json &v) {
    if (type_of(v) != t)
        return std::nullopt;
    return t == Type::Int ? json(int32_t(std::lround(v.get<double>()))) : v;
}

}

std::vector<SteamVrSettingsBridge::Entry> SteamVrSettingsBridge::entries_from_config(const json &cfg) {
    std::vector<Entry> out;
    const json sc = cfg.value("steamvr_settings", json::object());
    for (const json &v : sc.value("values", json::array())) {
        Entry e;
        json::json_pointer ptr;
        try {
            e = {v.value("key", ""), v.value("id", "")};
            ptr = json::json_pointer(e.id);
        } catch (const json::exception &) {
            LOG.warn("steamvr settings: ignoring the bad entry %s", v.dump().c_str());
            continue;
        }
        const auto type = cfg.contains(ptr) ? type_of(cfg[ptr]) : std::nullopt;
        if (e.key.empty() || !type) {
            LOG.warn("steamvr settings: ignoring '%s' (%s is not a bool, number or string setting)", e.key.c_str(),
                     e.id.c_str());
            continue;
        }
        e.type = *type;
        out.push_back(std::move(e));
    }
    return out;
}

SteamVrSettingsBridge::SteamVrSettingsBridge(SteamVrClient &vr, std::string section, std::vector<Entry> entries,
                                             std::filesystem::path state_file)
    : vr_(vr), section_(std::move(section)), entries_(std::move(entries)), known_(std::move(state_file)) {}

KnownValues::KnownValues(std::filesystem::path state_file) : state_file_(std::move(state_file)) {
    std::ifstream in(state_file_);
    const json saved = json::parse(in, nullptr, false);
    if (saved.is_object())
        values_ = saved_ = saved.get<std::map<std::string, json>>();
}

void KnownValues::set(const std::string &id, const json &value, uint64_t now_ns) {
    if (const auto it = values_.find(id); it != values_.end() && it->second == value)
        return;
    values_[id] = value;
    save_at_ns_ = now_ns + kSaveDelayNs;
}

void KnownValues::tick(uint64_t now_ns) {
    if (!save_at_ns_ || now_ns < save_at_ns_)
        return;
    save_at_ns_ = 0;
    std::string err;
    if (replace_file(state_file_, json(values_).dump(2) + "\n", &err))
        saved_ = values_;
    else
        LOG.warn("steamvr settings: %s", err.c_str());
}

void KnownValues::disconnected() {
    values_ = saved_;
    save_at_ns_ = 0;
}

bool SteamVrSettingsBridge::changed_in_steamvr(const Entry &e, const std::map<std::string, json> &known,
                                               const std::optional<json> &now) {
    const auto it = known.find(e.id);
    return now && it != known.end() && type_of(it->second) == e.type && it->second != *now;
}


std::optional<json> SteamVrSettingsBridge::read(const Entry &e) {
    std::optional<json> out;
    vr_.with_vr([&] {
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        const char *sec = section_.c_str(), *key = e.key.c_str();
        switch (e.type) {
        case Type::Bool: {
            bool b = vr::VRSettings()->GetBool(sec, key, &err);
            if (err == vr::VRSettingsError_None)
                out = b;
            break;
        }
        case Type::Int: {
            int32_t i = vr::VRSettings()->GetInt32(sec, key, &err);
            if (err == vr::VRSettingsError_None)
                out = i;
            break;
        }
        case Type::String: {
            char buf[256] = {};
            vr::VRSettings()->GetString(sec, key, buf, sizeof(buf), &err);
            if (err == vr::VRSettingsError_None)
                out = std::string(buf);
            break;
        }
        }
    });
    return out;
}

bool SteamVrSettingsBridge::write(const Entry &e, const json &value) {
    vr::EVRSettingsError err = vr::VRSettingsError_None;
    const bool connected = vr_.with_vr([&] {
        const char *sec = section_.c_str(), *key = e.key.c_str();
        switch (e.type) {
        case Type::Bool: vr::VRSettings()->SetBool(sec, key, value.get<bool>(), &err); break;
        case Type::Int: vr::VRSettings()->SetInt32(sec, key, value.get<int32_t>(), &err); break;
        case Type::String: vr::VRSettings()->SetString(sec, key, value.get<std::string>().c_str(), &err); break;
        }
    });
    if (connected && err != vr::VRSettingsError_None)
        LOG.warn("steamvr settings: writing %s/%s failed (%d)", section_.c_str(), e.key.c_str(), int(err));
    return connected && err == vr::VRSettingsError_None;
}

std::vector<std::pair<std::string, json>> SteamVrSettingsBridge::poll(const json &cfg, uint64_t now_ns) {
    std::vector<std::pair<std::string, json>> changes;
    if (!vr_.connected()) {
        if (connection_)
            known_.disconnected();
        connection_ = 0;
        return changes;
    }
    known_.tick(now_ns);
    if (connection_ != vr_.connection()) {
        // On a new connection, keep each value that the user changed in SteamVR, and write the others to SteamVR.
        for (const Entry &e : entries_) {
            if (const auto now = read(e); changed_in_steamvr(e, known_.values(), now)) {
                known_.set(e.id, *now, now_ns);
                changes.emplace_back(e.id, *now);
                continue;
            }
            auto v = normalize(e.type, cfg[json::json_pointer(e.id)]);
            if (v && write(e, *v))
                known_.set(e.id, *v, now_ns);
        }
        connection_ = vr_.connection();
        next_poll_ns_ = now_ns + 500000000ull;
        LOG.info("steamvr settings: \"%s\" section in sync (%zu values)", section_.c_str(),
                 known_.values().size());
        return changes;
    }
    if (now_ns < next_poll_ns_)
        return changes;
    next_poll_ns_ = now_ns + 500000000ull;
    for (const Entry &e : entries_) {
        auto v = read(e);
        if (!v)
            continue;
        auto it = known_.values().find(e.id);
        if (it != known_.values().end() && it->second == *v)
            continue;
        known_.set(e.id, *v, now_ns);
        changes.emplace_back(e.id, *v);
    }
    return changes;
}

void SteamVrSettingsBridge::push(const std::string &id, const json &value) {
    for (const Entry &e : entries_) {
        if (e.id != id)
            continue;
        auto v = normalize(e.type, value);
        const auto it = known_.values().find(id);
        if (!v || (it != known_.values().end() && it->second == *v))
            continue;
        if (write(e, *v))
            known_.set(id, *v, mono_ns());
    }
}

}
