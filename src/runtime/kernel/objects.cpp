#include <algorithm>
#include <chrono>
#include <map>
#include <queue>
#include <unordered_set>

#include "core/loadtrace.h"
#include "core/serial.h"
#include "kernel/kernel.h"

namespace kernel {

namespace {

std::mutex g_dispatch;
std::condition_variable g_cv;

std::mutex g_handles_lock;
std::unordered_map<uint32_t, ObjectRef> g_handles;
uint32_t g_next_handle = 0x1000;

std::mutex g_ptr_lock;
struct PtrEntry {
    ObjectRef obj;
    uint32_t serial;
};
std::unordered_map<uint32_t, PtrEntry> g_by_ptr;
uint32_t g_serial = 1;
constexpr uint32_t kStamp = 0x4A424F4Bu;  // written into WaitListHead.Blink of objects the host tracks

std::mutex g_names_lock;
std::unordered_map<std::string, std::weak_ptr<Object>> g_names;

}  // namespace

std::mutex& DispatchLock() { return g_dispatch; }
void SignalChanged() { g_cv.notify_all(); }

uint32_t NewHandle(ObjectRef obj) {
    obj->handles++;
    std::lock_guard<std::mutex> lock(g_handles_lock);
    uint32_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = std::move(obj);
    return h;
}

// no handle and no reference left: an owned body leaves g_by_ptr and goes back to the system heap, and with it the
// table's hold on the object. Under the dispatcher lock, which SetSignal writes the body under
static void ReleaseIfUnheld(const ObjectRef& obj) {
    if (!obj->owned_body || obj->handles > 0 || obj->refs > 0) return;
    uint32_t body;
    {
        std::lock_guard<std::mutex> dispatch(g_dispatch);
        std::lock_guard<std::mutex> lock(g_ptr_lock);
        if (!obj->owned_body || obj->handles > 0 || obj->refs > 0) return;
        body = obj->guest;
        obj->guest = 0;
        obj->owned_body = false;
        // the body rebuilt as another object (FromPointer, the title reinitialised it) is still in use
        auto it = g_by_ptr.find(body);
        if (it == g_by_ptr.end() || it->second.obj != obj) return;
        g_by_ptr.erase(it);
    }
    mem::FreeSystem(body);
}

ObjectRef FromHandle(uint32_t handle) {
    if (handle == 0xFFFFFFFE) return CurrentRef();  // NtCurrentThread pseudo handle
    std::lock_guard<std::mutex> lock(g_handles_lock);
    auto it = g_handles.find(handle);
    return it == g_handles.end() ? nullptr : it->second;
}

bool CloseHandle(uint32_t handle) {
    ObjectRef obj;
    {
        std::lock_guard<std::mutex> lock(g_handles_lock);
        auto it = g_handles.find(handle);
        if (it == g_handles.end()) return false;
        obj = std::move(it->second);
        g_handles.erase(it);
    }
    if (--obj->handles <= 0) ReleaseIfUnheld(obj);
    return true;
}

void Reference(const ObjectRef& obj) { obj->refs++; }

void Dereference(const ObjectRef& obj) {
    if (--obj->refs <= 0) ReleaseIfUnheld(obj);
}

ObjectRef BoundAt(uint32_t guest) {
    std::lock_guard<std::mutex> lock(g_ptr_lock);
    auto it = g_by_ptr.find(guest);
    return it == g_by_ptr.end() ? nullptr : it->second.obj;
}

uint32_t DuplicateHandle(uint32_t handle) {
    ObjectRef o = FromHandle(handle);
    return o ? NewHandle(o) : 0;
}

// serial in WaitListHead.Flink, stamp in Blink
static void Stamp(uint32_t guest, uint32_t serial) {
    W32(guest + 8, serial);
    W32(guest + 12, kStamp);
}

void Bind(ObjectRef obj, uint32_t guest, bool owned) {
    obj->guest = guest;
    obj->owned_body = owned;
    std::lock_guard<std::mutex> lock(g_ptr_lock);
    uint32_t serial = g_serial++;
    g_by_ptr[guest] = {obj, serial};
    Stamp(guest, serial);
}

ObjectRef FromPointer(uint32_t guest) {
    if (!guest) return nullptr;
    std::lock_guard<std::mutex> lock(g_ptr_lock);
    auto it = g_by_ptr.find(guest);
    if (it != g_by_ptr.end() && R32(guest + 12) == kStamp && R32(guest + 8) == it->second.serial) return it->second.obj;
    // first sight, or the guest reinitialised the structure: build from the header
    uint8_t type = G<uint8_t>(guest);
    int32_t state = int32_t(R32(guest + 4));
    ObjectRef o;
    switch (type) {
        case 0:
        case 1:
            o = std::make_shared<Object>(ObjType::Event);
            o->notification = type == 0;
            o->signal = state;
            break;
        case 2:
            o = std::make_shared<Object>(ObjType::Mutant);
            o->signal = state;
            break;
        case 5:
            o = std::make_shared<Object>(ObjType::Semaphore);
            o->signal = state;
            o->limit = int32_t(R32(guest + 0x10));
            break;
        case 8:
        case 9:
            o = std::make_shared<Object>(ObjType::Timer);
            o->notification = type == 8;
            o->signal = state;
            break;
        case 6:
            if (it != g_by_ptr.end()) return it->second.obj;  // threads keep their object
            o = std::make_shared<Object>(ObjType::Other);
            break;
        default:
            LOGW("objects: unknown dispatcher type %u at %08X", type, guest);
            if (Current()) LogGuestStack(*Current()->ctx, 64);
            o = std::make_shared<Object>(ObjType::Event);
            o->notification = true;
            o->signal = state;
            break;
    }
    o->guest = guest;
    uint32_t serial = g_serial++;
    g_by_ptr[guest] = {o, serial};
    Stamp(guest, serial);
    return o;
}

ObjectRef FindNamed(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_names_lock);
    auto it = g_names.find(name);
    return it == g_names.end() ? nullptr : it->second.lock();
}

