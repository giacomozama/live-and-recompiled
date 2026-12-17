#include "app/savestate.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "core/serial.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/dsound.h"

namespace fs = std::filesystem;

namespace savestate {

namespace {

// A state file: this header, the description, then the parts (each opening with its tag) in the order Build writes
// them. The payload's hash is checked before anything is put back, so a damaged file is refused whole rather than
// half loaded.
constexpr char kMagic[8] = {'C', 'K', 'R', 'S', 'T', 'A', 'T', 'E'};
constexpr uint32_t kVersion = 1;
struct Header {
    char magic[8];
    uint32_t version;
    uint32_t header_size;
    uint64_t chain;         // the title thread's host call chain at the save
    uint64_t payload_hash;  // FNV-1a of the parts
    uint64_t payload_size;
    int64_t saved;  // seconds since 1970
    uint32_t esp;   // the title thread's guest stack at the save
    uint32_t pad;
};

struct Registered {
    char tag[5];
    std::function<void(serial::Writer&)> save;
    std::function<bool(serial::Reader&)> load;
};
std::vector<Registered>& Registry() {
    static std::vector<Registered> r;
    return r;
}
std::function<std::string()> g_describe;

std::atomic<uint32_t> g_request{0};  // op | slot << 8, 0 none
std::mutex g_lock;                   // what follows
std::string g_status;
Outcome g_last;
SlotInfo g_slots[kSlots];
bool g_scanned = false;
// the last state saved or loaded, kept whole: loading it again reads no file, and a save is good before its write
int g_cached_slot = -1;
std::shared_ptr<const std::vector<uint8_t>> g_cached;

uint64_t Fnv(const uint8_t* p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

fs::path Folder() { return app::DataDir() / "savestates"; }
fs::path SlotFile(int slot) { return Folder() / ("slot" + std::to_string(slot + 1) + ".state"); }

void Finish(Op op, int slot, bool ok, const std::string& status, bool empty = false, Why why = Why::None) {
    LOGR("savestate: slot %d: %s", slot + 1, status.c_str());
    std::lock_guard<std::mutex> lock(g_lock);
    g_status = status;
    g_last = {g_last.serial + 1, op, slot, ok, empty, why};
}

// a state file's header and description, without its parts
bool ReadInfo(const fs::path& file, Header& h, std::string& what) {
    std::ifstream in(file, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(&h), sizeof(h))) return false;
    if (std::memcmp(h.magic, kMagic, 8) || h.header_size != sizeof(Header)) return false;
    uint32_t n = 0;
    if (!in.read(reinterpret_cast<char*>(&n), 4) || n > 4096) return false;
    what.resize(n);
    return bool(in.read(what.data(), n));
}

// under g_lock
void ScanSlots() {
    if (g_scanned) return;
    g_scanned = true;
    for (int i = 0; i < kSlots; i++) {
        Header h;
        std::string what;
        std::error_code ec;
        if (fs::exists(SlotFile(i), ec) && ReadInfo(SlotFile(i), h, what)) g_slots[i] = {true, h.saved, what};
    }
}

// the whole state as a file's bytes
std::vector<uint8_t> Build(kernel::Thread& t, uint64_t chain, size_t* memory_bytes, const std::string& what,
                           int64_t saved) {
    serial::Writer w;
    w.bytes.reserve(96u << 20);
    Header h{};
    std::memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    h.header_size = sizeof(Header);
    h.chain = chain;
    h.saved = saved;
    h.esp = t.ctx->esp;
    w.Pod(h);
    w.Str(what);
    const size_t payload = w.bytes.size();
    // the registers, the runtime's own fields left out
    X86Context ctx = *t.ctx;
    ctx.thread_handle = 0;
    ctx.last_icall = 0;
    ctx.host = nullptr;
    w.Tag("CTX1");
    w.Pod(ctx);
    kernel::SaveObjects(w);
    d3d::SyncTargets();
    mem::Save(w, memory_bytes);
    d3d::Save(w);
    dsound::Save(w);
    w.Tag("GAME");
    w.Pod(uint32_t(Registry().size()));
    for (auto& reg : Registry()) {
        w.Raw(reg.tag, 4);
        reg.save(w);
    }
    kernel::SaveClock(w);
    w.Tag("END1");
    Header* hp = reinterpret_cast<Header*>(w.bytes.data());
    hp->payload_size = w.bytes.size() - payload;
    hp->payload_hash = Fnv(w.bytes.data() + payload, w.bytes.size() - payload);
    return std::move(w.bytes);
}

// written beside, then moved over the slot's file: a crash part way leaves the old state
bool WriteFile(const fs::path& file, const std::vector<uint8_t>& bytes, std::string& error) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    fs::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()))) {
            error = "could not write " + tmp.string();
            return false;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        error = "could not replace " + file.string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool ReadFile(const fs::path& file, std::vector<uint8_t>& bytes) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize n = in.tellg();
    if (n <= 0) return false;
    bytes.resize(size_t(n));
    in.seekg(0);
    return bool(in.read(reinterpret_cast<char*>(bytes.data()), n));
}

