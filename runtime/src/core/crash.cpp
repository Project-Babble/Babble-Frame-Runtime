#include "core/crash.h"

#include "core/log.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <typeinfo>

#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>

namespace {
const babble::log::Logger LOG("crash");
}

namespace babble::crash {

namespace {

const char *signal_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGABRT: return "SIGABRT";
    }
    return "?";
}

// Everything in the handler must be async-signal-safe, so use only fixed buffers and write(2).
void on_fatal(int sig) {
    char name[16] = "?";
    pthread_getname_np(pthread_self(), name, sizeof(name));
    char head[160];
    snprintf(head, sizeof(head), "\n*** FATAL: signal %d (%s) in thread %s; backtrace:\n", sig, signal_name(sig), name);
    log::write_raw_signal_safe(head);
    void *frames[64];
    const int n = backtrace(frames, 64);
    const int fd = log::file_fd();
    if (fd >= 0)
        backtrace_symbols_fd(frames, n, fd);
    backtrace_symbols_fd(frames, n, 2);
    log::write_raw_signal_safe("*** end of backtrace\n");
    // Raise the signal again because SA_RESETHAND restored the default action.
    raise(sig);
}

void on_terminate() {
    char name[16] = "?";
    pthread_getname_np(pthread_self(), name, sizeof(name));
    if (auto e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception &ex) {
            LOG.error("terminate: uncaught %s in thread %s: %s", typeid(ex).name(), name, ex.what());
        } catch (...) {
            LOG.error("terminate: uncaught non-standard exception in thread %s", name);
        }
    } else {
        LOG.error("terminate called without an exception in thread %s", name);
    }
    std::abort();   // The on_fatal handler writes the backtrace for SIGABRT.
}

// Owns the signal stack of one thread and turns it off before the memory is freed.
struct AltStack {
    static constexpr size_t kSize = 64 * 1024;
    std::unique_ptr<char[]> mem{new char[kSize]};
    AltStack() {
        stack_t ss{};
        ss.ss_sp = mem.get();
        ss.ss_size = kSize;
        sigaltstack(&ss, nullptr);
    }
    ~AltStack() {
        stack_t ss{};
        ss.ss_flags = SS_DISABLE;
        sigaltstack(&ss, nullptr);
    }
};

}

void use_alt_stack() { thread_local AltStack stack; }

void install() {
    // Call backtrace() now because it loads libgcc on first use, which is not safe in a handler.
    void *warm[1];
    backtrace(warm, 1);

    use_alt_stack();

    struct sigaction sa{};
    sa.sa_handler = on_fatal;
    sa.sa_flags = SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT})
        sigaction(sig, &sa, nullptr);
    std::set_terminate(on_terminate);
}

}
