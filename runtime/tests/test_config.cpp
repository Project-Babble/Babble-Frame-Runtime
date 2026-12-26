#include <doctest/doctest.h>

#include "core/config.h"
#include "defaults_json.h"
#include "platform/diagnostics.h"
#include "platform/steamvr_settings.h"

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

#include <sys/resource.h>
#include <unistd.h>

using namespace babble;

TEST_CASE("built-in defaults parse and carry the key settings") {
    std::string err;
    auto d = parse_json(kDefaultsJson, &err);
    REQUIRE_MESSAGE(d.has_value(), err);
    CHECK((*d)["sources"]["eye"]["ctrl_base_candidates"].size() == 2);
    CHECK((*d)["sources"]["eye"]["rate_divisor"] == 1);
    // Every profile has dataset recording, with the recorder and the settings of the capture app.
    CHECK((*d)["sinks"]["record"]["type"] == "record");
    CHECK((*d)["sinks"]["record"]["encoder"][0] == "ffmpeg");
    CHECK((*d)["capture"]["app"]["repo"] == "Project-Babble/Babble-Guided-Dataset-Capture");
    CHECK((*d)["capture"]["upload"]["bucket"] == "babbledata");
    // The app does not offer an upload without these shipped keys, which are write-only in Baballonia.
    for (const char *k : {"endpoint", "access_key", "secret_key", "public_key"})
        CHECK_MESSAGE(!(*d)["capture"]["upload"].value(k, std::string()).empty(), k);
    CHECK((*d)["capture"]["upload"]["public_key"].get<std::string>().rfind("-----BEGIN PUBLIC KEY-----", 0) == 0);
    // The eye source has no dsp_service subscriptions (see DspClient::connect).
    CHECK((*d)["sources"]["eye"]["dsp_request"] == 0);
    CHECK_FALSE((*d)["sources"]["eye"].contains("process_fps"));   // The eye rate is a share of the camera rate.
    CHECK_FALSE((*d)["sources"]["eye"].contains("request_fps"));
    CHECK((*d)["sources"]["eye"]["type"] == "frame_dsp_eye");
    CHECK((*d)["sources"]["face"]["type"] == "babble_usb");
#if BABBLE_FRUNK_MOUTH
    CHECK((*d)["sources"]["mouth"]["process_fps"] == 120);
    CHECK((*d)["sources"]["mouth"]["nodes"]["left"] == "/dev/video9");
    CHECK((*d)["sources"]["mouth"]["type"] == "frame_ov6211_stereo");
#else
    // The release profile (cmake/babble_profile.cmake) has no Frame mouth cameras and nothing that needs them.
    for (const char *key : {"mouth_source", "arbiter"})
        CHECK_FALSE_MESSAGE(d->contains(key), key);
    CHECK_FALSE((*d)["sources"].contains("mouth"));
    CHECK_FALSE((*d)["pipelines"].contains("mouth"));
    CHECK_FALSE((*d)["threads"].contains("capL"));
    CHECK_FALSE((*d)["threads"].contains("capR"));
#endif
#if !BABBLE_DEV_FEATURES
    CHECK_FALSE(d->contains("visualizer"));
    CHECK((*d)["sinks"]["vrcft"]["enabled"] == false);
#endif
    // Every profile ships all the output modules, and only VRCFaceTracking is on by default.
    CHECK_FALSE(d->contains("output"));
    CHECK((*d)["outputs"] == json{{"vrcft", true}, {"vrc_native", false}, {"babble_osc", false}});
    CHECK((*d)["pc_address"] == "");
    std::set<std::string> roles;
    for (auto &[name, sc] : (*d)["sinks"].items()) {
        if (!sc.contains("output"))
            continue;
        roles.insert(sc["output"].get<std::string>());
        // Each module names itself, and each of its settings is a key of the module with a value of the right kind.
        REQUIRE_MESSAGE(sc.contains("module"), name);
        CHECK_MESSAGE(!sc["module"].value("label", "").empty(), name);
        for (const auto &o : sc["module"].value("options", json::array())) {
            const std::string key = o.value("key", "");
            CAPTURE(name);
            CAPTURE(key);
            REQUIRE(sc.contains(key));
            if (o.value("kind", "") == "choice") {
                bool found = false;
                for (const auto &v : o["values"])
                    found |= v == sc[key];
                CHECK(found);
                CHECK(o["labels"].size() == o["values"].size());
            } else {
                CHECK(o.value("kind", "") == "text");
                CHECK((o.value("numeric", false) ? sc[key].is_number_integer() : sc[key].is_string()));
            }
        }
    }
    CHECK(roles == std::set<std::string>{"vrcft", "vrc_native", "babble_osc"});
    // Every user setting must point at a key in the defaults, because the loader drops a bad profile
    // trim with only a warning.
    for (const auto &row : (*d)["dashboard"]["settings"])
        CHECK_MESSAGE(d->contains(json::json_pointer(row.value("id", ""))), row.value("id", ""));
    for (const auto &row : (*d)["steamvr_settings"]["values"])
        CHECK_MESSAGE(d->contains(json::json_pointer(row.value("id", ""))), row.value("id", ""));
    // Every pipeline input must name a configured source.
    for (auto &[name, pc] : (*d)["pipelines"].items())
        if (pc.contains("from"))   // The gaze pipeline reads SteamVR and not a camera source.
            CHECK_MESSAGE((*d)["sources"].contains(pc.value("from", "")), name);
}