void AddNamed(const std::string& name, ObjectRef obj) {
    std::lock_guard<std::mutex> lock(g_names_lock);
    obj->name = name;
    g_names[name] = obj;
}

ObjectCounts CountObjects() {
    ObjectCounts c{};
    {
        std::lock_guard<std::mutex> lock(g_handles_lock);
        c.handles = g_handles.size();
    }
    {
        std::lock_guard<std::mutex> lock(g_ptr_lock);
        c.by_pointer = g_by_ptr.size();
    }
    std::lock_guard<std::mutex> lock(g_names_lock);
    c.names = g_names.size();
    for (const auto& [n, w] : g_names) c.names_dead += w.expired();
    return c;
}

void SetSignal(Object& o, int32_t v) {
    o.signal = v;
    if (o.guest) W32(o.guest + 4, uint32_t(v));
}

static uint32_t Me() {
    Thread* t = Current();
    return t ? t->ethread : 1;
}

static bool Satisfied(Object& o, uint32_t me) {
    if (o.type == ObjType::Mutant) return o.signal > 0 || o.owner == me;
    return o.signal > 0;
}

static void Consume(Object& o, uint32_t me) {
    switch (o.type) {
        case ObjType::Event:
        case ObjType::Timer:
            if (!o.notification) SetSignal(o, 0);
            break;
        case ObjType::Semaphore:
            SetSignal(o, o.signal - 1);
            break;
        case ObjType::Mutant:
            if (o.owner == me) {
                o.recursion++;
            } else {
                o.owner = me;
                o.recursion = 1;
                SetSignal(o, 0);
            }
            break;
        default:
            break;
    }
}

int64_t Now100ns() {
    using namespace std::chrono;
    // 1601 to 1970 in 100 ns units
    auto t = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    return t / 100 + 116444736000000000ll;
}

int64_t ToDeadline(int64_t due) {
    using namespace std::chrono;
    int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    if (due < 0) return now + (-due) * 100;  // negative due is relative, positive is absolute system time
    int64_t rel = due - Now100ns();
    return now + std::max<int64_t>(rel, 0) * 100;
}

