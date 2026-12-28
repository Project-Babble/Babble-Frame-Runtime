// Tests of the plugin folders and their plugin.json files.
#include <doctest/doctest.h>

#include "core/metrics.h"
#include "core/plugin_library.h"
#include "core/plugin_package.h"
#include "sink/sink.h"
#include "state/expression_state.h"

#include <fstream>

#include <sys/stat.h>
#include <unistd.h>

using namespace babble;
namespace fs = std::filesystem;

namespace {

struct Folders {
    fs::path root = fs::temp_directory_path() / ("babble_packages_" + std::to_string(getpid()));
    fs::path user = root / "user", driver = root / "driver";

    Folders() {
        fs::remove_all(root);
        fs::create_directories(user);
        fs::create_directories(driver);
    }
    ~Folders() { fs::remove_all(root); }

    static void write(const fs::path &file, const std::string &text = "x") {
        fs::create_directories(file.parent_path());
        std::ofstream(file) << text;
    }
    std::vector<PluginPackage> find() const { return find_plugin_packages({user, driver}); }
    // Puts one plugin in the user folder and returns what the search finds.
    PluginPackage add(const std::string &id, const json &manifest) const {
        write(user / id / "liba.so");
        write(user / id / "libb.so");
        write(user / id / "plugin.json", manifest.dump());
        const auto found = find();
        const PluginPackage *p = find_package(found, id);
        REQUIRE(p);
        return *p;
    }
};

json mouth() {
    return R"({"manifest": 1, "name": "Tracker", "provides": "mouth", "source": "a", "model": "b", "fps": 60})"_json;
}

json output() {
    return R"({"manifest": 1, "name": "Out", "provides": "output", "library": "liba.so", "description": "Sends.",
               "options": [{"id": "port", "label": "Port", "kind": "text", "validate": "port", "default": 9500},
                           {"id": "mode", "values": ["fast", "slow"]}]})"_json;
}

}

TEST_CASE("plugin folders are found, and the folder of the user wins") {
    Folders f;
    CHECK(f.find().empty());
    CHECK(find_plugin_packages({f.root / "missing"}).empty());
    Folders::write(f.user / "libflat.so");        // A library without a folder is not in the list.
    Folders::write(f.user / "other" / "readme");  // A folder without plugin.json is not in the list.
    Folders::write(f.driver / "tracker" / "plugin.json", "{}");
    Folders::write(f.driver / "zeta" / "plugin.json", "{}");
    const PluginPackage p = f.add("tracker", mouth());
    CHECK(p.error == "");
    CHECK(p.removable);
    CHECK(p.name == "Tracker");
    CHECK(p.short_name == "Tracker");
    CHECK(p.source == (f.user / "tracker" / "liba.so").string());
    CHECK(p.model == (f.user / "tracker" / "libb.so").string());
    const auto found = f.find();
    REQUIRE(found.size() == 2);
    CHECK(found[0].id == "tracker");
    CHECK(found[1].id == "zeta");
    CHECK_FALSE(found[1].removable);
    CHECK_FALSE(found[1].usable());
}

