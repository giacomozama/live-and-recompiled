#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/memory.h"

namespace serial {
class Writer;
class Reader;
}  // namespace serial

namespace kernel {

// NTSTATUS values the kernel hands back
enum : uint32_t {
    kSuccess = 0x00000000,
    kWait0 = 0x00000000,
    kAbandoned = 0x00000080,
    kUserApc = 0x000000C0,
    kAlerted = 0x00000101,
    kTimeout = 0x00000102,
    kPending = 0x00000103,
    kObjectNameExists = 0x40000000,
    kNoMoreFiles = 0x80000006,
    kUnsuccessful = 0xC0000001,
    kNotImplemented = 0xC0000002,
    kInvalidHandle = 0xC0000008,
    kInvalidParameter = 0xC000000D,
    kNoSuchFile = 0xC000000F,
    kEndOfFile = 0xC0000011,
    kNoMemory = 0xC0000017,
    kAccessDenied = 0xC0000022,
    kBufferTooSmall = 0xC0000023,
    kObjectTypeMismatch = 0xC0000024,
    kObjectNameInvalid = 0xC0000033,
    kObjectNameNotFound = 0xC0000034,
    kObjectNameCollision = 0xC0000035,
    kObjectPathNotFound = 0xC000003A,
    kMutantNotOwned = 0xC0000046,
    kSemaphoreLimitExceeded = 0xC0000047,
    kNotADirectory = 0xC0000103,
    kFileIsADirectory = 0xC00000BA,
    kNotSupported = 0xC00000BB,
    kDeviceNotConnected = 0xC000009D,
    kCannotDelete = 0xC0000121,
};

extern uint8_t* g_base;

template <typename T>
inline T& G(uint32_t va) {
    return *reinterpret_cast<T*>(g_base + va);
}
inline uint32_t R32(uint32_t va) {
    uint32_t v;
    std::memcpy(&v, g_base + va, 4);
    return v;
}
inline void W32(uint32_t va, uint32_t v) { std::memcpy(g_base + va, &v, 4); }
inline uint16_t R16(uint32_t va) {
    uint16_t v;
    std::memcpy(&v, g_base + va, 2);
    return v;
}
inline void W16(uint32_t va, uint16_t v) { std::memcpy(g_base + va, &v, 2); }
inline uint64_t R64(uint32_t va) {
    uint64_t v;
    std::memcpy(&v, g_base + va, 8);
    return v;
}
inline void W64(uint32_t va, uint64_t v) { std::memcpy(g_base + va, &v, 8); }
inline void* HostPtr(uint32_t va) { return g_base + va; }

// ANSI_STRING / OBJECT_STRING: USHORT Length, USHORT MaximumLength, PCHAR Buffer
std::string ReadAnsiString(uint32_t str);
std::string ReadCString(uint32_t va, size_t max = 4096);

// stdcall argument access for host implementations of guest functions
struct Args {
    X86Context& ctx;
    uint32_t operator[](int i) const { return R32(ctx.esp + 4 + 4 * uint32_t(i)); }
};
inline void Return(X86Context& ctx, uint32_t value, int stack_args) {
    ctx.eax = value;
    ctx.esp += 4 + 4 * uint32_t(stack_args);
}

// runs guest code from the host on the current guest thread
uint32_t CallGuest(X86Context& ctx, uint32_t fn, const uint32_t* args, size_t count);
inline uint32_t CallGuest(X86Context& ctx, uint32_t fn, std::initializer_list<uint32_t> args) {
    return CallGuest(ctx, fn, args.begin(), args.size());
}

// objects
enum class ObjType : uint8_t { Event, Semaphore, Mutant, Timer, Thread, File, SymLink, Device, Queue, Other };

struct Object {
    ObjType type;
    uint32_t guest = 0;  // body in guest memory, dispatcher header first for waitables
    // dispatcher state, protected by the dispatcher lock
    int32_t signal = 0;
    int32_t limit = 0;
    bool notification = false;  // manual reset event or notification timer
    uint32_t owner = 0;         // mutant owner thread
    uint32_t recursion = 0;
    std::string name;
    // the title's hold on it: handles open, and references taken (ObReferenceObjectByHandle, ObfReferenceObject) less
    // those given back (ObfDereferenceObject). A body the kernel allocated (Bind's owned) is freed and unbound when
    // both are gone, and the object with it: before, a file the title had once asked the pointer of stayed open
    // for good, five more each level load (2026-11-21)
    std::atomic<int32_t> handles{0}, refs{0};
    bool owned_body = false;
    explicit Object(ObjType t) : type(t) {}
    virtual ~Object() = default;
    // save states: what the object is (0 one the kernel rebuilds from the fields above: events, semaphores, mutants,
    // timers and the like; 1 a thread; 2 a file; 3 a symbolic link) and what it keeps beyond those fields
    virtual uint8_t SavedKind() const { return 0; }
    virtual void SaveMore(serial::Writer&) const {}
};
using ObjectRef = std::shared_ptr<Object>;

uint32_t NewHandle(ObjectRef obj);
ObjectRef FromHandle(uint32_t handle);
bool CloseHandle(uint32_t handle);
uint32_t DuplicateHandle(uint32_t handle);
ObjectRef FromPointer(uint32_t guest);  // dispatcher object in guest memory, created on first use
// the object at guest as bound, null when there is none; nothing is created
ObjectRef BoundAt(uint32_t guest);
// owned: guest is a body the kernel allocated (mem::AllocSystem) for the object, freed once the title holds it no more
void Bind(ObjectRef obj, uint32_t guest, bool owned = false);
// a reference taken or given back (refs); giving back the last one with no handle open releases an owned body
void Reference(const ObjectRef& obj);
void Dereference(const ObjectRef& obj);
ObjectRef FindNamed(const std::string& name);
void AddNamed(const std::string& name, ObjectRef obj);
// the object tables' sizes, for XBE_TRACE_MEM: handles open, guest objects seen (by address), names (and those whose
// object is gone)
struct ObjectCounts {
    size_t handles, by_pointer, names, names_dead;
};
ObjectCounts CountObjects();
// Save states: the handle and pointer tables, the names, every object's dispatcher state and what SaveMore keeps,
// the armed timers (their time left), the queued DPCs and the title's threads' APCs. Load builds the objects again
// (files reopened at their positions) and the tables over them; the title's threads are the live ones, which must
// be the threads the state was saved with (the same blocks). False, nothing changed, when the part doesn't read
// whole or a thread or file can't be had. The host threads' objects are left out and stay as they are
void SaveObjects(serial::Writer& w);
bool LoadObjects(serial::Reader& r);
// files.cpp: a file (kind 2) or symbolic link (3) built again from its SaveMore; null, the reader failed, if not
ObjectRef LoadFileObject(uint8_t kind, serial::Reader& r);
// the guest's clocks, held while a state is taken or put back
void SaveClock(serial::Writer& w);
void LoadClock(serial::Reader& r);
// the asynchronous reads not yet completed (files.cpp); a save state waits for none, a load drops what's left
size_t PendingIoCount();
void DropPendingIo();

// dispatcher
std::mutex& DispatchLock();
void SignalChanged();  // wakes every waiter, caller holds the lock
void SetSignal(Object& o, int32_t v);
uint32_t Wait(const std::vector<ObjectRef>& objs, bool wait_all, int64_t timeout_100ns, bool alertable);
// completes the reads the calling thread left pending on asynchronous handles (files.cpp)
void FlushPendingIo();
void LogPendingIo();  // F3: the async reads not yet completed
// A host thread runs guest code the console runs as a DPC (DPCs, packet callbacks, the vertical blank callback) at
// dispatch level: the thread's IRQL reads 2 and no guest thread at dispatch level runs beside it. The XDK's
// libraries lock by raising the IRQL (XACT's engine lock), which the console's one processor makes exclusive.
class DispatchLevel {
public:
    DispatchLevel();
    ~DispatchLevel();
    DispatchLevel(const DispatchLevel&) = delete;
    DispatchLevel& operator=(const DispatchLevel&) = delete;

private:
    uint8_t old_;
};
int32_t SetEvent(Object& o);
int32_t ResetEvent(Object& o);
int32_t PulseEvent(Object& o);
int32_t ReleaseSemaphore(Object& o, int32_t count, uint32_t& status);
int32_t ReleaseMutant(Object& o, uint32_t& status);
int64_t Now100ns();                           // system time, 100 ns since 1601
int64_t ToDeadline(int64_t due_100ns);        // relative or absolute to a steady clock deadline in ns
void QueueDpc(uint32_t dpc, uint32_t arg1, uint32_t arg2);
struct Thread;
// apc_routine runs on apc_thread with (apc_context, due low, due high) each time the timer fires
void SetTimer(ObjectRef timer, int64_t due, int32_t period_ms, uint32_t dpc, std::shared_ptr<Thread> apc_thread = nullptr,
              uint32_t apc_routine = 0, uint32_t apc_context = 0);
bool CancelTimer(Object& timer);

// threads
struct ParkRecord;
struct Thread : Object {
    uint32_t id = 0;
    uint32_t kpcr = 0, ethread = 0, stack_top = 0, stack_size = 0, tls = 0;
    uint32_t exit_code = 0;
    int priority = 0;
    std::atomic<int> suspend{0};
    std::mutex apc_lock;
    std::deque<std::array<uint32_t, 4>> apcs;  // routine, arg1, arg2, arg3
    std::condition_variable resume_cv;
    X86Context* ctx = nullptr;
    uint8_t SavedKind() const override { return 1; }
    uint32_t start = 0;     // the routine it was started at, for diagnostics and save states
    std::string host_name;  // a host thread's (StartHostThread), empty for the title's
    std::atomic<ParkRecord*> park{nullptr};  // XBE_PARK_TRACE: where it last blocked (park.cpp), made by the thread, kept
    Thread() : Object(ObjType::Thread) {}
};
using ThreadRef = std::shared_ptr<Thread>;

// XBE_PARK_TRACE set: where each guest thread blocks (kernel waits, delays, yields, the title's Swap) with its host
// call chain (one host frame per guest call, the shape a save state's threads must be parked in to be loaded) and the
// return addresses on its guest stack. Logged in full when the host menu opens, and a line each time the set of
// places changes. Groundwork for save states.
bool ParkTraceOn();
void ParkEnter(const char* what);
void ParkLeave();
struct ParkScope {
    bool on;
    explicit ParkScope(const char* what) : on(ParkTraceOn()) {
        if (on) ParkEnter(what);
    }
    ~ParkScope() {
        if (on) ParkLeave();
    }
};
// the calling thread's host call chain within the game's module, hashed: a loaded save state needs the one it was
// saved at
uint64_t HostChainSignature();
void ParkLog(const char* why);  // every guest thread in full
void ParkTick();                // the title thread at each Swap: a line when the set of places changed

Thread* Current();
ThreadRef CurrentRef();
void StartHostThread(const char* name, std::function<void(X86Context&)> fn);
void RunDpcs(X86Context& ctx);
void InitKernelData();
void LogGuestStack(X86Context& ctx, int words);
X86Context& CurrentContext();
ThreadRef CreateThread(uint32_t stack_size, uint32_t tls_size, uint32_t system_routine, uint32_t start_routine,
                       uint32_t start_context, bool suspended);
void StartThread(ThreadRef t);
[[noreturn]] void ExitThread(uint32_t code);
void Resume(Thread& t);
uint32_t Suspend(Thread& t);  // previous count; another thread stops at its next kernel wait, delay or yield
void SuspendPoint();           // blocks the current thread while it is suspended
bool RunApcs(Thread& t);
void QueueApc(Thread& t, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3);
std::vector<ThreadRef> Threads();
// the host threads that run guest code (StartHostThread: DPCs, the vertical blank, the dsound pump)
std::vector<ThreadRef> HostThreads();
// Save states: the host threads that touch guest memory or run guest code hold this shared while they do; a save or
// a load holds it alone
std::shared_timed_mutex& GuestGate();
struct GuestGateHold {
    std::shared_lock<std::shared_timed_mutex> lock{GuestGate()};
};

// the guest's clocks (tick count, interrupt time, performance counter, time stamp counter, the APU's sample counter)
// in nanoseconds from the first read. Hold stops them, the title thread held at its next Swap (d3d8.cpp) and the
// audio silent, as a host menu is up; let go, they run on from where they stopped. Any thread
int64_t ClockNs();
// HoldFor holds for a reason of its own, kept until each reason lets go: Hold is the host menu's, kHoldFreeze F7's, kHoldBackground Android's app out of the foreground
enum : uint32_t { kHoldMenu = 1, kHoldFreeze = 2, kHoldSaveState = 4, kHoldBackground = 8 };
void Hold(bool on);
void HoldFor(uint32_t reason, bool on);
bool Held();

// files
void MountDefaults(const std::string& game_dir, const std::string& data_dir);
// mods: folders laid out like D:, whose files stand in for the game's at the same paths (or add to them), read only and
// never written to disk; the first folder wins where two have the same file. Set before Boot
void MountMods(const std::vector<std::filesystem::path>& dirs);
bool CreateSymbolicLink(const std::string& link, const std::string& target);
bool DeleteSymbolicLink(const std::string& link);
std::string QuerySymbolicLink(const std::string& link);
std::string ResolvePath(const std::string& xbox_path, uint32_t root_handle);  // host path or empty
bool ReadGameFile(const std::string& xbox_path, std::vector<uint8_t>& out);  // from a host folder or the disc image

// boot
// the image in guest memory as Boot puts it there (its preloaded sections, GameInfo::loaded run), the title not
// started: for work on the image's data without the title (gpu/shader_gen.h)
bool LoadTitleImage(std::vector<uint8_t> xbe, const std::string& xbe_name);
bool Boot(std::vector<uint8_t> xbe, const std::string& xbe_name, const std::string& game_dir, const std::string& data_dir);
[[noreturn]] void Shutdown(int code);
// the executable recompiled from an Xbox image path (D:\\default.xbe), null when there is none
const char* ImageExe(std::string xbe_path);
[[noreturn]] void Relaunch(const char* exe);
extern std::string g_launch_file;
// The display a title keeps up through a quick reboot (D3DDevice_PersistDisplay): its front buffer goes to a file
// beside launch.bin, and the next instance finds it as a surface at AvGetSavedDataAddress.
void SavePersistedDisplay(uint32_t common, uint32_t format, uint32_t size, const void* pixels, uint32_t bytes);
uint32_t SavedDataAddress();
void SetSavedDataAddress(uint32_t surface);
// A relaunch hands over without a gap: the new instance's window opens once it has presented, then it signals this
// event and the old instance, waiting in Relaunch with its window still up, exits.
std::wstring HandoverEvent(unsigned long process);
inline std::atomic<bool> g_relaunching{false};

using KernelFn = void (*)(X86Context& ctx, uint8_t* base);
void RegisterExport(uint32_t ordinal, const char* name, KernelFn fn);
uint32_t RegisterData(uint32_t ordinal, const char* name, uint32_t size);  // allocates kernel data, returns address
uint32_t DataAddress(uint32_t ordinal);
const char* ExportName(uint32_t ordinal);
bool HasExport(uint32_t ordinal);       // implemented as a function or data
const char* OrdinalName(uint32_t ordinal);  // public name, "?" past the table

// guest kernel variables updated by the host
extern uint32_t g_tick_count_va;
extern uint32_t g_launch_data_page_va;

}  // namespace kernel