static uint32_t WaitFor(const std::vector<ObjectRef>& objs, bool wait_all, int64_t timeout, bool alertable) {
    using namespace std::chrono;
    Thread* self = Current();
    uint32_t me = Me();
    bool infinite = timeout == INT64_MAX;
    int64_t deadline = infinite ? 0 : ToDeadline(timeout);
    std::unique_lock<std::mutex> lock(g_dispatch);
    for (;;) {
        if (wait_all) {
            bool all = std::all_of(objs.begin(), objs.end(), [&](const ObjectRef& o) { return o && Satisfied(*o, me); });
            if (all) {
                for (auto& o : objs) Consume(*o, me);
                return kWait0;
            }
        } else {
            for (size_t i = 0; i < objs.size(); i++)
                if (objs[i] && Satisfied(*objs[i], me)) {
                    Consume(*objs[i], me);
                    return kWait0 + uint32_t(i);
                }
        }
        if (alertable && self) {
            bool pending;
            {
                std::lock_guard<std::mutex> al(self->apc_lock);
                pending = !self->apcs.empty();
            }
            if (pending) {
                lock.unlock();
                RunApcs(*self);
                return kUserApc;
            }
        }
        if (!infinite) {
            int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
            if (now >= deadline) return kTimeout;
            // bounded so alertable waits notice new APCs
            g_cv.wait_for(lock, nanoseconds(std::min<int64_t>(deadline - now, 50000000)));
        } else {
            g_cv.wait_for(lock, milliseconds(50));
        }
    }
}

uint32_t Wait(const std::vector<ObjectRef>& objs, bool wait_all, int64_t timeout, bool alertable) {
    loadtrace::Scope trace(loadtrace::kWait, loadtrace::kKinds, true);
    ParkScope park(objs.size() == 1 ? "wait" : wait_all ? "wait all" : "wait any");
    FlushPendingIo();  // the waiter's own reads complete now rather than a moment later
    SuspendPoint();
    uint32_t r = WaitFor(objs, wait_all, timeout, alertable);
    SuspendPoint();
    return r;
}

int32_t SetEvent(Object& o) {
    std::lock_guard<std::mutex> lock(g_dispatch);
    int32_t old = o.signal;
    SetSignal(o, 1);
    g_cv.notify_all();
    return old;
}

int32_t ResetEvent(Object& o) {
    std::lock_guard<std::mutex> lock(g_dispatch);
    int32_t old = o.signal;
    SetSignal(o, 0);
    return old;
}

int32_t PulseEvent(Object& o) {
    // waiters already blocked cannot be told apart here, so a pulse behaves like set for one pass
    std::lock_guard<std::mutex> lock(g_dispatch);
    int32_t old = o.signal;
    SetSignal(o, 1);
    g_cv.notify_all();
    return old;
}

int32_t ReleaseSemaphore(Object& o, int32_t count, uint32_t& status) {
    std::lock_guard<std::mutex> lock(g_dispatch);
    int32_t old = o.signal;
    if (o.limit && old + count > o.limit) {
        status = kSemaphoreLimitExceeded;
        return old;
    }
    SetSignal(o, old + count);
    status = kSuccess;
    g_cv.notify_all();
    return old;
}

int32_t ReleaseMutant(Object& o, uint32_t& status) {
    std::lock_guard<std::mutex> lock(g_dispatch);
    uint32_t me = Me();
    if (o.owner != me) {
        status = kMutantNotOwned;
        return o.signal;
    }
    int32_t old = o.signal;
    if (--o.recursion == 0) {
        o.owner = 0;
        SetSignal(o, 1);
        g_cv.notify_all();
    }
    status = kSuccess;
    return old;
}

// timers and DPCs

namespace {

struct TimerEntry {
    int64_t deadline;
    uint64_t seq;
    ObjectRef timer;
    int32_t period_ms;
    uint32_t dpc;
    std::weak_ptr<Thread> apc_thread;
    uint32_t apc_routine, apc_context;
    bool operator>(const TimerEntry& o) const { return deadline > o.deadline; }
};

std::mutex g_timer_lock;
std::condition_variable g_timer_cv;
std::priority_queue<TimerEntry, std::vector<TimerEntry>, std::greater<TimerEntry>> g_timers;
std::unordered_map<Object*, uint64_t> g_timer_seq;  // latest arm per timer, older entries are stale
uint64_t g_seq = 1;
bool g_timer_thread = false;

std::mutex g_dpc_lock;
std::condition_variable g_dpc_cv;
std::deque<std::array<uint32_t, 3>> g_dpcs;
bool g_dpc_thread = false;

}  // namespace

