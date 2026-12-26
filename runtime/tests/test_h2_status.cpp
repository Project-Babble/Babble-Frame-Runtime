#include <doctest/doctest.h>

#include "core/clock.h"
#include "platform/h2_status.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

using namespace babble;
namespace fs = std::filesystem;
using State = H2Status::State;

namespace {

// Holds the files of a headset with H2 in a temporary folder.
struct FakeRoot {
    fs::path dir = fs::temp_directory_path() / ("babble_h2_" + std::to_string(getpid()));
    FakeRoot() { fs::remove_all(dir); }
    ~FakeRoot() { fs::remove_all(dir); }
    void write(const std::string &path, const std::string &text) const {
        fs::create_directories((dir / path).parent_path());
        std::ofstream(dir / path) << text;
    }
    void install() const { write("etc/systemd/system/babble-h2-boot.service", "[Unit]\n"); }
    void run_h2() const {
        write("run/babble-h2/state", "");
        write("run/babble-h2/unit", "babble-resident-h2-1\n");
        write("run/babble-eye/ring.sock", "");
        fs::create_directories(dir / "sys/fs/cgroup/system.slice/babble-resident-h2-1.service");
    }
};

std::string details(double age_s) {
    timespec now{};
    clock_gettime(CLOCK_BOOTTIME, &now);
    return "{\"version\": 1, \"boottime_s\": " + std::to_string(double(now.tv_sec) - age_s) +
           ", \"hmx_khz\": 192000, \"memory_khz\": 366667, \"errors\": 2, \"image\": \"d97f993d\", \"guest\": \"367d8149\"}";
}

}

TEST_CASE("h2 status: a headset without H2 has no state and no sensor values") {
    FakeRoot r;
    r.write("sys/class/thermal/thermal_zone0/type", "nsphvx0-thermal\n");
    r.write("sys/class/thermal/thermal_zone0/temp", "57200\n");
    CHECK(read_h2_status(r.dir, true) == H2Status{});
}

TEST_CASE("h2 status: the state follows the supervisor, the socket and the text of the service") {
    FakeRoot r;
    r.install();
    CHECK(read_h2_status(r.dir, false).installed);
    CHECK(read_h2_status(r.dir, false).state == State::Off);
    r.run_h2();
    CHECK(read_h2_status(r.dir, false).state == State::Running);
    fs::remove(r.dir / "run/babble-eye/ring.sock");
    CHECK(read_h2_status(r.dir, false).state == State::Starting);
    // The texts come from resident_h2.py and h2_boot.py of the H2 setup.
    const std::pair<const char *, State> texts[] = {
        {"The headset sleeps.", State::Off},
        {"H2 is switched off.", State::Off},
        {"H2 is stopped.", State::Off},
        {"H2 is stopping.", State::Off},
        {"H2 is off after a sleep. It starts again when you take the headset off.", State::Off},
        {"H2 is starting (retry 1 of 3).", State::Starting},
        {"H2 stopped. It tries again (1 of 3).", State::Starting},
        {"H2 is starting once with the new dsp_service of SteamVR.", State::Starting},
        {"H2 waits for SteamVR.", State::Waiting},
        {"H2 waits, because an old dsp_service still runs. Restart the headset.", State::Waiting},
        {"H2 did not start. It tries again after SteamVR restarts.", State::Waiting},
        {"H2 tries again when you take the headset off.", State::Waiting},
        {"H2 tries the new SteamVR when you take the headset off.", State::Waiting},
        {"H2 stopped after an error.", State::Error},
        {"H2 stopped after an error. Restart the headset to use it again.", State::Error},
        {"Head tracking is off. Restart the headset.", State::Error},
        {"H2 is off after repeated failures. See h2-start-ledger.json.", State::Error},
        {"H2 runs, but the eye guest did not start.", State::Error},
        {"A text that BFR does not know.", State::Error}};
    for (const auto &[text, state] : texts) {
        CAPTURE(text);
        r.write("run/babble-h2/state", text);
        CHECK(read_h2_status(r.dir, false).state == state);
        CHECK(read_h2_status(r.dir, false).line == text);
    }
    // A supervisor that ended without a text is not shown as running.
    r.run_h2();
    fs::remove(r.dir / "sys/fs/cgroup/system.slice/babble-resident-h2-1.service");
    CHECK(read_h2_status(r.dir, false).state == State::Off);
}

