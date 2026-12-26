// This SteamVR driver shim runs the Babble runtime as a separate process, so that a runtime crash cannot stop vrserver.

#include <openvr_driver.h>

#include "babble_version.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(_WIN32)
#error "The Babble driver shim currently targets Linux only."
#endif

#define BABBLE_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

constexpr int kParentFd = 3;
constexpr auto kPollInterval = std::chrono::milliseconds(500);
// The number of polls without driver.vrdrivermanifest before the shim thinks the app is uninstalled.
constexpr int kUninstallPolls = 4;
constexpr auto kTermGrace = std::chrono::seconds(3);
constexpr int kMaxBackoffSeconds = 30;
// A runtime that runs for this time resets the backoff.
constexpr auto kHealthyUptime = std::chrono::seconds(60);
// The number of crashes in a row, each before kHealthyUptime, after which the runtime starts in safe mode.
constexpr int kSafeModeCrashes = 3;
// The number of crashes in a row after which the shim goes back to the build before an update that never ran well.
constexpr int kRollBackCrashes = 6;

void Log(const char *fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (vr::VRDriverLog())
        vr::VRDriverLog()->Log(buf);
}

// Get the directory of this .so, which is <driver root>/bin/linuxarm64.
std::string ModuleDir() {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void *>(&ModuleDir), &info) || !info.dli_fname)
        return {};
    std::string path = info.dli_fname;
    auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// Get $XDG_STATE_HOME/babble-frame-runtime, and make it if it does not exist.
std::string StateDir() {
    std::string base;
    if (const char *xdg = getenv("XDG_STATE_HOME"); xdg && *xdg)
        base = xdg;
    else if (const char *home = getenv("HOME"); home && *home)
        base = std::string(home) + "/.local/state";
    else
        return "/tmp";
    mkdir(base.c_str(), 0755);
    std::string dir = base + "/babble-frame-runtime";
    mkdir(dir.c_str(), 0755);
    return dir;
}

// Get the driver root, which is two levels above ModuleDir().
std::string DriverRoot() {
    std::string dir = ModuleDir();
    for (int i = 0; i < 2; i++) {
        auto slash = dir.rfind('/');
        if (slash == std::string::npos)
            break;
        dir.resize(slash);
    }
    return dir;
}

bool DriverFolderPresent() {
    return access((DriverRoot() + "/driver.vrdrivermanifest").c_str(), F_OK) == 0;
}

ino_t DriverFolderInode() {
    struct stat st{};
    return stat(DriverRoot().c_str(), &st) == 0 ? st.st_ino : 0;
}

// install.sh makes a new folder for each build, so this file says that the build in the folder ran for kHealthyUptime.
std::string RanWellFile() { return DriverRoot() + "/.ran-well"; }

// Puts the build that install.sh kept back in the driver folder, and returns false if there is none.
bool RestorePrevious() {
    const std::string root = DriverRoot(), previous = root + ".previous", failed = root + ".failed";
    if (access((previous + "/driver.vrdrivermanifest").c_str(), F_OK) != 0)
        return false;
    std::error_code ec;
    std::filesystem::remove_all(failed, ec);
    if (rename(root.c_str(), failed.c_str()) != 0 && errno != ENOENT)
        return false;
    if (rename(previous.c_str(), root.c_str()) == 0)
        return true;
    Log("Babble: cannot restore %s: %s\n", previous.c_str(), strerror(errno));
    rename(failed.c_str(), root.c_str());
    return false;
}

// After Steam deletes the driver folder, remove it from the SteamVR driver list and remove the state dir.
void ForgetInstall() {
    namespace fs = std::filesystem;
    const std::string root = DriverRoot();
    std::string cfg;
    if (const char *x = getenv("XDG_CONFIG_HOME"); x && *x)
        cfg = x;
    else if (const char *home = getenv("HOME"); home && *home)
        cfg = std::string(home) + "/.config";
    if (!cfg.empty()) {
        const fs::path file = fs::path(cfg) / "openvr" / "openvrpaths.vrpath";
        try {
            std::ifstream in(file);
            nlohmann::json j = nlohmann::json::parse(in, nullptr, true, true);
            if (j.is_object() && j.contains("external_drivers") && j["external_drivers"].is_array()) {
                nlohmann::json kept = nlohmann::json::array();
                for (const auto &d : j["external_drivers"])
                    if (!(d.is_string() && d.get<std::string>() == root))
                        kept.push_back(d);
                if (kept.size() != j["external_drivers"].size()) {
                    j["external_drivers"] = kept.empty() ? nlohmann::json(nullptr) : kept;
                    const fs::path tmp = file.string() + ".babble-tmp";
                    std::ofstream out(tmp, std::ios::trunc);
                    out << j.dump(1, '\t') << "\n";
                    out.close();
                    if (out && rename(tmp.c_str(), file.c_str()) == 0)
                        Log("Babble: unregistered %s from %s\n", root.c_str(), file.c_str());
                    else
                        unlink(tmp.c_str());
                }
            }
        } catch (const std::exception &e) {
            Log("Babble: could not update %s: %s\n", file.c_str(), e.what());
        }
    }
    std::error_code ec;
    fs::remove_all(StateDir(), ec);
}