TEST_CASE("user config merges over defaults") {
    json defaults = json::parse(R"({"mouth": {"process_fps": 120, "nodes": {"left": "a", "right": "b"}},
                                   "threads": {"capL": {"cpus": [0], "nice": -5}}})");
    json user = json::parse(R"({"mouth": {"process_fps": 60}, "threads": {"capL": {"cpus": [3]}}})");
    json m = merge_config(defaults, user);
    CHECK(m["mouth"]["process_fps"] == 60);
    CHECK(m["mouth"]["nodes"]["left"] == "a");          // Keys that the merge does not touch stay.
    CHECK(m["threads"]["capL"]["cpus"] == json::array({3}));   // Arrays replace the old value.
    CHECK(m["threads"]["capL"]["nice"] == -5);
}

TEST_CASE("comments are allowed and broken JSON is reported") {
    std::string err;
    CHECK(parse_json("{ // tracking rate\n \"a\": 1 }", &err).has_value());
    CHECK_FALSE(parse_json("{ \"a\": }", &err).has_value());
    CHECK_FALSE(err.empty());
}

TEST_CASE("settings.json layers over config.json and save_setting keeps other values") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("babble_cfg_test_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path user = dir / "config.json", settings = dir / "settings.json";
    std::ofstream(user) << R"({ // hand-edited
        "sources": {"mouth": {"process_fps": 90}, "eye": {"process_fps": 60}}})";

    std::string err;
    REQUIRE(save_setting(settings, json::json_pointer("/sources/mouth/process_fps"), 30, &err));
    REQUIRE(save_setting(settings, json::json_pointer("/sources/eye/process_fps"), 45, &err));
    REQUIRE(save_setting(settings, json::json_pointer("/sources/mouth/process_fps"), 60, &err));

    ConfigLoad cl = load_config(user, settings);
    CHECK(cl.user_loaded);
    CHECK(cl.settings_loaded);
    CHECK(cl.config["sources"]["mouth"]["process_fps"] == 60);   // Settings win over config.json.
    CHECK(cl.config["sources"]["eye"]["process_fps"] == 45);
    CHECK(cl.config["sources"]["eye"]["type"] == "frame_dsp_eye");   // Defaults stay.
    // The loader never writes config.json.
    std::ifstream in(user);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    CHECK(text.find("hand-edited") != std::string::npos);
    fs::remove_all(dir);
}