TEST_CASE("a bad plugin stays in the list with the reason") {
    Folders f;
    auto error = [&](const char *key, const json &value, json base = mouth()) {
        if (value.is_null())
            base.erase(key);
        else
            base[key] = value;
        return f.add("p", base).error;
    };
    CHECK(error("name", "Fine") == "");
    CHECK(error("manifest", nullptr) != "");
    CHECK(error("manifest", 2) == "This plugin needs another version of Babble");
    CHECK(error("name", 5) != "");
    CHECK(error("provides", "eyes") != "");
    CHECK(error("description", std::string(60000, 'x')) != "");
    CHECK(error("model", nullptr) == "");         // One part is enough.
    CHECK(error("model", "gone") == "libgone.so is missing from the plugin folder");
    CHECK(error("source", "../p/liba.so") != "");
    CHECK(error("source", "/etc/liba.so") != "");
    CHECK(error("files", R"(["weights.pte"])"_json) == "weights.pte is missing from the plugin folder");
    CHECK(error("files", R"([".."])"_json) != "");
    CHECK(error("files", R"([5])"_json) != "");
    CHECK(error("fps", 0) != "");
    CHECK(error("fps", "fast") != "");
    CHECK(error("library", nullptr, output()) != "");
    CHECK(error("options", 5, output()) != "");
    for (const char *options : {R"([{"id":"a/b","values":[1]}])", R"([{"id":"a","values":[1]},{"id":"a","values":[1]}])",
                                R"([{"id":"a"}])", R"([{"id":"a","kind":"text"}])", R"([{"id":"a","kind":1,"values":[1]}])",
                                R"([{"id":"a","kind":"text","numeric":"yes","default":1}])",
                                R"([{"id":"a","kind":"text","numeric":true,"validate":"ipv4","default":5}])",
                                R"([{"id":"a","kind":"text","validate":"email","default":"x"}])",
                                R"([{"id":"1","values":[1]}])", R"([{"id":"-","values":[1]}])",
                                R"([{"id":"a","values":[1],"labels":[1]}])",
                                R"([{"id":"a","values":[1,2],"default":3}])"}) {
        CAPTURE(options);
        CHECK(error("options", json::parse(options), output()) != "");
    }

    for (const char *text : {"", "{", "[]", "5"}) {
        Folders::write(f.user / "p" / "plugin.json", text);
        const auto found = f.find();
        REQUIRE(found.size() == 1);
        CHECK(found[0].error == "plugin.json is not valid JSON");
        CHECK(found[0].name == "p");
    }
    fs::remove(f.user / "p" / "plugin.json");
    REQUIRE(mkfifo((f.user / "p" / "plugin.json").c_str(), 0600) == 0);   // The search must not wait for the pipe.
    CHECK(find_package(f.find(), "p")->error != "");
    Folders::write(f.user / "2024" / "plugin.json", mouth().dump());
    CHECK(find_package(f.find(), "2024")->error != "");
    Folders::write(f.user / "bad name" / "plugin.json", mouth().dump());
    CHECK(find_package(f.find(), "bad name")->error != "");
}

TEST_CASE("a mouth plugin replaces the face source and pipeline") {
    Folders f;
    json m = mouth();
    m["options"] = R"([{"id": "gain", "values": [1, 2]}])"_json;
    PluginPackage p = f.add("tracker", m);
    json cfg{{"sources", {{"face", {{"type", "babble_usb"}, {"process_fps", 30}, {"tracking", true}}}}},
             {"pipelines", {{"face", {{"type", "babble_mono_face"}, {"from", "face"}}}}},
             {"plugins", {{"tracker", {{"gain", 2}}}}}};
    json both = cfg;
    apply_mouth_package(both, p);
    CHECK(both["sources"]["face"]["type"] == "plugin");
    CHECK(both["sources"]["face"]["library"] == p.source);
    CHECK(both["sources"]["face"]["process_fps"] == 60);
    CHECK(both["sources"]["face"]["fps"] == 60);
    CHECK(both["sources"]["face"]["tracking"] == true);
    CHECK(both["sources"]["face"]["config"] == json{{"gain", 2}});
    CHECK(both["pipelines"]["face"]["library"] == p.model);
    CHECK(both["pipelines"]["face"]["config"] == json{{"gain", 2}});

    // A plugin with only a model keeps the built-in camera.
    p.source.clear();
    json model_only = cfg;
    apply_mouth_package(model_only, p);
    CHECK(model_only["sources"] == cfg["sources"]);
    CHECK(model_only["pipelines"]["face"]["type"] == "plugin");

    // A saved value that the plugin does not know gives the default.
    CHECK(package_config(p, {{"gain", 7}, {"other", 1}}) == json{{"gain", 1}});
    CHECK(package_config(p, json()) == json{{"gain", 1}});
}