void RunDpcs(X86Context& ctx) {
    for (;;) {
        std::array<uint32_t, 3> d;
        {
            std::unique_lock<std::mutex> lock(g_dpc_lock);
            g_dpc_cv.wait(lock, [] { return !g_dpcs.empty(); });
            d = g_dpcs.front();
            g_dpcs.pop_front();
        }
        uint32_t dpc = d[0];
        G<uint8_t>(dpc + 2) = 0;  // Inserted
        uint32_t routine = R32(dpc + 0x0C), context = R32(dpc + 0x10);  // KDPC.DeferredRoutine and DeferredContext
        if (!routine) continue;
        GuestGateHold gate;
        DispatchLevel at;
        CallGuest(ctx, routine, {dpc, context, d[1], d[2]});
    }
}

void QueueDpc(uint32_t dpc, uint32_t arg1, uint32_t arg2) {
    std::lock_guard<std::mutex> lock(g_dpc_lock);
    W32(dpc + 0x14, arg1);  // KDPC.SystemArgument1 and 2
    W32(dpc + 0x18, arg2);
    g_dpcs.push_back({dpc, arg1, arg2});
    g_dpc_cv.notify_one();
    if (!g_dpc_thread) {
        g_dpc_thread = true;
        StartHostThread("dpc", [](X86Context& ctx) { RunDpcs(ctx); });
    }
}

static void TimerLoop() {
    using namespace std::chrono;
    std::unique_lock<std::mutex> lock(g_timer_lock);
    for (;;) {
        if (g_timers.empty()) {
            g_timer_cv.wait(lock);
            continue;
        }
        int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
        TimerEntry e = g_timers.top();
        if (e.deadline > now) {
            g_timer_cv.wait_for(lock, nanoseconds(e.deadline - now));
            continue;
        }
        g_timers.pop();
        auto it = g_timer_seq.find(e.timer.get());
        if (it == g_timer_seq.end() || it->second != e.seq) continue;
        {
            std::lock_guard<std::mutex> dl(g_dispatch);
            SetSignal(*e.timer, 1);
            g_cv.notify_all();
        }
        if (e.dpc) QueueDpc(e.dpc, uint32_t(Now100ns()), uint32_t(Now100ns() >> 32));
        if (auto t = e.apc_thread.lock(); t && e.apc_routine)
            QueueApc(*t, e.apc_routine, e.apc_context, uint32_t(Now100ns()), uint32_t(Now100ns() >> 32));
        if (e.period_ms > 0) {
            e.deadline += int64_t(e.period_ms) * 1000000;
            g_timers.push(e);
        } else {
            g_timer_seq.erase(e.timer.get());
        }
    }
}

void SetTimer(ObjectRef timer, int64_t due, int32_t period_ms, uint32_t dpc, std::shared_ptr<Thread> apc_thread,
              uint32_t apc_routine, uint32_t apc_context) {
    std::lock_guard<std::mutex> lock(g_timer_lock);
    if (!g_timer_thread) {
        g_timer_thread = true;
        std::thread(TimerLoop).detach();
    }
    {
        std::lock_guard<std::mutex> dl(g_dispatch);
        SetSignal(*timer, 0);
    }
    uint64_t seq = g_seq++;
    g_timer_seq[timer.get()] = seq;
    g_timers.push({ToDeadline(due), seq, timer, period_ms, dpc, apc_thread, apc_routine, apc_context});
    g_timer_cv.notify_all();
}

bool CancelTimer(Object& timer) {
    std::lock_guard<std::mutex> lock(g_timer_lock);
    return g_timer_seq.erase(&timer) != 0;
}

}  // namespace kernel