TEST_CASE("a setting that cannot be written reports an error and keeps the old file") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("babble_cfg_full_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path settings = dir / "settings.json";
    std::string err;
    REQUIRE(save_setting(settings, json::json_pointer("/pc_address"), "10.0.0.2", &err));
    // A file size limit makes the write fail as on a full disk.
    rlimit old{};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &old) == 0);
    const rlimit none{0, old.rlim_max};
    const auto old_handler = signal(SIGXFSZ, SIG_IGN);
    REQUIRE(setrlimit(RLIMIT_FSIZE, &none) == 0);
    const bool saved = save_setting(settings, json::json_pointer("/pc_address"), "10.0.0.3", &err);
    setrlimit(RLIMIT_FSIZE, &old);
    signal(SIGXFSZ, old_handler);
    CHECK_FALSE(saved);
    CHECK(err.find("settings.json.tmp") != std::string::npos);
    CHECK_FALSE(fs::exists(dir / "settings.json.tmp"));
    ConfigLoad cl = load_config(dir / "none.json", settings);
    CHECK(cl.settings_loaded);
    CHECK(cl.config["pc_address"] == "10.0.0.2");
    fs::remove_all(dir);
}

TEST_CASE("the SteamVR Settings section maps to live runtime settings") {
    std::string err;
    auto d = parse_json(kDefaultsJson, &err);
    REQUIRE(d);
    CHECK((*d)["steamvr_settings"]["section"] == "driver_babble");
    using Type = SteamVrSettingsBridge::Entry::Type;
    std::map<std::string, std::pair<std::string, Type>> want = {
        {"eyeTracking", {"/sources/eye/tracking", Type::Bool}},
        {"eyeRateDivisor", {"/sources/eye/rate_divisor", Type::Int}},
        {"debugOverlay", {"/dashboard/enabled", Type::Bool}},
    };
#if BABBLE_FRUNK_MOUTH
    // Mouth Tracking controls the mouth routing, and the user also selects the source and its rate.
    want["mouthTracking"] = {"/sources/mouth/tracking", Type::Bool};
    want["mouthSource"] = {"/mouth_source", Type::String};
    want["mouthRate"] = {"/sources/mouth/process_fps", Type::Int};
#else
    // In the release profile, Mouth Tracking switches the USB tracker and there is no source or rate choice.
    want["mouthTracking"] = {"/sources/face/tracking", Type::Bool};
#endif
    auto entries = SteamVrSettingsBridge::entries_from_config(*d);
    REQUIRE(entries.size() == want.size());
    for (const auto &e : entries) {
        CAPTURE(e.key);
        REQUIRE(want.count(e.key));
        CHECK(e.id == want[e.key].first);
        CHECK(e.type == want[e.key].second);
    }
    // The advanced options default to model openness and independent gaze.
    CHECK((*d)["pipelines"]["eye"]["openness_source"] == "model");
    CHECK((*d)["pipelines"]["gaze"]["gaze_source"] == "independent");
    CHECK((*d)["pipelines"]["gaze"]["smoothing"] == 0);   // Gaze smoothing is off unless the user turns it on.
    CHECK((*d)["pipelines"]["eye"]["combine_widen"] == true);   // Both eyes send the mean Widen and dilation.
    CHECK((*d)["pipelines"]["eye"]["combine_dilation"] == true);
    CHECK((*d)["pipelines"]["eye"]["combine_squint"] == true);
    CHECK((*d)["sources"]["face"]["tracker_flip_h"] == true);   // The Babble tracker image is flipped by default.
    CHECK((*d)["pipelines"]["face"]["calibration"]["mode"] == "raw");
    CHECK_FALSE((*d)["pipelines"]["face"].contains("mirror"));
    CHECK((*d)["dashboard"]["enabled"] == true);    // The Babble tab is on after a new install.
#if BABBLE_FRUNK_MOUTH
    CHECK((*d)["mouth_source"] == "frunk");         // The default is the Frame cameras unless the user selects USB.
#endif

    // The loader drops an id that is not a bool, number or string setting and does not mirror it.
    json cfg = *d;
    cfg["steamvr_settings"]["values"].push_back({{"key", "bogus"}, {"id", "/sources/eye/ctrl_base_candidates"}});
    cfg["steamvr_settings"]["values"].push_back(5);
    cfg["steamvr_settings"]["values"].push_back({{"key", 5}, {"id", "/pc_address"}});
    CHECK(SteamVrSettingsBridge::entries_from_config(cfg).size() == want.size());
}