TEST_CASE("an output plugin becomes an output that is off, and keeps its saved settings") {
    Folders f;
    PluginPackage p = f.add("mine", output());
    REQUIRE(p.error == "");
    json cfg{{"sinks", {{"steam_link", {{"type", "steam_link"}, {"output", "steam_link"}}},
                        {"mine", {{"config", {{"port", 9600}, {"mode", "wrong"}}}}}}},
             {"outputs", {{"steam_link", true}}}};
    json with = cfg;
    REQUIRE(add_output_package(with, p));
    const json &s = with["sinks"]["mine"];
    CHECK(s["type"] == "plugin");
    CHECK(s["library"] == p.library);
    CHECK(s["output"] == "mine");
    CHECK(s["config"] == json{{"port", 9600}, {"mode", "fast"}});
    CHECK(s["module"]["label"] == "Out");
    CHECK(s["module"]["options"][0]["key"] == "config/port");
    CHECK(with["outputs"]["mine"] == false);
    cfg["outputs"]["mine"] = true;
    REQUIRE(add_output_package(cfg, p));
    CHECK(cfg["outputs"]["mine"] == true);

    PluginPackage clash = f.add("steam_link", output());
    json same = cfg;
    CHECK_FALSE(add_output_package(same, clash));
    CHECK(same == cfg);
    CHECK_FALSE(clash.usable());
}

TEST_CASE("the values of a setting are checked") {
    const json port{{"id", "p"}, {"kind", "text"}, {"validate", "port"}, {"numeric", true}};
    CHECK(option_error(port, 9500) == "");
    CHECK(option_error(port, 0) != "");
    CHECK(option_error(port, 70000) != "");
    CHECK(option_error(port, "9500") != "");
    const json ip{{"id", "p"}, {"kind", "text"}, {"validate", "ipv4"}};
    CHECK(option_error(ip, "10.0.0.2") == "");
    CHECK(option_error(ip, "ten") != "");
    CHECK(option_error(ip, 5) != "");
    CHECK(option_error({{"kind", "text"}, {"numeric", true}, {"validate", "ipv4"}}, 5) != "");
    CHECK(option_error(R"({"values": [1, 2]})"_json, 2) == "");
    CHECK(option_error(R"({"values": [1, 2]})"_json, 3) != "");
}

TEST_CASE("a plugin that does not start leaves its reason, and can start again") {
    ExpressionState state;
    StatsRegistry stats;
    auto start = [&](const char *library, const json &config) {
        auto sink = make_sink({{"type", "plugin"}, {"library", library}, {"config", config}},
                              SinkDeps{"mine", json::object(), state, stats, {}});
        REQUIRE(sink);
        const bool ok = sink->start();
        if (ok) {   // A sink that an output switch turns off and on again starts a second time.
            sink->stop();
            CHECK(sink->start());
            sink->stop();
        }
        return ok;
    };
    CHECK_FALSE(start("/nowhere/libmine.so", json::object()));
    CHECK(plugin_error("sink", "mine") != "");
    CHECK(start(BABBLE_TEMPLATE_PLUGIN, {{"port", 9501}}));
    CHECK(plugin_error("sink", "mine") == "");
    CHECK_FALSE(start(BABBLE_BAD_ABI_PLUGIN, json::object()));
    CHECK(plugin_error("sink", "mine") == "Made for another version of Babble");
    set_plugin_error("sink", "mine", "");
}

TEST_CASE("a mouth plugin can have one device option") {
    Folders f;
    json m = mouth();
    m["options"] = R"([{"id": "camera", "label": "Camera", "kind": "device"}])"_json;
    const PluginPackage p = f.add("wireless", m);
    CHECK(p.error == "");
    REQUIRE(p.device_option());
    CHECK((*p.device_option())["id"] == "camera");
    CHECK(package_config(p, json::object())["camera"] == "");   // The plugin picks a device by itself.
    CHECK(package_config(p, {{"camera", "cam1"}})["camera"] == "cam1");
    CHECK(package_config(p, {{"camera", 5}})["camera"] == "");
    CHECK(option_error(*p.device_option(), "http://192.0.2.1:81/stream") == "");
    CHECK(option_error(*p.device_option(), std::string(201, 'x')) == "too long");
    CHECK_FALSE(f.add("plain", mouth()).device_option());

    json bad = m;
    bad["options"].push_back({{"id", "second"}, {"kind", "device"}});
    CHECK(f.add("two", bad).error.find("more than one") != std::string::npos);
    bad = m;
    bad["options"][0]["numeric"] = true;
    CHECK(f.add("number", bad).error.find("cannot be a number") != std::string::npos);
    bad = m;
    bad.erase("source");
    CHECK(f.add("model_only", bad).error.find("needs a \"source\"") != std::string::npos);
    bad = output();
    bad["options"] = m["options"];
    CHECK(f.add("out", bad).error.find("needs a \"source\"") != std::string::npos);
}
