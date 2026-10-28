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
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>

#include <atomic>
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
}

}  // namespace app
