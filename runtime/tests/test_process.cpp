#include <doctest/doctest.h>

#include "platform/curl.h"
#include "platform/process.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

using namespace babble;

TEST_CASE("process: run captures output and the exit code") {
    std::string out, err;
    CHECK(Process::run({"sh", "-c", "echo hello; echo oops >&2; exit 3"}, &out, &err, 5000) == 3);
    CHECK(out == "hello\n");
    CHECK(err == "oops\n");
    CHECK(Process::run({"/nonexistent/thing"}, &out, &err, 1000) == -1);
    CHECK(Process::run({"sleep", "5"}, nullptr, nullptr, 200) == -1);   // The process timed out and was killed.
}

TEST_CASE("process: run stops the child when it is cancelled") {
    const auto t0 = std::chrono::steady_clock::now();
    int calls = 0;
    CHECK(Process::run({"sleep", "20"}, nullptr, nullptr, 20000, 1024, [&] { return ++calls > 3; }) == -1);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
}

TEST_CASE("process: stdin pipe, environment and PATH lookup") {
    CHECK(Process::find_in_path("sh"));
    CHECK_FALSE(Process::find_in_path("definitely-not-a-command-babble"));

    Process p;
    Process::Options o;
    o.stdin_pipe = true;
    o.stdout_pipe = true;
    o.env["BABBLE_TEST_VAR"] = "42";
    REQUIRE(p.spawn({"sh", "-c", "read line; echo \"$line $BABBLE_TEST_VAR\""}, o));
    const std::string in = "ping\n";
    REQUIRE(p.write_stdin(in.data(), in.size(), 1000));
    p.close_stdin();
    REQUIRE(p.wait(5000));
    CHECK(p.exit_code() == 0);
    CHECK(p.read_stdout() == "ping 42\n");
}

TEST_CASE("curl: a download has limits for a stalled transfer") {
    const auto dir = std::filesystem::temp_directory_path() / ("babble_curl_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "curl") << "#!/bin/sh\necho \"$*\" > \"$BABBLE_CURL_ARGS\"\n";   // This fake curl writes its arguments.
    chmod((dir / "curl").c_str(), 0755);
    const std::string path = getenv("PATH");
    setenv("PATH", (dir.string() + ":" + path).c_str(), 1);
    setenv("BABBLE_CURL_ARGS", (dir / "args").c_str(), 1);
    std::string err;
    CHECK(curl::download("http://example/x", 1, dir / "x", &err, {}, {}));
    setenv("PATH", path.c_str(), 1);
    unsetenv("BABBLE_CURL_ARGS");
    std::string args;
    std::getline(std::ifstream(dir / "args"), args);
    for (const char *want : {"--speed-time 60", "--speed-limit 1024", "--connect-timeout 20"})
        CHECK(args.find(want) != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("process: terminate stops a child that ignores its input") {
    Process p;
    REQUIRE(p.spawn({"sleep", "30"}, {}));
    CHECK(p.running());
    p.terminate(1000);
    CHECK_FALSE(p.running());
    CHECK_FALSE(p.exit_code());   // A signal ended the process.
}