namespace kernel {

namespace {
bool IsHostThread(const Object& o) {
    return o.type == ObjType::Thread && !static_cast<const Thread&>(o).host_name.empty();
}
}  // namespace

void SaveObjects(serial::Writer& w) {
    std::unordered_map<uint32_t, ObjectRef> handles;
    uint32_t next_handle;
    std::unordered_map<uint32_t, PtrEntry> by_ptr;
    uint32_t serial;
    std::vector<std::pair<std::string, ObjectRef>> names;
    {
        std::lock_guard<std::mutex> lock(g_handles_lock);
        handles = g_handles;
        next_handle = g_next_handle;
    }
    {
        std::lock_guard<std::mutex> lock(g_ptr_lock);
        by_ptr = g_by_ptr;
        serial = g_serial;
    }
    {
        std::lock_guard<std::mutex> lock(g_names_lock);
        for (auto& [n, wk] : g_names)
            if (ObjectRef o = wk.lock()) names.emplace_back(n, o);
    }
    std::vector<TimerEntry> timers;
    std::unordered_map<Object*, uint64_t> timer_seq;
    uint64_t seq;
    int64_t now;
    {
        using namespace std::chrono;
        std::lock_guard<std::mutex> lock(g_timer_lock);
        now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
        for (auto q = g_timers; !q.empty(); q.pop()) timers.push_back(q.top());
        timer_seq = g_timer_seq;
        seq = g_seq;
    }
    // every object reached, once, numbered in the order met; the host threads' are left out
    std::unordered_map<const Object*, uint32_t> ids;
    std::vector<ObjectRef> all;
    auto add = [&](const ObjectRef& o) {
        if (o && !IsHostThread(*o) && ids.emplace(o.get(), uint32_t(all.size())).second) all.push_back(o);
    };
    for (auto& [h, o] : handles) add(o);
    for (auto& [p, e] : by_ptr) add(e.obj);
    for (auto& [n, o] : names) add(o);
    for (auto& t : timers) add(t.timer);
    std::unordered_set<uint32_t> live_ids;
    for (auto& t : Threads()) live_ids.insert(t->id);
    w.Tag("OBJ1");
    w.Pod(uint32_t(all.size()));
    {
        std::lock_guard<std::mutex> lock(g_dispatch);
        for (const ObjectRef& o : all) {
            w.Pod(o->SavedKind());
            w.Pod(o->type);
            w.Pod(o->guest);
            w.Pod(o->signal);
            w.Pod(o->limit);
            w.Pod(o->notification);
            w.Pod(o->owner);
            w.Pod(o->recursion);
            w.Str(o->name);
            w.Pod(o->handles.load());
            w.Pod(o->refs.load());
            w.Pod(o->owned_body);
            if (o->SavedKind() == 1) {
                const auto& t = static_cast<const Thread&>(*o);
                w.Pod(uint8_t(live_ids.count(t.id) != 0));  // running, or one that has exited and kept its object
                w.Pod(t.id);
                w.Pod(t.start);
                w.Pod(t.kpcr);
                w.Pod(t.ethread);
                w.Pod(t.stack_top);
            }
        }
    }
    for (const ObjectRef& o : all) o->SaveMore(w);
    auto id = [&](const ObjectRef& o) { return o && ids.count(o.get()) ? ids[o.get()] : ~0u; };
    w.Tag("HNDL");
    w.Pod(uint32_t(handles.size()));
    for (auto& [h, o] : handles) w.Pod(h), w.Pod(id(o));
    w.Pod(next_handle);
    uint32_t n = 0;
    for (auto& [p, e] : by_ptr) n += ids.count(e.obj.get()) != 0;
    w.Pod(n);
    for (auto& [p, e] : by_ptr)
        if (ids.count(e.obj.get())) w.Pod(p), w.Pod(id(e.obj)), w.Pod(e.serial);
    w.Pod(serial);
    w.Pod(uint32_t(names.size()));
    for (auto& [nm, o] : names) w.Str(nm), w.Pod(id(o));
    w.Tag("TIME");
    w.Pod(uint32_t(timers.size()));
    for (const TimerEntry& t : timers) {
        auto th = t.apc_thread.lock();
        w.Pod(id(t.timer));
        w.Pod(t.deadline - now);
        w.Pod(t.seq);
        w.Pod(t.period_ms);
        w.Pod(t.dpc);
        w.Pod(th && th->host_name.empty() ? th->id : 0u);
        w.Pod(t.apc_routine);
        w.Pod(t.apc_context);
    }
    n = 0;
    for (auto& [o, sq] : timer_seq) n += ids.count(o) != 0;
    w.Pod(n);
    for (auto& [o, sq] : timer_seq)
        if (ids.count(o)) w.Pod(ids[o]), w.Pod(sq);
    w.Pod(seq);
    {
        std::lock_guard<std::mutex> lock(g_dpc_lock);
        w.Pod(uint32_t(g_dpcs.size()));
        for (auto& d : g_dpcs) w.Pod(d);
    }
    auto threads = Threads();
    w.Pod(uint32_t(threads.size()));
    for (auto& t : threads) {
        std::lock_guard<std::mutex> lock(t->apc_lock);
        w.Pod(t->id);
        w.Pod(uint32_t(t->apcs.size()));
        for (auto& a : t->apcs) w.Pod(a);
    }
}

bool LoadObjects(serial::Reader& r) {
    if (!r.Tag("OBJ1")) return false;
    std::unordered_map<uint32_t, ThreadRef> live;
    for (auto& t : Threads()) live[t->id] = t;
    struct Fields {
        uint8_t kind;
        ObjType type;
        uint32_t guest;
        int32_t signal, limit;
        bool notification;
        uint32_t owner, recursion;
        std::string name;
        int32_t handles, refs;
        bool owned_body;
    };
    const uint32_t count = r.Pod<uint32_t>();
    if (count > 1000000) r.Fail("object count out of range");
    std::vector<Fields> fields(r.ok() ? count : 0);
    std::vector<ObjectRef> objs(fields.size());
    for (uint32_t i = 0; i < fields.size() && r.ok(); i++) {
        Fields& f = fields[i];
        r.Pod(f.kind);
        r.Pod(f.type);
        r.Pod(f.guest);
        r.Pod(f.signal);
        r.Pod(f.limit);
        r.Pod(f.notification);
        r.Pod(f.owner);
        r.Pod(f.recursion);
        f.name = r.Str();
        r.Pod(f.handles);
        r.Pod(f.refs);
        r.Pod(f.owned_body);
        if (f.kind == 1) {
            const bool running = r.Pod<uint8_t>();
            const uint32_t tid = r.Pod<uint32_t>(), start = r.Pod<uint32_t>(), kpcr = r.Pod<uint32_t>(),
                           ethread = r.Pod<uint32_t>(), top = r.Pod<uint32_t>();
            if (!running) {
                // exited: its object alone, signalled as the fields say
                auto t = std::make_shared<Thread>();
                t->id = tid;
                t->start = start;
                t->kpcr = kpcr;
                t->ethread = ethread;
                t->stack_top = top;
                objs[i] = t;
                continue;
            }
            auto it = live.find(tid);
            if (it == live.end() || it->second->start != start || it->second->kpcr != kpcr ||
                it->second->ethread != ethread || it->second->stack_top != top) {
                r.Fail("the game's threads are not the ones the state was saved with");
                return false;
            }
            objs[i] = it->second;
        } else if (f.kind == 0) {
            objs[i] = std::make_shared<Object>(f.type);
        } else if (f.kind != 2 && f.kind != 3) {
            r.Fail("unknown object kind");
            return false;
        }
    }
    for (uint32_t i = 0; i < fields.size() && r.ok(); i++)
        if (fields[i].kind == 2 || fields[i].kind == 3) objs[i] = LoadFileObject(fields[i].kind, r);
    auto obj = [&](uint32_t id) -> ObjectRef {
        if (id == ~0u) return nullptr;
        if (id >= objs.size()) {
            r.Fail("object number out of range");
            return nullptr;
        }
        return objs[id];
    };
    std::unordered_map<uint32_t, ObjectRef> handles;
    std::unordered_map<uint32_t, PtrEntry> by_ptr;
    std::unordered_map<std::string, std::weak_ptr<Object>> names;
    r.Tag("HNDL");
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
        uint32_t h = r.Pod<uint32_t>();
        handles[h] = obj(r.Pod<uint32_t>());
    }
    const uint32_t next_handle = r.Pod<uint32_t>();
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
        uint32_t p = r.Pod<uint32_t>();
        ObjectRef o = obj(r.Pod<uint32_t>());
        by_ptr[p] = {o, r.Pod<uint32_t>()};
    }
    const uint32_t serial = r.Pod<uint32_t>();
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
        std::string nm = r.Str();
        names[nm] = obj(r.Pod<uint32_t>());
    }
    r.Tag("TIME");
    struct TimerSaved {
        uint32_t id;
        int64_t left;
        uint64_t seq;
        int32_t period;
        uint32_t dpc, thread, routine, context;
    };
    std::vector<TimerSaved> timers(r.Pod<uint32_t>());
    if (timers.size() > 100000) r.Fail("timer count out of range");
    for (auto& t : timers) {
        if (!r.ok()) break;
        r.Pod(t.id), r.Pod(t.left), r.Pod(t.seq), r.Pod(t.period), r.Pod(t.dpc), r.Pod(t.thread), r.Pod(t.routine),
            r.Pod(t.context);
    }
    std::vector<std::pair<uint32_t, uint64_t>> seqs(r.ok() ? r.Pod<uint32_t>() : 0);
    for (auto& [id, sq] : seqs) {
        if (!r.ok()) break;
        r.Pod(id), r.Pod(sq);
    }
    const uint64_t seq = r.Pod<uint64_t>();
    std::deque<std::array<uint32_t, 3>> dpcs;
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) dpcs.push_back(r.Pod<std::array<uint32_t, 3>>());
    std::vector<std::pair<ThreadRef, std::deque<std::array<uint32_t, 4>>>> apcs;
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
        uint32_t tid = r.Pod<uint32_t>();
        std::deque<std::array<uint32_t, 4>> q;
        for (uint32_t m = r.Pod<uint32_t>(), k = 0; k < m && r.ok(); k++) q.push_back(r.Pod<std::array<uint32_t, 4>>());
        if (auto it = live.find(tid); it != live.end()) apcs.emplace_back(it->second, std::move(q));
    }
    for (auto& t : timers) obj(t.id);
    for (auto& [id, sq] : seqs) obj(id);
    for (auto& o : objs)
        if (!o) r.Fail(r.ok() ? "an object could not be built again" : r.error());
    if (!r.ok()) return false;

    // all read: in place from here
    {
        std::lock_guard<std::mutex> lock(g_dispatch);
        for (size_t i = 0; i < objs.size(); i++) {
            Object& o = *objs[i];
            const Fields& f = fields[i];
            o.guest = f.guest;
            o.signal = f.signal;
            o.limit = f.limit;
            o.notification = f.notification;
            o.owner = f.owner;
            o.recursion = f.recursion;
            o.name = f.name;
            o.handles = f.handles;
            o.refs = f.refs;
            o.owned_body = f.owned_body;
        }
        g_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(g_handles_lock);
        g_handles = std::move(handles);
        g_next_handle = next_handle;
    }
    {
        // the host threads keep their places
        std::lock_guard<std::mutex> lock(g_ptr_lock);
        for (auto& [p, e] : g_by_ptr)
            if (e.obj && IsHostThread(*e.obj)) by_ptr[p] = e;
        g_by_ptr = std::move(by_ptr);
        g_serial = std::max(serial, g_serial);
    }
    {
        std::lock_guard<std::mutex> lock(g_names_lock);
        g_names = std::move(names);
    }
    {
        using namespace std::chrono;
        std::lock_guard<std::mutex> lock(g_timer_lock);
        if (!timers.empty() && !g_timer_thread) {
            g_timer_thread = true;
            std::thread(TimerLoop).detach();
        }
        int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
        decltype(g_timers) q;
        for (const TimerSaved& t : timers) {
            std::shared_ptr<Thread> th;
            if (auto it = live.find(t.thread); t.thread && it != live.end()) th = it->second;
            q.push({now + t.left, t.seq, objs[t.id], t.period, t.dpc, th, t.routine, t.context});
        }
        g_timers = std::move(q);
        g_timer_seq.clear();
        for (auto& [id, sq] : seqs) g_timer_seq[objs[id].get()] = sq;
        g_seq = seq;
        g_timer_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(g_dpc_lock);
        g_dpcs = std::move(dpcs);
        if (!g_dpcs.empty() && !g_dpc_thread) {
            g_dpc_thread = true;
            StartHostThread("dpc", [](X86Context& ctx) { RunDpcs(ctx); });
        }
        g_dpc_cv.notify_one();
    }
    for (auto& [t, q] : apcs) {
        std::lock_guard<std::mutex> lock(t->apc_lock);
        t->apcs = std::move(q);
    }
    return true;
}

}  // namespace kernel