TEST_CASE("a value that changed in SteamVR while the runtime was off is found") {
    using Bridge = SteamVrSettingsBridge;
    const Bridge::Entry e{"eyeTracking", "/sources/eye/tracking", Bridge::Entry::Type::Bool};
    const std::map<std::string, json> known = {{e.id, true}};
    CHECK(Bridge::changed_in_steamvr(e, known, json(false)));
    CHECK_FALSE(Bridge::changed_in_steamvr(e, known, json(true)));
    CHECK_FALSE(Bridge::changed_in_steamvr(e, {}, json(false)));          // The first run has no last value.
    CHECK_FALSE(Bridge::changed_in_steamvr(e, known, std::nullopt));      // SteamVR has no value.
    CHECK_FALSE(Bridge::changed_in_steamvr(e, {{e.id, 1}}, json(false)));   // The setting had another type before.
}

TEST_CASE("a value that SteamVR lost before it saved it is not a change by the user") {
    const auto dir = std::filesystem::temp_directory_path() / ("babble_known_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const auto file = dir / "steamvr_settings.json";
    std::ofstream(file) << R"({"/a": 1})";
    using Bridge = SteamVrSettingsBridge;
    const Bridge::Entry e{"a", "/a", Bridge::Entry::Type::Int};
    KnownValues k(file);
    k.set("/a", 2, 1000);
    k.tick(1000 + KnownValues::kSaveDelayNs - 1);
    CHECK(k.values().at("/a") == 2);
    // SteamVR ends now and starts again with the old value.
    CHECK_FALSE(Bridge::changed_in_steamvr(e, KnownValues(file).values(), json(1)));
    KnownValues same = k;
    same.disconnected();
    CHECK(same.values().at("/a") == 1);
    // After the delay, the old value is a choice of the user.
    k.tick(1000 + KnownValues::kSaveDelayNs);
    CHECK(Bridge::changed_in_steamvr(e, KnownValues(file).values(), json(1)));
    k.disconnected();
    CHECK(k.values().at("/a") == 2);
    std::filesystem::remove_all(dir);
}

TEST_CASE("the old Mirror Image switch becomes the default flip of the Babble tracker") {
    const json old_settings = {{"pipelines", {{"face", {{"mirror", false}}}}}};
    json cfg = {{"pipelines", {{"face", {{"mirror", false}, {"rotate", 0}}}}}, {"sources", {{"face", {{"tracker_flip_h", true}}}}}};
    CHECK(migrate_face_mirror(cfg, {&old_settings}));
    CHECK(cfg["sources"]["face"]["tracker_flip_h"] == false);
    CHECK_FALSE(cfg["pipelines"]["face"].contains("mirror"));
    CHECK(cfg["pipelines"]["face"]["rotate"] == 0);

    // A layer that already sets the new key wins, and without the old key nothing changes.
    const json both = {{"pipelines", {{"face", {{"mirror", false}}}}}, {"sources", {{"face", {{"tracker_flip_h", true}}}}}};
    cfg["sources"]["face"]["tracker_flip_h"] = true;
    CHECK_FALSE(migrate_face_mirror(cfg, {&both}));
    CHECK(cfg["sources"]["face"]["tracker_flip_h"] == true);
    const json none = json::object();
    CHECK_FALSE(migrate_face_mirror(cfg, {&none}));
}

TEST_CASE("the old single output choice becomes the output switches") {
    const json defaults = {{"outputs", {{"vrcft", true}, {"vrc_native", false}, {"babble_osc", false}}}};
    json cfg = defaults;
    cfg["output"] = "vrc_native";
    const json old_settings = {{"output", "vrc_native"}};
    CHECK(migrate_output_choice(cfg, {&old_settings}) == "vrc_native");
    CHECK_FALSE(cfg.contains("output"));
    CHECK(cfg["outputs"] == json{{"vrcft", false}, {"vrc_native", true}, {"babble_osc", false}});

    // A switch that a layer sets stays, and the newest layer with a choice wins.
    cfg = defaults;
    cfg["outputs"]["babble_osc"] = true;
    const json user = {{"output", "vrcft"}};
    const json settings = {{"output", "vrc_native"}, {"outputs", {{"babble_osc", true}}}};
    CHECK(migrate_output_choice(cfg, {&user, &settings}) == "vrc_native");
    CHECK(cfg["outputs"] == json{{"vrcft", false}, {"vrc_native", true}, {"babble_osc", true}});

    // Without an old choice nothing changes.
    cfg = defaults;
    const json none = json::object();
    CHECK(migrate_output_choice(cfg, {&none}).empty());
    CHECK(cfg == defaults);
}

TEST_CASE("values of the wrong type are reset to the default and reported") {
    json defaults = {{"sources", {{"mouth", {{"tracking", true}, {"process_fps", 120}}}}},
                     {"pipelines", {{"gaze", {{"ipd", "auto"}}}, {"face", {{"one_euro", {{"beta", 3.0}}}}}}},
                     {"sinks", {{"debug", {{"dump_dir", nullptr}}}}}};
    json cfg = defaults;
    cfg["sources"]["mouth"]["tracking"] = "yes";           // A string for a boolean gets a reset.
    cfg["sources"]["mouth"]["process_fps"] = 60.5;         // An int and a float are both numbers, so the value stays.
    cfg["pipelines"]["gaze"]["ipd"] = 0.064;               // A flexible option stays.
    cfg["pipelines"]["face"]["one_euro"] = false;          // A flexible option stays.
    cfg["sinks"]["debug"]["dump_dir"] = "/tmp/x";          // A null default accepts all values.
    cfg["extra"] = 1;                                      // Keys that are not in the defaults stay.
    const auto fixed = fix_types(cfg, defaults);
    REQUIRE(fixed.size() == 1);
    CHECK(fixed[0] == "/sources/mouth/tracking: string, expected boolean");
    CHECK(cfg["sources"]["mouth"]["tracking"] == true);
    CHECK(cfg["sources"]["mouth"]["process_fps"] == 60.5);
    CHECK(cfg["pipelines"]["gaze"]["ipd"] == 0.064);
    CHECK(cfg["pipelines"]["face"]["one_euro"] == false);
    CHECK(cfg["sinks"]["debug"]["dump_dir"] == "/tmp/x");
    CHECK(cfg["extra"] == 1);
}

TEST_CASE("crop values copied from the defaults of an old version are reset, and other values stay") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("babble_cfg_old_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path user = dir / "config.json";
    std::ofstream(user) << R"({"sources": {"eye": {"crop": {"left": [16, 56, 400, 400], "right": [10, 20, 300, 300]}}},
                               "pipelines": {"eye": {"pupil_crop_px": 128}}})";
    ConfigLoad cl = load_config(user, dir / "none.json");
    REQUIRE(cl.user_loaded);
    CHECK(cl.config["sources"]["eye"]["crop"]["left"] == json{0, 0, 400, 400});
    CHECK(cl.config["sources"]["eye"]["crop"]["right"] == json{10, 20, 300, 300});
    CHECK(cl.config["pipelines"]["eye"]["pupil_crop_px"] == 0);
    CHECK(cl.old_defaults == std::vector<std::string>{"/sources/eye/crop/left", "/pipelines/eye/pupil_crop_px"});
    fs::remove_all(dir);
}

