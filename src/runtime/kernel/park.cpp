// XBE_PARK_TRACE: where the guest threads block, for save states (kernel.h)
//
// A recompiled guest call is a host call (X86_PUSH32 of the return address, then the callee), so a guest thread's
// call chain is its host stack, one host frame per guest call, and between calls all of its guest state is in its
// X86Context and guest memory. A save state could be loaded into live threads only if each is blocked where it was
// when the state was saved: the same host frames. This records, at each block, the host return addresses within the
// game's module (offsets, so runs compare) and a signature of them.
#include <algorithm>
#include <chrono>
#include <cinttypes>

#include "core/diag.h"
#include "kernel/kernel.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#ifdef __ANDROID__
#include <unwind.h>  // bionic declares backtrace() only from API 33
#else
#include <execinfo.h>
#endif
#endif

namespace dispatch {
uint32_t GuestAt(uintptr_t host, bool exact);
}

namespace kernel {

struct ParkRecord {
    std::mutex lock;
    bool parked = false;
    const char* what = nullptr;
    uint32_t ret = 0, esp = 0;  // the guest return address of the call that blocked, and the guest stack there
    int64_t since = 0;          // ns: parked since, or running since it left
    uint64_t sig = 0;           // of the host chain
    uint32_t parks = 0;         // blocks since the last full log
    std::vector<uintptr_t> host;  // module offsets, innermost first
};

namespace {

const bool g_on = diag::Env("XBE_PARK_TRACE") != nullptr;

int64_t Now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uintptr_t g_module = 0;  // the base of the module this file (and the recompiled code) is in

uintptr_t ModuleOf(const void* pc) {
#ifdef _WIN32
    void* base = nullptr;
    RtlPcToFileHeader(const_cast<void*>(pc), &base);
    return uintptr_t(base);
#else
    Dl_info info{};
    return dladdr(pc, &info) ? uintptr_t(info.dli_fbase) : 0;
#endif
}

#ifdef __ANDROID__
namespace {
struct UnwindState {
    void** frames;
    int n, max;
};
_Unwind_Reason_Code UnwindStep(_Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<UnwindState*>(arg);
    if (st->n >= st->max) return _URC_END_OF_STACK;
    st->frames[st->n++] = reinterpret_cast<void*>(_Unwind_GetIP(ctx));
    return _URC_NO_REASON;
}
int backtrace(void** frames, int max) {
    UnwindState st{frames, 0, max};
    _Unwind_Backtrace(UnwindStep, &st);
    return st.n;
}
}  // namespace
#endif

// the host return addresses in the game's module as offsets, innermost first, without this file's own frames
void HostChain(std::vector<uintptr_t>& out) {
    if (!g_module) g_module = ModuleOf(reinterpret_cast<const void*>(&HostChain));
    void* frames[160];
#ifdef _WIN32
    int n = RtlCaptureStackBackTrace(2, 160, frames, nullptr);
#else
    int n = backtrace(frames, 160);
#endif
    out.clear();
    for (int i = 0; i < n; i++) {
        uintptr_t pc = uintptr_t(frames[i]);
        if (ModuleOf(frames[i]) != g_module) continue;  // libc, pthread, the driver: their bases move between runs
        out.push_back(pc - g_module);
    }
}

uint64_t Hash(const std::vector<uintptr_t>& v) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uintptr_t x : v) {
        h ^= x;
        h *= 0x100000001B3ull;
    }
    return h;
}

// only the thread itself makes its record; never freed, as a log may be reading it
ParkRecord& RecordOf(Thread& t) {
    ParkRecord* r = t.park.load();
    if (!r) {
        r = new ParkRecord;
        t.park.store(r);
    }
    return *r;
}

const char* Plural(uint32_t n) { return n == 1 ? "" : "s"; }

}  // namespace

bool ParkTraceOn() { return g_on; }

uint64_t HostChainSignature() {
    std::vector<uintptr_t> host;
    HostChain(host);
    return Hash(host);
}

void ParkEnter(const char* what) {
    Thread* t = Current();
    if (!t || !t->ctx) return;
    ParkRecord& r = RecordOf(*t);
    uint32_t esp = t->ctx->esp;
    uint32_t ret = mem::IsCommitted(esp) ? R32(esp) : 0;
    // the same call from the same guest stack is the same host chain: capture only what's new
    bool same;
    {
        std::lock_guard<std::mutex> lock(r.lock);
        same = r.ret == ret && r.esp == esp && !r.host.empty();
    }
    std::vector<uintptr_t> host;
    if (!same) HostChain(host);
    std::lock_guard<std::mutex> lock(r.lock);
    if (!same) {
        r.host = std::move(host);
        r.sig = Hash(r.host);
    }
    r.parked = true;
    r.what = what;
    r.ret = ret;
    r.esp = esp;
    r.since = Now();
    r.parks++;
}

