// The crash report everywhere but Windows (app/crash.cpp): the signal and where it hit, the host stack and every guest
// thread, to the log. `addr2line -fiC -e Game <address>` names a host frame's line
// (`atos -o Game <address>` on macOS). Android's Bionic has backtrace() only from API 33: there the host stack is
// the unwinder's, by address.
#ifdef __ANDROID__
#include <unwind.h>
#else
#include <execinfo.h>
#endif
#include <signal.h>
#ifdef __ANDROID__
#include <dirent.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <initializer_list>
#include <typeinfo>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"

namespace app {

namespace {

std::atomic<bool> g_reporting{false};
// the handlers before ours, which the signal goes on to: the default on a desktop, Android's crash reporter (the
// tombstone and logcat's backtrace) there
struct sigaction g_before[NSIG];

const char* SignalName(int sig) {
    switch (sig) {
        case SIGSEGV: return "segmentation fault";
        case SIGBUS: return "bus error";
        case SIGILL: return "illegal instruction";
        case SIGFPE: return "arithmetic exception";
        case SIGABRT: return "abort";
        case SIGTRAP: return "trap (x86_trap or __builtin_trap)";
        default: return "signal";
    }
}

// one report per run: a fault inside the report ends it
void Report(const char* what) {
    if (g_reporting.exchange(true)) return;
    LOGE("crash: ==== %s ====", what);
    LOGE("crash: host stack");
#ifdef __ANDROID__
    struct Frames {
        uintptr_t pc[64];
        int n = 0;
    } frames;
    _Unwind_Backtrace(
        [](_Unwind_Context* c, void* p) {
            auto& f = *static_cast<Frames*>(p);
            if (f.n == 64) return _URC_END_OF_STACK;
            f.pc[f.n++] = _Unwind_GetIP(c);
            return _URC_NO_REASON;
        },
        &frames);
    for (int i = 0; i < frames.n; i++) LOGE("crash:   %016llX", static_cast<unsigned long long>(frames.pc[i]));
#else
    void* frames[64];
    int n = backtrace(frames, 64);
    if (char** names = backtrace_symbols(frames, n)) {
        for (int i = 0; i < n; i++) LOGE("crash:   %s", names[i]);
        std::free(names);
    }
#endif
    // the recompiled code keeps guest registers in host ones between calls: a context can lag its thread
    for (auto& t : kernel::Threads()) {
        if (!t->ctx) continue;
        LOGE("crash: guest thread %X", t->id);
        kernel::LogGuestStack(*t->ctx, 32);
    }
    LOGE("crash: ==== end of report ====");
    logx::Flush();
}

void OnSignal(int sig, siginfo_t* info, void* uc) {
    char what[160];
    unsigned long long ip = 0;
#if defined(__x86_64__) && defined(__GLIBC__)
    ip = static_cast<ucontext_t*>(uc)->uc_mcontext.gregs[REG_RIP];
#elif defined(__APPLE__) && defined(__aarch64__)
    ip = uc ? static_cast<ucontext_t*>(uc)->uc_mcontext->__ss.__pc : 0;
#elif defined(__APPLE__) && defined(__x86_64__)
    ip = uc ? static_cast<ucontext_t*>(uc)->uc_mcontext->__ss.__rip : 0;
#elif defined(__aarch64__)
    ip = static_cast<ucontext_t*>(uc)->uc_mcontext.pc;
#else
    (void)uc;
#endif
    std::snprintf(what, sizeof(what), "%s at %016llX, address %p", SignalName(sig), ip, info ? info->si_addr : nullptr);
    Report(what);
    // the handler before ours after (on return the fault comes again, or the raised signal arrives): a core dump where
    // the system keeps them, Android's crash report there
    sigaction(sig, &g_before[sig], nullptr);
    raise(sig);
}

void OnTerminate() {
    const char* what = "std::terminate";
    char buf[256];
    if (auto p = std::current_exception()) {
        try {
            std::rethrow_exception(p);
        } catch (const std::exception& x) {
            std::snprintf(buf, sizeof(buf), "std::terminate, uncaught %s: %s", typeid(x).name(), x.what());
            what = buf;
        } catch (...) {
            what = "std::terminate, uncaught exception of a non-std type (an X86Resume escaping its function?)";
        }
    }
    Report(what);
    std::_Exit(3);
}

#ifdef __ANDROID__
// the freeze report: no picture from the game or the renderer for kStall seconds with the app in front writes every
// thread's host stack (by address: the module and its offset, for addr2line on the unstripped build) and every guest
// thread's, once per stall. Each thread is signalled in turn (SIGUSR2) and unwinds itself into a slot
struct Slot {
    uintptr_t pc[40];
    std::atomic<int> n{-1};
};
Slot g_slot;

void OnDump(int) {
    int saved = errno;
    struct Frames {
        uintptr_t* pc;
        int n;
    } f{g_slot.pc, 0};
    _Unwind_Backtrace(
        [](_Unwind_Context* c, void* p) {
            auto& f = *static_cast<Frames*>(p);
            if (f.n == 40) return _URC_END_OF_STACK;
            f.pc[f.n++] = _Unwind_GetIP(c);
            return _URC_NO_REASON;
        },
        &f);
    g_slot.n.store(f.n, std::memory_order_release);
    errno = saved;
}

void DumpThreads() {
    LOGR("watchdog: ==== no picture shown for a while, every thread's stack ====");
    const pid_t self = static_cast<pid_t>(syscall(SYS_gettid));
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            const pid_t tid = static_cast<pid_t>(std::atoi(e->d_name));
            if (tid <= 0 || tid == self) continue;
            char path[64], name[32] = "?", state[16] = "?";
            std::snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
            if (FILE* f = std::fopen(path, "r")) {
                if (std::fgets(name, sizeof name, f)) name[std::strcspn(name, "\n")] = 0;
                std::fclose(f);
            }
            std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
            if (FILE* f = std::fopen(path, "r")) {
                char line[512];
                if (std::fgets(line, sizeof line, f))
                    if (const char* p = std::strrchr(line, ')')) std::snprintf(state, sizeof state, "%c", p[2]);
                std::fclose(f);
            }
            g_slot.n.store(-1);
            syscall(SYS_tgkill, getpid(), tid, SIGUSR2);
            for (int i = 0; i < 100 && g_slot.n.load(std::memory_order_acquire) < 0; i++) usleep(5000);
            const int n = g_slot.n.load(std::memory_order_acquire);
            LOGR("watchdog: thread %d \"%s\" (%s)%s", tid, name, state, n < 0 ? ": no answer" : "");
            for (int i = 0; i < n; i++) {
                Dl_info info{};
                if (dladdr(reinterpret_cast<void*>(g_slot.pc[i]), &info) && info.dli_fbase)
                    LOGR("watchdog:   %016llX  %s+0x%llX %s", static_cast<unsigned long long>(g_slot.pc[i]),
                         info.dli_fname ? std::strrchr(info.dli_fname, '/') ? std::strrchr(info.dli_fname, '/') + 1 : info.dli_fname : "?",
                         static_cast<unsigned long long>(g_slot.pc[i] - reinterpret_cast<uintptr_t>(info.dli_fbase)),
                         info.dli_sname ? info.dli_sname : "");
                else
                    LOGR("watchdog:   %016llX", static_cast<unsigned long long>(g_slot.pc[i]));
            }
        }
        closedir(d);
    }
    for (auto& t : kernel::Threads()) {
        if (!t->ctx) continue;
        LOGR("watchdog: guest thread %X", t->id);
        kernel::LogGuestStack(*t->ctx, 32);
    }
    LOGR("watchdog: ==== end ====");
    logx::Flush();
}

void StartWatchdog() {
    struct sigaction sa{};
    sa.sa_handler = OnDump;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, nullptr);
    std::thread([] {
        constexpr int kStall = 6;
        uint64_t last = g_heartbeat.load();
        int still = 0;
        bool told = false;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const uint64_t now = g_heartbeat.load();
            if (now != last || SurfacePaused() || kernel::Held()) {
                last = now;
                still = 0;
                told = false;
            } else if (++still >= kStall && !told) {
                told = true;
                DumpThreads();
            }
        }
    }).detach();
}
#endif

}  // namespace

void InstallCrashHandler() {
    // room for the report when the main thread's stack itself overflowed
    static char alt[64 * 1024];
    stack_t ss{};
    ss.ss_sp = alt;
    ss.ss_size = sizeof(alt);
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = OnSignal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(sig, &sa, &g_before[sig]);
    std::set_terminate(OnTerminate);
#ifdef __ANDROID__
    StartWatchdog();
#endif
}

}  // namespace app