TEST_CASE("the loader resets a value of the wrong type in config.json") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("babble_cfg_type_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path user = dir / "config.json";
    std::ofstream(user) << R"({"sources": {"eye": {"poll_interval_us": "fast"}, "face": {"vendor": 12346}},
                               "update": {"prereleases": true}, "steamvr": 5})";
    ConfigLoad cl = load_config(user, dir / "none.json");
    REQUIRE(cl.user_loaded);
    CHECK(cl.type_fixes == std::vector<std::string>{"/sources/eye/poll_interval_us: string, expected number",
                                                    "/steamvr: number, expected object"});
    CHECK(cl.config["sources"]["eye"]["poll_interval_us"] == 400);
    CHECK(cl.config["steamvr"].is_object());
    CHECK(cl.config["sources"]["face"]["vendor"] == 12346);   // These two options can have more than one type.
    CHECK(cl.config["update"]["prereleases"] == true);
    fs::remove_all(dir);
}

TEST_CASE("changed_settings lists each value that a reload must apply or report") {
    const json from = {{"a", {{"x", 1}, {"y", json::array({1, 2})}, {"gone", true}}}, {"s/1", "t"}, {"same", {{"k", 30}}}};
    const json to = {{"a", {{"x", 2}, {"y", json::array({1, 3})}}}, {"s/1", "u"}, {"same", {{"k", 30.0}}}, {"new", {{"k", 1}}}};
    const auto got = changed_settings(from, to);
    CHECK(std::set<std::string>(got.begin(), got.end()) == std::set<std::string>{"/a/x", "/a/y", "/a/gone", "/s~11", "/new"});
    CHECK(changed_settings(to, to).empty());
}