void Save(kernel::Thread& t, int slot, uint64_t chain, std::chrono::steady_clock::time_point start) {
    const std::string what = g_describe ? g_describe() : std::string();
    const int64_t saved = int64_t(std::time(nullptr));
    size_t memory = 0;
    auto bytes = std::make_shared<const std::vector<uint8_t>>(Build(t, chain, &memory, what, saved));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_cached_slot = slot;
        g_cached = bytes;
        g_slots[slot] = {true, saved, what};
    }
    char buf[128];
    std::snprintf(buf, sizeof(buf), "saved: %.1f MB (%.1f MB of guest memory) in %.0f ms",
                  double(bytes->size()) / (1 << 20), double(memory) / (1 << 20), ms);
    Finish(Op::Save, slot, true, buf);
    // to disk off the title thread; the state is good from here, from the cache, whatever the write does
    std::thread([bytes, slot] {
        std::string error;
        if (!WriteFile(SlotFile(slot), *bytes, error)) LOGR("savestate: slot %d: %s", slot + 1, error.c_str());
    }).detach();
}

void Load(kernel::Thread& t, int slot, uint64_t chain, std::chrono::steady_clock::time_point start) {
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_cached_slot == slot) bytes = g_cached;
    }
    if (!bytes) {
        auto read = std::make_shared<std::vector<uint8_t>>();
        std::error_code ec;
        if (!fs::exists(SlotFile(slot), ec)) return Finish(Op::Load, slot, false, "no state in this slot", true);
        if (!ReadFile(SlotFile(slot), *read)) return Finish(Op::Load, slot, false, "could not read the state's file", false, Why::File);
        bytes = read;
    }
    const std::vector<uint8_t>& b = *bytes;
    if (b.size() < sizeof(Header)) return Finish(Op::Load, slot, false, "the state's file is too short", false, Why::File);
    Header h;
    std::memcpy(&h, b.data(), sizeof(h));
    if (std::memcmp(h.magic, kMagic, 8) || h.header_size != sizeof(Header))
        return Finish(Op::Load, slot, false, "not a state file", false, Why::File);
    if (h.version != kVersion) return Finish(Op::Load, slot, false, "a state from another version", false, Why::Version);
    if (h.payload_size > b.size() - sizeof(Header) ||
        Fnv(b.data() + b.size() - h.payload_size, h.payload_size) != h.payload_hash)
        return Finish(Op::Load, slot, false, "the state's file is damaged", false, Why::File);
    if (h.chain != chain || h.esp != t.ctx->esp)
        return Finish(Op::Load, slot, false,
                      "refused: the game is not where the state was saved, or the state is from another build", false,
                      Why::Place);
    serial::Reader r(b.data() + b.size() - h.payload_size, h.payload_size);
    X86Context ctx;
    r.Tag("CTX1");
    r.Pod(ctx);
    // no frame in flight reads the memory as it is put back; reads in flight are the old timeline's
    d3d::Idle();
    kernel::DropPendingIo();
    // the objects first: a file the state has open that is gone refuses the state before anything has changed
    if (!r.ok() || !kernel::LoadObjects(r)) return Finish(Op::Load, slot, false, "refused: " + r.error(), false, Why::Missing);
    // from here the file was checked whole: a part failing is a bug, and the game is in no state to go on
    if (mem::Load(r, {}) && d3d::Load(r) && dsound::Load(r) && r.Tag("GAME")) {
        if (r.Pod<uint32_t>() != Registry().size()) r.Fail("the game's parts differ");
        for (auto& reg : Registry()) {
            if (!r.ok()) break;
            char tag[4];
            r.Raw(tag, 4);
            if (std::memcmp(tag, reg.tag, 4)) r.Fail(std::string("expected game part ") + reg.tag);
            if (r.ok() && !reg.load(r)) r.Fail(std::string("game part ") + reg.tag + " refused");
        }
    }
    kernel::LoadClock(r);
    r.Tag("END1");
    if (!r.ok()) {
        LOGE("savestate: slot %d: the state broke off part way (%s): the game cannot go on", slot + 1, r.error().c_str());
        logx::Flush();
        std::abort();
    }
    // a host thread started since keeps its thread object at its block
    for (auto& host : kernel::HostThreads())
        if (host->ethread && kernel::BoundAt(host->ethread) != host) kernel::Bind(host, host->ethread);
    X86Context& live = *t.ctx;
    const uint32_t handle = live.thread_handle, icall = live.last_icall;
    void* hp = live.host;
    live = ctx;
    live.thread_handle = handle;
    live.last_icall = icall;
    live.host = hp;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_cached_slot = slot;
        g_cached = bytes;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "loaded in %.0f ms", ms);
    Finish(Op::Load, slot, true, buf);
}