TEST_CASE("h2 status: the sensors give the hottest DSP zone and the sum of the two rails") {
    FakeRoot r;
    r.install();
    const std::pair<const char *, const char *> zones[] = {{"nsphvx0-thermal", "57200"}, {"nsphmx1-thermal", "58400"},
                                                         {"cpu0-thermal", "91000"}};
    int n = 0;
    for (const auto &[type, temp] : zones) {
        const std::string zone = "sys/class/thermal/thermal_zone" + std::to_string(n++) + "/";
        r.write(zone + "type", type);
        r.write(zone + "temp", temp);
    }
    r.write("sys/class/hwmon/hwmon1/name", "max34417_9_12\n");
    r.write("sys/class/hwmon/hwmon1/power4_label", "nsp1\n");
    r.write("sys/class/hwmon/hwmon1/power4_average", "145854\n");
    CHECK_FALSE(read_h2_status(r.dir, true).power_w);   // One rail alone is not the power of the DSP.
    r.write("sys/class/hwmon/hwmon2/name", "max34417_9_1a\n");
    r.write("sys/class/hwmon/hwmon2/power2_label", "nsp2\n");
    r.write("sys/class/hwmon/hwmon2/power2_average", "104606\n");
    const H2Status s = read_h2_status(r.dir, true);
    CHECK(s.temperature_c == 58);
    REQUIRE(s.power_w);
    CHECK(*s.power_w == doctest::Approx(0.25));
    CHECK_FALSE(read_h2_status(r.dir, false).power_w);
    CHECK_FALSE(read_h2_status(r.dir, false).temperature_c);
}

TEST_CASE("h2 status: status.json is optional, and an old or damaged one is ignored") {
    FakeRoot r;
    r.install();
    r.run_h2();
    CHECK_FALSE(read_h2_status(r.dir, true).hmx_mhz);
    r.write("run/babble-h2/status.json", details(5));
    H2Status s = read_h2_status(r.dir, true);
    CHECK(s.hmx_mhz == 192);
    CHECK(s.memory_mhz == 367);
    CHECK(s.errors == 2);
    CHECK(s.image == "d97f993d");
    CHECK(s.guest == "367d8149");
    CHECK_FALSE(read_h2_status(r.dir, false).hmx_mhz);   // The Settings row does not need these values.
    r.write("run/babble-h2/status.json", details(60));
    CHECK_FALSE(read_h2_status(r.dir, true).hmx_mhz);
    for (const char *bad : {"", "{", "[1]", "{\"boottime_s\": \"now\"}", "{\"hmx_khz\": 192000}"}) {
        r.write("run/babble-h2/status.json", bad);
        CHECK_FALSE(read_h2_status(r.dir, true).hmx_mhz);
        CHECK(read_h2_status(r.dir, true).state == State::Running);
    }
}

TEST_CASE("h2 monitor: reads soon after a page opens, only while it shows, and stops without a delay") {
    FakeRoot r;
    r.install();
    r.write("sys/class/thermal/thermal_zone0/type", "nsphvx0-thermal\n");
    r.write("sys/class/thermal/thermal_zone0/temp", "57200\n");
    H2Monitor m;
    m.start({"bbl-h2", {}, 0}, r.dir);
    auto wait = [&](auto ok) {
        for (int i = 0; i < 200 && !ok(m.status()); i++)
            sleep_ns(10000000);
        return ok(m.status());
    };
    CHECK(wait([](const H2Status &s) { return s.installed; }));
    CHECK_FALSE(m.status().temperature_c);
    m.need(H2Monitor::Need::Page);
    CHECK(wait([](const H2Status &s) { return s.temperature_c == 57; }));
    m.need(H2Monitor::Need::Row);
    CHECK(wait([](const H2Status &s) { return !s.temperature_c; }));
    m.need(H2Monitor::Need::None);
    const uint64_t t0 = mono_ns();
    m.stop();
    CHECK(mono_ns() - t0 < 1000000000ull);
}

TEST_CASE("h2 monitor: reads nothing while no page shows the values") {
    FakeRoot r;
    r.install();
    r.write("run/babble-h2/state", "H2 is starting.");
    H2Monitor m;
    m.start({"bbl-h2", {}, 0}, r.dir);
    auto line_is = [&](const char *line) {
        for (int i = 0; i < 100 && m.status().line != line; i++)
            sleep_ns(10000000);
        return m.status().line == line;
    };
    CHECK(line_is("H2 is starting."));
    m.need(H2Monitor::Need::Page);
    r.write("run/babble-h2/state", "H2 is stopped.");
    CHECK(line_is("H2 is stopped."));
    m.need(H2Monitor::Need::None);
    r.write("run/babble-h2/state", "H2 is starting.");
    CHECK_FALSE(line_is("H2 is starting."));
    m.need(H2Monitor::Need::Row);
    CHECK(line_is("H2 is starting."));
}