TEST_CASE("modules() leaves out entries that would stop the runtime at start") {
    const json cfg = {{"sources", {{"good", {{"type", "x"}, {"enabled", false}}}, {"saved", {{"rate", 1}}}, {"number", 5},
                                   {"text", {{"enabled", "no"}}}, {"odd", {{"type", 7}}}}}};
    const json m = modules(cfg, "sources");
    CHECK(m.size() == 2);
    CHECK(m.contains("good"));
    CHECK(m.contains("saved"));   // An entry without a type belongs to another build, and main() logs it.
    CHECK(modules(cfg, "sinks").empty());
}

TEST_CASE("the safe config has the defaults with only the switches of the user") {
    std::string err;
    const json defaults = *parse_json(kDefaultsJson, &err);
    json cfg = defaults;
    cfg["sources"]["eye"]["tracking"] = false;
    cfg["sources"]["eye"]["poll_interval_us"] = -5;
    cfg["outputs"]["vrc_native"] = true;
    cfg["pc_address"] = 7;
    cfg["sinks"]["mine"] = {{"type", "plugin"}, {"library", "/x.so"}};
    json want = defaults;
    want["sources"]["eye"]["tracking"] = false;
    want["outputs"]["vrc_native"] = true;
    CHECK(safe_config(cfg) == want);
    CHECK(safe_config(json()) == defaults);
}

TEST_CASE("section() reads a config section without inserting it") {
    const json cfg = {{"arbiter", {{"root", "/etc"}}}, {"broken", 5}};
    CHECK(section(cfg, "arbiter").value("root", "") == "/etc");
    CHECK(section(cfg, "missing").empty());
    CHECK(section(cfg, "broken").is_object());   // A value that is not an object becomes an empty object.
    CHECK_FALSE(cfg.contains("missing"));
}