class RuntimeSupervisor {
public:
    bool Start(std::string exe, std::string logPath) {
        exe_ = std::move(exe);
        logPath_ = std::move(logPath);
        if (access(exe_.c_str(), X_OK) != 0) {
            Log("Babble: runtime not executable at %s (%s)\n", exe_.c_str(), strerror(errno));
            return false;
        }
        stop_ = false;
        thread_ = std::thread([this] { Loop(); });
        return true;
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

private:
    void Loop() {
        int backoff = 1, crashes = 0;
        while (!stop_) {
            auto started = std::chrono::steady_clock::now();
            if (!Spawn()) {
                if (!DriverFolderPresent() && !RestorePrevious()) {
                    Log("Babble: driver folder is gone (app uninstalled); giving up\n");
                    ForgetInstall();
                    return;
                }
                if (Sleep(std::chrono::seconds(backoff)))
                    break;
                backoff = std::min(backoff * 2, kMaxBackoffSeconds);
                continue;
            }

            int status = 0;
            bool exited = false;
            int missing = 0;
            bool ranWell = access(RanWellFile().c_str(), F_OK) == 0;
            const ino_t folder = DriverFolderInode();
            while (!(exited = Reap(&status))) {
                if (Sleep(kPollInterval))
                    break;
                // Stop the runtime now if Steam removes the driver folder, because that is an uninstall.
                missing = DriverFolderPresent() ? 0 : missing + 1;
                if (missing >= kUninstallPolls && RestorePrevious()) {
                    Log("Babble: an update stopped before it was complete; the previous build is back\n");
                    missing = 0;
                }
                if (!ranWell && std::chrono::steady_clock::now() - started >= kHealthyUptime) {
                    ranWell = true;
                    if (DriverFolderInode() == folder)   // An update can replace the folder while the old build runs.
                        close(open(RanWellFile().c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
                }
                if (missing >= kUninstallPolls) {
                    Log("Babble: driver folder is gone (app uninstalled); stopping the runtime\n");
                    Terminate();
                    ForgetInstall();
                    return;
                }
            }
            if (!exited) {
                Terminate();
                break;
            }

            if (WIFEXITED(status))
                Log("Babble: runtime (pid %d) exited with status %d\n", pid_, WEXITSTATUS(status));
            else if (WIFSIGNALED(status))
                Log("Babble: runtime (pid %d) killed by signal %d\n", pid_, WTERMSIG(status));
            else
                Log("Babble: runtime (pid %d) is gone\n", pid_);
            ClosePipe();
            pid_ = -1;

            if (std::chrono::steady_clock::now() - started >= kHealthyUptime)
                backoff = 1, crashes = 0;
            else if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                crashes = 0;   // The user restarted the runtime.
            else if (++crashes == kSafeModeCrashes)
                backoff = 1;
            const bool safe = crashes >= kSafeModeCrashes;
            if (safe && !safeMode_)
                Log("Babble: %d crashes in a row; starting the runtime in safe mode\n", crashes);
            safeMode_ = safe;
            if (crashes >= kRollBackCrashes && !ranWell && RestorePrevious()) {
                Log("Babble: the last update crashes at each start; going back to the previous build\n");
                rolledBack_ = true;
                safeMode_ = false;
                crashes = 0;
                backoff = 1;
            }
            Log("Babble: restarting runtime in %ds\n", backoff);
            if (Sleep(std::chrono::seconds(backoff)))
                break;
            backoff = std::min(backoff * 2, kMaxBackoffSeconds);
        }
    }

    bool Spawn() {
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) != 0) {
            Log("Babble: pipe2 failed: %s\n", strerror(errno));
            return false;
        }
        // The child stderr log gets only the output from before the runtime logger starts.
        struct stat logStat{};
        const bool trim = stat(logPath_.c_str(), &logStat) == 0 && logStat.st_size > (1 << 20);
        int logFd = open(logPath_.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (trim ? O_TRUNC : O_APPEND), 0644);

        // Prepare all data before fork() because the child must use only async-signal-safe calls.
        const char *argv[] = {exe_.c_str(), nullptr};
        const char *exe = exe_.c_str();
        std::vector<char *> env;
        for (char **e = environ; *e; e++)
            env.push_back(*e);
        if (safeMode_)
            env.push_back(const_cast<char *>("BABBLE_SAFE_MODE=1"));
        if (rolledBack_)
            env.push_back(const_cast<char *>("BABBLE_ROLLED_BACK=1"));
        env.push_back(nullptr);
        int readFd = fds[0];

        pid_t pid = fork();
        if (pid < 0) {
            Log("Babble: fork failed: %s\n", strerror(errno));
            close(fds[0]);
            close(fds[1]);
            if (logFd >= 0)
                close(logFd);
            return false;
        }
        if (pid == 0) {
            setsid();
            // Reset the signal mask because vrserver can block signals that the runtime needs.
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, nullptr);
            signal(SIGPIPE, SIG_DFL);
            signal(SIGCHLD, SIG_DFL);

            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0)
                dup2(devnull, STDIN_FILENO);
            if (logFd >= 0) {
                dup2(logFd, STDOUT_FILENO);
                dup2(logFd, STDERR_FILENO);
            }
            dup2(readFd, kParentFd); // dup2 clears O_CLOEXEC on the new fd.
            // Do not give the vrserver descriptors to the runtime.
            syscall(SYS_close_range, kParentFd + 1, ~0U, 0);
            execve(exe, const_cast<char *const *>(argv), env.data());
            _exit(127);
        }