void ParkLeave() {
    Thread* t = Current();
    ParkRecord* r = t ? t->park.load() : nullptr;
    if (!r) return;
    std::lock_guard<std::mutex> lock(r->lock);
    r->parked = false;
    r->since = Now();
}

void ParkLog(const char* why) {
    if (!g_on) return;
    auto threads = Threads();
    std::sort(threads.begin(), threads.end(), [](const ThreadRef& a, const ThreadRef& b) { return a->id < b->id; });
    int64_t now = Now();
    uint32_t parked = 0;
    uint64_t all = 0xCBF29CE484222325ull;
    LOGR("park: ==== %s: %zu guest thread%s ====", why, threads.size(), Plural(uint32_t(threads.size())));
    for (auto& t : threads) {
        ParkRecord* rp = t->park.load();
        if (!rp) {
            LOGR("park: thread %X (start %08X) has not blocked since it started: running guest code", t->id, t->start);
            continue;
        }
        ParkRecord& r = *rp;
        std::lock_guard<std::mutex> lock(r.lock);
        double ms = double(now - r.since) / 1e6;
        if (r.parked) {
            parked++;
            LOGR("park: thread %X (start %08X) parked %.1f ms in %s from %08X, esp %08X, chain %016" PRIX64
                 " (%zu host frames), %u block%s since the last log",
                 t->id, t->start, ms, r.what, r.ret, r.esp, r.sig, r.host.size(), r.parks, Plural(r.parks));
        } else {
            LOGR("park: thread %X (start %08X) RUNNING for %.1f ms, last blocked in %s from %08X, esp %08X, chain "
                 "%016" PRIX64 ", %u block%s since the last log",
                 t->id, t->start, ms, r.what, r.ret, r.esp, r.sig, r.parks, Plural(r.parks));
        }
        all = (all ^ r.sig ^ (uint64_t(r.esp) << 32)) * 0x100000001B3ull;
        for (uintptr_t off : r.host) {
            uint32_t guest = dispatch::GuestAt(off + g_module, false);
            LOGR("park:     host +%08" PRIXPTR "  near %08X", off, guest);
        }
        if (t->ctx && mem::IsCommitted(r.esp)) {
            std::string line;
            for (uint32_t a = r.esp, n = 0; a < t->stack_top && n < 24 && mem::IsCommitted(a); a += 4) {
                uint32_t v = R32(a);
                if (v < X86CodeBase || v >= X86CodeEnd) continue;
                char buf[32];
                std::snprintf(buf, sizeof(buf), " %X:%08X", a - r.esp, v);
                line += buf;
                n++;
            }
            LOGR("park:     guest stack code words (offset:value)%s", line.c_str());
        }
        r.parks = 0;
    }
    LOGR("park: ==== %u of %zu parked, set %016" PRIX64 " ====", parked, threads.size(), all);
}

void ParkTick() {
    if (!g_on) return;
    static int64_t last_check = 0;
    static uint64_t last_set = 0;
    int64_t now = Now();
    if (now - last_check < 2000000000) return;
    last_check = now;
    auto threads = Threads();
    std::sort(threads.begin(), threads.end(), [](const ThreadRef& a, const ThreadRef& b) { return a->id < b->id; });
    uint64_t set = 0xCBF29CE484222325ull;
    std::string line;
    for (auto& t : threads) {
        char buf[96];
        ParkRecord* r = t->park.load();
        if (!r) {
            std::snprintf(buf, sizeof(buf), " %X:never", t->id);
        } else {
            std::lock_guard<std::mutex> lock(r->lock);
            set = (set ^ r->sig ^ (uint64_t(r->esp) << 32)) * 0x100000001B3ull;
            std::snprintf(buf, sizeof(buf), " %X:%s%s@%08X/%04" PRIX64, t->id, r->parked ? "" : "run,", r->what, r->ret,
                          r->sig & 0xFFFF);
        }
        line += buf;
    }
    if (set == last_set) return;
    last_set = set;
    LOGR("park: set %016" PRIX64 " changed:%s", set, line.c_str());
}

}  // namespace kernel