void Run(Op op, int slot) {
    kernel::Thread* t = kernel::Current();
    if (!t || !t->ctx) return Finish(op, slot, false, "not on the title thread");
    const uint64_t chain = kernel::HostChainSignature();
    const auto start = std::chrono::steady_clock::now();
    // the reads in flight complete first: their status blocks and events are guest memory
    kernel::FlushPendingIo();
    while (kernel::PendingIoCount() && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (op == Op::Save && kernel::PendingIoCount()) return Finish(op, slot, false, "refused: reads still in flight", false, Why::Busy);
    // no host thread in guest code or guest memory from here
    std::unique_lock<std::shared_timed_mutex> gate(kernel::GuestGate(), std::defer_lock);
    if (!gate.try_lock_for(std::chrono::seconds(1)))
        return Finish(op, slot, false, "refused: a host thread is busy in guest code", false, Why::Busy);
    if (op == Op::Save)
        Save(*t, slot, chain, start);
    else
        Load(*t, slot, chain, start);
}

}  // namespace

void Register(const char (&tag)[5], std::function<void(serial::Writer&)> save,
              std::function<bool(serial::Reader&)> load) {
    Registered r;
    std::memcpy(r.tag, tag, 5);
    r.save = std::move(save);
    r.load = std::move(load);
    Registry().push_back(std::move(r));
}

void SetDescribe(std::function<std::string()> describe) { g_describe = std::move(describe); }

void Request(Op op, int slot) {
    if (op == Op::None || slot < 0 || slot >= kSlots) return;
    g_request.store(uint32_t(op) | uint32_t(slot) << 8);
}

SlotInfo Slot(int slot) {
    std::lock_guard<std::mutex> lock(g_lock);
    ScanSlots();
    return slot >= 0 && slot < kSlots ? g_slots[slot] : SlotInfo{};
}

Outcome Last() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_last;
}

std::string Status() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_status;
}

void Poll() {
    const uint32_t req = g_request.exchange(0);
    if (!req) return;
    // the clocks stopped and the mixer quiet while it runs, as under the host menu
    kernel::HoldFor(kernel::kHoldSaveState, true);
    Run(Op(req & 0xFF), int(req >> 8));
    kernel::HoldFor(kernel::kHoldSaveState, false);
}

}  // namespace savestate