TEST_CASE("a broken settings.json is moved aside, not lost, and overrides are listed") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("babble_cfg_bad_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path settings = dir / "settings.json";
    {
        std::ofstream(settings) << "{ \"sources\": { \"mouth\": ";   // The file is truncated.
    }
    ConfigLoad broken = load_config(dir / "none.json", settings);
    CHECK_FALSE(broken.settings_loaded);
    CHECK_FALSE(broken.settings_error.empty());

    std::string err;
    REQUIRE(save_setting(settings, json::json_pointer("/sources/eye/process_fps"), 60, &err));
    CHECK(fs::exists(dir / "settings.json.bad"));   // The loader keeps the broken file for inspection.
    ConfigLoad cl = load_config(dir / "none.json", settings);
    REQUIRE(cl.settings_loaded);
    CHECK(cl.config["sources"]["eye"]["process_fps"] == 60);
    REQUIRE(cl.settings_overrides.size() == 1);
    CHECK(cl.settings_overrides[0] == "/sources/eye/process_fps");
    CHECK(cl.type_fixes.empty());
    fs::remove_all(dir);
}

TEST_CASE("the session log shows config changes but never upload credentials") {
    std::string err;
    auto cfg = parse_json(kDefaultsJson, &err);
    REQUIRE(cfg.has_value());
    (*cfg)["capture"]["upload"]["access_key"] = "GKaccess-value";
    (*cfg)["capture"]["upload"]["secret_key"] = "secret-value";
    (*cfg)["capture"]["upload"]["public_key"] = "-----BEGIN PUBLIC KEY-----";
    (*cfg)["capture"]["app"]["api_url"] = "http://example/releases.json";
    std::string all;
    for (const auto &line : diag::session_info(*cfg, "/nonexistent"))
        all += line + "\n";
    CHECK(all.find("access-value") == std::string::npos);
    CHECK(all.find("secret-value") == std::string::npos);
    CHECK(all.find("BEGIN PUBLIC KEY") == std::string::npos);
    CHECK(all.find("config: /capture/upload/secret_key set (not logged)") != std::string::npos);
    CHECK(all.find("http://example/releases.json") != std::string::npos);
}

TEST_CASE("the shared diagnostics report has no credentials, PC address or camera serial") {
    json cfg = {{"pc_address", "192.168.1.20"},
                {"capture", {{"upload", {{"secret_key", "secret-value"}, {"bucket", "mine"}}}}},
                {"sources", {{"face", {{"camera", "303a:8000:ABC123"}}}}}};
    const json shown = diag::without_secrets(cfg);
    CHECK(shown["capture"]["upload"]["secret_key"] == "(hidden)");
    CHECK(shown["capture"]["upload"]["bucket"] == "mine");
    const std::string text = "log: linked to 192.168.1.20, 127.0.0.1, camera 1e45:0209@1-1\n" + shown.dump(2);
    const std::string out = diag::hide_private(text, {"", "303a:8000:ABC123", "1e45:0209@1-1"});
    CHECK(out.find("secret-value") == std::string::npos);
    CHECK(out.find("192.168.1.20") == std::string::npos);
    CHECK(out.find("ABC123") == std::string::npos);
    CHECK(out.find("303a:8000:(hidden serial)") != std::string::npos);
    CHECK(out.find("127.0.0.1, camera 1e45:0209@1-1") != std::string::npos);

    // The log can have addresses and cameras that are not in the config now.
    CHECK(diag::hide_private("found \"PC\" at 10.0.0.7. linked (dongle0, 10.0.0.70:46767), http://10.0.0.7/x, 0.0.0.0:6767", {}) ==
          "found \"PC\" at (hidden address 1). linked (dongle0, (hidden address 2):46767), http://(hidden address 1)/x, "
          "0.0.0.0:6767");
    CHECK(diag::hide_private("open 1234:abcd:SER-9, /cameras/1234:abcd:SER-9/rotate \"1234:abcd:My 9\"", {"1234:abcd:My 9"}) ==
          "open 1234:abcd:(hidden serial), /cameras/1234:abcd:(hidden serial)/rotate \"1234:abcd:(hidden serial)\"");
    const std::string plain = "V1.4 kernel 7.2.0-1 12:34:56.789 1.2.3 1.2.3.4.5 300.1.1.1 x1.2.3.4 1.2.3. ab:cd:ef 1234:5678 1.";
    CHECK(diag::hide_private(plain, {}) == plain);
}
