#include <doctest/doctest.h>

#include "platform/app_launcher.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <unistd.h>

using namespace babble;

namespace {

// Puts `size` bytes in the log, runs an app that prints "hello", and returns the log.
std::string log_after_start(size_t size) {
    const auto path = std::filesystem::temp_directory_path() / ("babble_launcher_" + std::to_string(getpid()) + ".log");
    std::ofstream(path, std::ios::binary) << std::string(size, 'x');
    AppLauncher app({{"command", {"/bin/sh", "-c", "echo hello"}}}, path.string());
    REQUIRE(app.start());
    for (int i = 0; i < 500 && app.running(); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_FALSE(app.running());
    std::ifstream in(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    std::filesystem::remove(path);
    return text;
}

}

TEST_CASE("app launcher: a log over 1 MB begins again at the next start") {
    constexpr size_t kLimit = 1 << 20;
    CHECK(log_after_start(10) == std::string(10, 'x') + "hello\n");
    CHECK(log_after_start(kLimit).size() == kLimit + 6);
    CHECK(log_after_start(kLimit + 1) == "hello\n");
}