        close(fds[0]);
        if (logFd >= 0)
            close(logFd);
        writeFd_ = fds[1];
        pid_ = pid;
        Log("Babble: started runtime %s (pid %d), log %s\n", exe_.c_str(), pid_, logPath_.c_str());
        return true;
    }

    // Return true after the child exits, and use kill(0) if waitpid reports ECHILD.
    bool Reap(int *status) {
        pid_t r = waitpid(pid_, status, WNOHANG);
        if (r == pid_)
            return true;
        if (r < 0 && errno == ECHILD) {
            *status = 0;
            return kill(pid_, 0) != 0;
        }
        return false;
    }

    void Terminate() {
        if (pid_ <= 0)
            return;
        Log("Babble: stopping runtime (pid %d)\n", pid_);
        ClosePipe();
        kill(pid_, SIGTERM);
        int status = 0;
        auto deadline = std::chrono::steady_clock::now() + kTermGrace;
        while (!Reap(&status) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!Reap(&status)) {
            Log("Babble: runtime ignored SIGTERM, killing\n");
            kill(pid_, SIGKILL);
            waitpid(pid_, &status, 0);
        }
        pid_ = -1;
    }

    void ClosePipe() {
        if (writeFd_ >= 0) {
            close(writeFd_);
            writeFd_ = -1;
        }
    }

    // Sleep for up to `d`, and return true if a Stop() request occurs.
    template <class Duration>
    bool Sleep(Duration d) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, d, [this] { return stop_.load(); });
    }

    std::string exe_;
    std::string logPath_;
    pid_t pid_ = -1;
    int writeFd_ = -1;
    bool safeMode_ = false;
    bool rolledBack_ = false;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
};

class BabbleProvider : public vr::IServerTrackedDeviceProvider {
public:
    vr::EVRInitError Init(vr::IVRDriverContext *context) override {
        VR_INIT_SERVER_DRIVER_CONTEXT(context);
        std::string exe = ModuleDir() + "/babble-runtime";
        std::string log = StateDir() + "/shim.log";   // This log holds the early stderr of the runtime.
        Log("Babble: driver shim " BABBLE_VERSION_DISPLAY " loaded\n");
        // Do not return an init error if the runtime does not start, because SteamVR must continue.
        supervisor_.Start(exe, log);
        return vr::VRInitError_None;
    }

    void Cleanup() override {
        supervisor_.Stop();
        Log("Babble: driver shim unloaded\n");
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char *const *GetInterfaceVersions() override { return vr::k_InterfaceVersions; }
    void RunFrame() override {}
    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

private:
    RuntimeSupervisor supervisor_;
};

BabbleProvider g_provider;

}

BABBLE_EXPORT void *HmdDriverFactory(const char *interfaceName, int *returnCode) {
    if (strcmp(interfaceName, vr::IServerTrackedDeviceProvider_Version) == 0)
        return &g_provider;
    if (returnCode)
        *returnCode = vr::VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
