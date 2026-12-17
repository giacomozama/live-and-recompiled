#include "kernel/memory.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "core/loadtrace.h"
#include "core/log.h"
#include "core/serial.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <cstdio>
#else
#include <sys/syscall.h>
#endif
#endif

namespace mem {

static uint8_t* g_base = nullptr;
static std::recursive_mutex g_lock;

uint8_t* Base() { return g_base; }

// physical memory shows at 0x80000000 and again at 0xF0000000 (write combined view)
static bool InPhysical(uint32_t va) {
    return (va >= kContiguousBase && va < kContiguousBase + kPhysicalSize) ||
           (va >= kWriteCombineBase && va < kWriteCombineBase + kPhysicalSize);
}

bool Init() {
    const uint64_t size = 1ull << 32;
#ifdef _WIN32
    HANDLE ram = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kPhysicalSize, nullptr);
    // a fixed base keeps crash dumps comparable between runs
    for (uint64_t hint : {0x100000000ull, 0x200000000ull, 0x300000000ull, 0ull}) {
        uint8_t* b = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), size, MEM_RESERVE, PAGE_NOACCESS));
        if (!b) continue;
        VirtualFree(b, 0, MEM_RELEASE);
        // reserve around the two physical windows, then map the same memory into both
        const uint64_t cuts[][2] = {{0, kContiguousBase},
                                    {kContiguousBase + kPhysicalSize, kWriteCombineBase},
                                    {kWriteCombineBase + kPhysicalSize, size}};
        bool ok = ram != nullptr;
        for (auto& c : cuts)
            ok = ok && VirtualAlloc(b + c[0], size_t(c[1] - c[0]), MEM_RESERVE, PAGE_NOACCESS) == b + c[0];
        ok = ok && MapViewOfFileEx(ram, FILE_MAP_ALL_ACCESS, 0, 0, kPhysicalSize, b + kContiguousBase) == b + kContiguousBase;
        ok = ok && MapViewOfFileEx(ram, FILE_MAP_ALL_ACCESS, 0, 0, kPhysicalSize, b + kWriteCombineBase) == b + kWriteCombineBase;
        if (ok) {
            g_base = b;
            break;
        }
        for (auto& c : cuts) VirtualFree(b + c[0], 0, MEM_RELEASE);
        UnmapViewOfFile(b + kContiguousBase);
        UnmapViewOfFile(b + kWriteCombineBase);
    }
    // guest library code that pokes the NV2A register window directly (Conker's device init does) reads
    // and writes back registers; commit the window as scratch rather than faulting
    if (g_base) VirtualAlloc(g_base + kGpuRegisterBase, kGpuRegisterSize, MEM_COMMIT, PAGE_READWRITE);
    // the XACT audio engine polls MCPX APU registers the same way
    if (g_base) VirtualAlloc(g_base + kApuRegisterBase, kApuRegisterSize, MEM_COMMIT, PAGE_READWRITE);
#elif defined(__APPLE__)
    // macOS: no memfd, and Apple Silicon's pages are 16 KB, larger than the guest's 4 KB, so protections can't follow
    // the guest's commits. The whole space is mapped readable and writable up front (anonymous memory is only backed
    // when touched) and Commit/Decommit keep the bookkeeping alone. Physical memory is a POSIX shared memory object,
    // unlinked at once, mapped at both of its windows
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    g_base = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    int fd = -1;
    if (g_base) {
        char name[64];
        std::snprintf(name, sizeof name, "/lar-ram-%d", int(getpid()));
        shm_unlink(name);
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) shm_unlink(name);
    }
    if (fd < 0 || ftruncate(fd, kPhysicalSize) ||
        mmap(g_base + kContiguousBase, kPhysicalSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(g_base + kWriteCombineBase, kPhysicalSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
        g_base = nullptr;
    if (fd >= 0) close(fd);
#else
    void* p = mmap(reinterpret_cast<void*>(0x100000000ull), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_base = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    // Bionic declares memfd_create from API 30, the kernel has had it since 3.17
    int fd = g_base ? int(syscall(__NR_memfd_create, "ram", 0)) : -1;
    if (fd < 0 || ftruncate(fd, kPhysicalSize) ||
        mmap(g_base + kContiguousBase, kPhysicalSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(g_base + kWriteCombineBase, kPhysicalSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
        g_base = nullptr;
    // guest library code that pokes the NV2A register window directly (Conker's device init does) reads
    // and writes back registers; back the window with scratch rather than faulting
    if (g_base) mmap(g_base + kGpuRegisterBase, kGpuRegisterSize, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    // the XACT audio engine polls MCPX APU registers the same way
    if (g_base) mmap(g_base + kApuRegisterBase, kApuRegisterSize, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
#endif
    if (!g_base) {
        LOGE("memory: could not reserve the 4 GB guest space");
        return false;
    }
    LOGI("memory: guest space at %p", static_cast<void*>(g_base));
    return true;
}

// page commit map, one byte per 4 KB page
static std::vector<uint8_t> g_committed(0x100000, 0);

#ifndef _WIN32
// the host's page, which the protection changes go by: 4 KB, or 16 KB on some ARM systems (Android 15's large page
// devices), where a guest page shares its host page with three others
uint64_t HostPage() {
    static const uint64_t page = std::max<uint64_t>(uint64_t(sysconf(_SC_PAGESIZE)), kPage);
    return page;
}
#endif

bool Commit(uint32_t va, uint32_t size) {
    if (!size || InPhysical(va)) return true;
    uint32_t first = va & ~(kPage - 1);
    uint64_t end = (uint64_t(va) + size + kPage - 1) & ~uint64_t(kPage - 1);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
#ifdef _WIN32
    if (!VirtualAlloc(g_base + first, size_t(end - first), MEM_COMMIT, PAGE_READWRITE)) {
        LOGE("memory: commit %08X+%X failed", first, uint32_t(end - first));
        return false;
    }
#elif defined(__APPLE__)
    // already mapped readable and writable (Init); decommitted pages were zeroed
#else
    // the host pages around the guest ones: their neighbours open too, which only matters to a guest that faults on
    // purpose, which the Xbox's never do
    uint64_t hp = HostPage(), hfirst = first & ~(hp - 1), hend = (end + hp - 1) & ~(hp - 1);
    if (mprotect(g_base + hfirst, size_t(hend - hfirst), PROT_READ | PROT_WRITE)) {
        LOGE("memory: commit %08X+%X failed", first, uint32_t(end - first));
        return false;
    }
#endif
    for (uint64_t p = first; p < end; p += kPage) g_committed[size_t(p >> 12)] = 1;
    return true;
}

void Decommit(uint32_t va, uint32_t size) {
    if (InPhysical(va)) return;
    uint32_t first = va & ~(kPage - 1);
    uint64_t end = (uint64_t(va) + size + kPage - 1) & ~uint64_t(kPage - 1);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
#ifdef _WIN32
    VirtualFree(g_base + first, size_t(end - first), MEM_DECOMMIT);
#elif defined(__APPLE__)
    // zeroed as a fresh commit would be, page by page where it was committed; whole host pages inside are handed back
    for (uint64_t p = first; p < end; p += kPage)
        if (g_committed[size_t(p >> 12)]) std::memset(g_base + p, 0, kPage);
    {
        const uint64_t host = uint64_t(getpagesize());
        const uint64_t lo = (uint64_t(first) + host - 1) & ~(host - 1), hi = end & ~(host - 1);
        if (hi > lo) madvise(g_base + lo, size_t(hi - lo), MADV_FREE);
    }
#else
    for (uint64_t p = first; p < end; p += kPage) g_committed[size_t(p >> 12)] = 0;
    // only the host pages none of whose guest pages is still committed
    uint64_t hp = HostPage();
    for (uint64_t h = first & ~(hp - 1); h < end; h += hp) {
        bool used = false;
        for (uint64_t p = h; p < h + hp && !used; p += kPage) used = g_committed[size_t(p >> 12)] != 0;
        if (used) continue;
        madvise(g_base + h, size_t(hp), MADV_DONTNEED);
        mprotect(g_base + h, size_t(hp), PROT_NONE);
    }
    return;
#endif
    for (uint64_t p = first; p < end; p += kPage) g_committed[size_t(p >> 12)] = 0;
}

bool IsCommitted(uint32_t va) { return InPhysical(va) || g_committed[va >> 12] != 0; }

// first fit allocator over a guest range
class Ranges {
public:
    void Init(uint32_t start, uint32_t size) { free_[start] = size; }

    void Remove(uint32_t start, uint32_t size) {
        // carve a fixed range out of the free list: the one free piece that can hold it starts at or below it (the
        // pieces don't overlap), found by search rather than a walk that grew with every piece the heap was cut into
        auto it = free_.upper_bound(start);
        if (it == free_.begin()) return;
        --it;
        uint32_t fs = it->first, fz = it->second;
        if (uint64_t(start) + size > uint64_t(fs) + fz) return;
        free_.erase(it);
        if (start > fs) free_[fs] = start - fs;
        if (uint64_t(start) + size < uint64_t(fs) + fz) free_[start + size] = uint32_t(uint64_t(fs) + fz - start - size);
    }

    uint32_t Alloc(uint32_t size, uint32_t align, uint32_t lo, uint32_t hi, bool top_down) {
        if (!align) align = 1;
        if (top_down) {
            for (auto it = free_.rbegin(); it != free_.rend(); ++it) {
                uint64_t fs = it->first, fe = fs + it->second;
                uint64_t e = std::min<uint64_t>(fe, uint64_t(hi) + 1);
                if (e < size) continue;
                uint64_t a = (e - size) & ~uint64_t(align - 1);
                if (a < fs || a < lo) continue;
                Take(uint32_t(a), size);
                return uint32_t(a);
            }
            return 0;
        }
        for (auto& [fs, fz] : free_) {
            uint64_t a = std::max<uint64_t>(fs, lo);
            a = (a + align - 1) & ~uint64_t(align - 1);
            if (a + size <= uint64_t(fs) + fz && a + size - 1 <= hi) {
                Take(uint32_t(a), size);
                return uint32_t(a);
            }
        }
        return 0;
    }

    bool IsFree(uint32_t start, uint32_t size) const {
        auto it = free_.upper_bound(start);
        if (it == free_.begin()) return false;
        --it;
        return uint64_t(start) + size <= uint64_t(it->first) + it->second;
    }

    bool Free(uint32_t a, uint32_t* size_out = nullptr) {
        auto it = used_.find(a);
        if (it == used_.end()) return false;
        uint32_t size = it->second;
        used_.erase(it);
        if (size_out) *size_out = size;
        Release(a, size);
        return true;
    }

    void Release(uint32_t a, uint32_t size) {
        auto n = free_.emplace(a, size).first;
        auto next = std::next(n);
        if (next != free_.end() && n->first + n->second == next->first) {
            n->second += next->second;
            free_.erase(next);
        }
        if (n != free_.begin()) {
            auto prev = std::prev(n);
            if (prev->first + prev->second == n->first) {
                prev->second += n->second;
                free_.erase(n);
            }
        }
    }

    void Forget(uint32_t a) { used_.erase(a); }

    // a block made outside these books' present state (save states): taken again where it is still free
    bool Claim(uint32_t a, uint32_t size) {
        if (used_.count(a)) return true;
        if (!IsFree(a, size)) return false;
        Take(a, size);
        return true;
    }

    uint32_t SizeOf(uint32_t a) const {
        auto it = used_.find(a);
        return it == used_.end() ? 0 : it->second;
    }

    size_t Pieces() const { return free_.size(); }

    void Save(serial::Writer& w) const {
        w.Map(free_);
        w.Map(used_);
    }
    void Load(serial::Reader& r) {
        r.Map(free_);
        r.Map(used_);
    }

    uint64_t Used() const {
        uint64_t n = 0;
        for (auto& u : used_) n += u.second;
        return n;
    }

private:
    void Take(uint32_t a, uint32_t size) {
        Remove(a, size);
        used_[a] = size;
    }
    std::map<uint32_t, uint32_t> free_;
    std::map<uint32_t, uint32_t> used_;
};

static Ranges g_contig, g_system, g_stacks, g_host;
// the host's range in two: AllocHost's below, the named blocks above (AllocHostKeyed)
constexpr uint32_t kKeyedBase = kHostBase + kHostSize / 2, kKeyedSize = kHostSize / 2;
struct Keyed {
    std::string key;
    uint32_t size;
};
static std::map<uint32_t, Keyed> g_keyed;  // by address
static std::map<std::string, uint32_t, std::less<>> g_keyed_at;
static std::map<uint32_t, uint32_t> g_stack_tops;
static bool g_ranges_ready = false;

struct Reservation {
    uint32_t size;
    uint32_t protect;
    std::vector<uint8_t> commit;  // per page
};
static std::map<uint32_t, Reservation> g_reserved;
static Ranges g_user;

static void EnsureRanges() {
    if (g_ranges_ready) return;
    g_ranges_ready = true;
    g_contig.Init(kContiguousBase + kKernelDataSize, kPhysicalSize - kKernelDataSize);
    g_system.Init(kSystemBase, kSystemSize);
    g_stacks.Init(kStackBase, kStackSize);
    g_host.Init(kHostBase, kHostSize / 2);
    g_user.Init(kUserLow, kUserHigh - kUserLow);
    Commit(kKernelDataBase, kKernelDataSize);
}

void ReserveImage(uint32_t base, uint32_t size) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    uint32_t b = base & ~0xFFFFu;
    uint32_t e = (base + size + 0xFFFF) & ~0xFFFFu;
    g_user.Remove(b, e - b);
    Reservation r{e - b, 4, std::vector<uint8_t>((e - b) / kPage, 1)};  // 4 is PAGE_READWRITE
    g_reserved[b] = std::move(r);
    Commit(b, e - b);
}

static Reservation* FindReservation(uint32_t addr, uint32_t* start) {
    auto it = g_reserved.upper_bound(addr);
    if (it == g_reserved.begin()) return nullptr;
    --it;
    if (addr >= it->first + it->second.size) return nullptr;
    *start = it->first;
    return &it->second;
}

uint32_t AllocateVirtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect) {
    loadtrace::Scope trace(loadtrace::kAlloc, loadtrace::kAllocMain);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    if (!size) return 0xC000000D;  // STATUS_INVALID_PARAMETER
    bool reserve = type & kMemReserve;
    bool commit = type & kMemCommit;
    if (!base && commit) reserve = true;
    if (reserve) {
        uint32_t sz = (size + 0xFFFF) & ~0xFFFFu;
        uint32_t a;
        if (base) {
            a = base & ~0xFFFFu;
            sz = ((base + size + 0xFFFF) & ~0xFFFFu) - a;
            if (!g_user.IsFree(a, sz)) return 0xC0000018;  // STATUS_CONFLICTING_ADDRESSES
            g_user.Remove(a, sz);
        } else {
            a = g_user.Alloc(sz, 0x10000, kUserLow, kUserHigh - 1, type & kMemTopDown);
            if (!a) return 0xC0000017;  // STATUS_NO_MEMORY
            g_user.Forget(a);
        }
        g_reserved[a] = Reservation{sz, protect, std::vector<uint8_t>(sz / kPage, 0)};
        base = a;
        size = sz;
    }
    if (commit) {
        uint32_t start;
        Reservation* r = FindReservation(base, &start);
        if (!r) return 0xC0000045;  // STATUS_INVALID_PAGE_PROTECTION stands in for not reserved
        uint32_t first = base & ~(kPage - 1);
        uint32_t end = (base + size + kPage - 1) & ~(kPage - 1);
        if (end > start + r->size) return 0xC0000018;  // STATUS_CONFLICTING_ADDRESSES
        Commit(first, end - first);
        for (uint32_t p = first; p < end; p += kPage) r->commit[(p - start) / kPage] = 1;
        base = first;
        size = end - first;
    }
    return 0;
}

uint32_t FreeVirtual(uint32_t& base, uint32_t& size, uint32_t type) {
    loadtrace::Scope trace(loadtrace::kAlloc, loadtrace::kAllocMain);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t start;
    Reservation* r = FindReservation(base, &start);
    if (!r) return 0xC000009F;  // STATUS_MEMORY_NOT_ALLOCATED
    if (type & kMemRelease) {
        uint32_t sz = r->size;
        Decommit(start, sz);
        g_reserved.erase(start);
        g_user.Release(start, sz);
        base = start;
        size = sz;
        return 0;
    }
    uint32_t first = base & ~(kPage - 1);
    uint32_t end = size ? (base + size + kPage - 1) & ~(kPage - 1) : start + r->size;
    Decommit(first, end - first);
    for (uint32_t p = first; p < end; p += kPage) r->commit[(p - start) / kPage] = 0;
    base = first;
    size = end - first;
    return 0;
}

bool QueryVirtual(uint32_t addr, RegionInfo& out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t start;
    Reservation* r = FindReservation(addr, &start);
    std::memset(&out, 0, sizeof(out));
    if (!r) {
        out.base = addr & ~(kPage - 1);
        auto it = g_reserved.upper_bound(addr);
        uint32_t next = it == g_reserved.end() ? kUserHigh : it->first;
        out.size = next > out.base ? next - out.base : kPage;
        out.state = 0x10000;  // MEM_FREE
        out.protect = 1;      // PAGE_NOACCESS
        return addr < kUserHigh;
    }
    uint32_t page = (addr - start) / kPage;
    uint8_t c = r->commit[page];
    uint32_t n = page;
    while (n < r->commit.size() && r->commit[n] == c) n++;
    out.base = start + page * kPage;
    out.alloc_base = start;
    out.alloc_protect = r->protect;
    out.size = (n - page) * kPage;
    out.state = c ? kMemCommit : kMemReserve;
    out.protect = c ? r->protect : 0;
    out.type = 0x20000;  // MEM_PRIVATE
    return true;
}

uint32_t AllocContiguous(uint32_t size, uint32_t lowest, uint32_t highest, uint32_t align) {
    loadtrace::Scope trace(loadtrace::kAlloc, loadtrace::kAllocMain);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    size = (size + kPage - 1) & ~(kPage - 1);
    if (!size) size = kPage;
    align = std::max<uint32_t>(align, kPage);
    uint32_t lo = kContiguousBase | (lowest & (kPhysicalSize - 1));
    uint32_t hi = highest >= kPhysicalSize - 1 ? kContiguousBase + kPhysicalSize - 1 : kContiguousBase | highest;
    // highest fit first: low memory stays free for requests limited to it (D3D report pages, first 16 MB)
    uint32_t a = g_contig.Alloc(size, align, lo, hi, true);
    if (!a) {
        LOGE("memory: contiguous allocation of %X bytes failed (%X..%X align %X), %llu KB in use", size, lowest, highest, align,
             (unsigned long long)(g_contig.Used() >> 10));
        return 0;
    }
    Commit(a, size);
    std::memset(g_base + a, 0, size);
    return a;
}

static bool InHost(uint32_t va) { return va >= kHostBase && va - kHostBase < kHostSize; }

static uint32_t AllocHost(uint32_t size, uint32_t align) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    uint32_t a = g_host.Alloc(size, align, kHostBase, kKeyedBase - 1, false);
    if (!a) {
        LOGE("memory: host block of %X bytes failed, %llu KB in use", size, (unsigned long long)(g_host.Used() >> 10));
        return 0;
    }
    Commit(a, size);
    std::memset(g_base + a, 0, size);
    return a;
}

uint32_t AllocHostContiguous(uint32_t size) {
    size = (size + kPage - 1) & ~(kPage - 1);
    return AllocHost(size ? size : kPage, kPage);
}

uint32_t AllocHostSystem(uint32_t size, uint32_t align) {
    size = (size + 15) & ~15u;
    return AllocHost(size ? size : 16, std::max<uint32_t>(align, 16));
}

// no other named block reaches into va..va+size
static bool KeyedFree(uint32_t va, uint32_t size) {
    auto it = g_keyed.lower_bound(va + size);
    if (it == g_keyed.begin()) return true;
    --it;
    return it->first + it->second.size <= va;
}

static void PutKeyed(uint32_t va, std::string_view key, uint32_t size) {
    Commit(va, size);
    g_keyed[va] = {std::string(key), size};
    g_keyed_at.emplace(key, va);
}

uint32_t AllocHostKeyed(std::string_view key, uint32_t size, bool page_aligned) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    const uint32_t align = page_aligned ? kPage : 64;
    size = (std::max<uint32_t>(size, 1) + align - 1) & ~(align - 1);
    if (const auto it = g_keyed_at.find(key); it != g_keyed_at.end()) {
        if (g_keyed[it->second].size >= size) return it->second;
        LOGE("memory: host block %.*s asked for again, larger (%X)", int(key.size()), key.data(), size);
        return 0;
    }
    // the place by the name alone (FNV-1a), stepped on past another's: runs that made different blocks before this one
    // still agree
    uint64_t hash = 0xCBF29CE484222325ull;
    for (char ch : key) hash = (hash ^ uint8_t(ch)) * 0x100000001B3ull;
    const uint32_t slots = kKeyedSize / align;
    for (uint32_t i = 0, slot = uint32_t(hash % slots); i < slots; i++, slot = (slot + 1) % slots) {
        const uint32_t va = kKeyedBase + slot * align;
        if (va - kKeyedBase + size > kKeyedSize || !KeyedFree(va, size)) continue;
        PutKeyed(va, key, size);
        std::memset(g_base + va, 0, size);
        return va;
    }
    LOGE("memory: no room for host block %.*s (%X)", int(key.size()), key.data(), size);
    return 0;
}

void FreeContiguous(uint32_t va) {
    loadtrace::Scope trace(loadtrace::kAlloc, loadtrace::kAllocMain);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t size;
    if (InHost(va)) {
        if (g_host.Free(va, &size)) Decommit(va, size);
        return;
    }
    if (g_contig.Free(va, &size)) Decommit(va, size);
}

uint32_t AllocSystem(uint32_t size, uint32_t align) {
    loadtrace::Scope trace(loadtrace::kAlloc, loadtrace::kAllocMain);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    size = (size + 15) & ~15u;
    if (!size) size = 16;
    uint32_t a = g_system.Alloc(size, std::max<uint32_t>(align, 16), kSystemBase, kSystemBase + kSystemSize - 1, false);
    if (!a) return 0;
    Commit(a, size);
    std::memset(g_base + a, 0, size);
    return a;
}

void FreeSystem(uint32_t va) {
    loadtrace::Scope trace(loadtrace::kAlloc, loadtrace::kAllocMain);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (InHost(va)) {
        g_host.Free(va);
        return;
    }
    g_system.Free(va);
}

uint32_t AllocStack(uint32_t size) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    size = (size + 0xFFFF) & ~0xFFFFu;
    // one uncommitted guard page below the stack
    uint32_t a = g_stacks.Alloc(size + 0x10000, 0x10000, kStackBase, kStackBase + kStackSize - 1, false);
    if (!a) return 0;
    Commit(a + 0x10000, size);
    g_stack_tops[a + 0x10000 + size] = a;
    return a + 0x10000 + size;
}

void FreeStack(uint32_t top) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_stack_tops.find(top);
    if (it == g_stack_tops.end()) return;
    uint32_t size;
    if (g_stacks.Free(it->second, &size)) Decommit(it->second, size);
    g_stack_tops.erase(it);
}

uint32_t AllocationSize(uint32_t va) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (uint32_t s = g_contig.SizeOf(va)) return s;
    if (uint32_t s = g_system.SizeOf(va)) return s;
    if (uint32_t s = g_host.SizeOf(va)) return s;
    if (const auto it = g_keyed.find(va); it != g_keyed.end()) return it->second.size;
    uint32_t start;
    if (Reservation* r = FindReservation(va, &start)) return r->size - (va - start);
    return 0;
}

uint32_t PhysicalFromVirtual(uint32_t va) {
    if (InPhysical(va)) return va & (kPhysicalSize - 1);
    return va;
}

uint32_t VirtualFromPhysical(uint32_t pa) {
    if (pa < kPhysicalSize) return kContiguousBase | pa;
    return pa;
}

// the pages a save state copies: committed ones by the map, physical memory and the register windows always
static bool Reachable(uint32_t page) {
    uint32_t va = page << 12;
    if (InPhysical(va) && va >= kWriteCombineBase) return false;  // the same memory as at kContiguousBase
    if (InPhysical(va)) return true;
    if (va >= kGpuRegisterBase && va < kGpuRegisterBase + kGpuRegisterSize) return true;
    if (va >= kApuRegisterBase && va < kApuRegisterBase + kApuRegisterSize) return true;
    if (InHost(va)) return false;
    return g_committed[page] != 0;
}

static bool Zero(const uint8_t* p) {
    uint64_t acc = 0;
    for (size_t i = 0; i < kPage; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        acc |= v;
    }
    return acc == 0;
}

void Save(serial::Writer& w, size_t* bytes) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    w.Tag("MEM1");
    w.Vec(g_committed);
    std::vector<uint32_t> pages;
    for (uint32_t page = 0; page < 0x100000; page++)
        if (Reachable(page) && !Zero(g_base + (size_t(page) << 12))) pages.push_back(page);
    w.Vec(pages);
    for (uint32_t page : pages) w.Raw(g_base + (size_t(page) << 12), kPage);
    if (bytes) *bytes = pages.size() * kPage;
    g_contig.Save(w);
    g_system.Save(w);
    g_stacks.Save(w);
    g_user.Save(w);
    w.Map(g_stack_tops);
    w.Pod(uint32_t(g_reserved.size()));
    for (auto& [va, r] : g_reserved) {
        w.Pod(va);
        w.Pod(r.size);
        w.Pod(r.protect);
        w.Vec(r.commit);
    }
    w.Pod(uint32_t(g_keyed.size()));
    for (auto& [va, k] : g_keyed) {
        w.Str(k.key);
        w.Pod(va);
        w.Pod(k.size);
        w.Raw(g_base + va, k.size);
    }
}

bool Load(serial::Reader& r, const std::vector<KeepRange>& keep) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    // all of it read before anything changes: a state that fails part way leaves memory as it was
    if (!r.Tag("MEM1")) return false;
    std::vector<uint8_t> committed;
    r.Vec(committed);
    std::vector<uint32_t> pages;
    r.Vec(pages);
    const uint8_t* data = r.Take(pages.size() * kPage);
    Ranges contig, system, stacks, user;
    contig.Load(r);
    system.Load(r);
    stacks.Load(r);
    user.Load(r);
    std::map<uint32_t, uint32_t> stack_tops;
    r.Map(stack_tops);
    std::map<uint32_t, Reservation> reserved;
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
        uint32_t va = r.Pod<uint32_t>();
        Reservation& res = reserved[va];
        r.Pod(res.size);
        r.Pod(res.protect);
        r.Vec(res.commit);
    }
    struct SavedKeyed {
        std::string key;
        uint32_t va, size;
        const uint8_t* bytes;
    };
    std::vector<SavedKeyed> keyed;
    for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
        SavedKeyed k;
        k.key = r.Str();
        r.Pod(k.va);
        r.Pod(k.size);
        if (k.va < kKeyedBase || k.size > kKeyedSize || k.va - kKeyedBase > kKeyedSize - k.size) {
            r.Fail("host block out of range");
            break;
        }
        k.bytes = r.Take(k.size);
        keyed.push_back(std::move(k));
    }
    if (!r.ok() || committed.size() != g_committed.size() || !data) {
        r.Fail(r.ok() ? "memory part malformed" : r.error());
        return false;
    }
    for (size_t i = 1; i < pages.size(); i++)
        if (pages[i] <= pages[i - 1] || pages[i] >= 0x100000) {
            r.Fail("memory pages out of order");
            return false;
        }
    // the kept bytes aside, as their pages are written over
    std::vector<std::vector<uint8_t>> kept;
    for (const KeepRange& k : keep) {
        const uint8_t* p = g_base + k.va;
        kept.emplace_back(IsCommitted(k.va) ? std::vector<uint8_t>(p, p + k.size) : std::vector<uint8_t>(k.size, 0));
    }
    // the commit map as it was: runs of pages that differ, decommitted or committed together
    for (uint32_t page = 0; page < 0x100000;) {
        uint8_t want = committed[page];
        if (g_committed[page] == want || InPhysical(page << 12) || InHost(page << 12)) {
            page++;
            continue;
        }
        uint32_t end = page;
        while (end < 0x100000 && g_committed[end] != want && committed[end] == want && !InPhysical(end << 12) &&
               !InHost(end << 12))
            end++;
        if (want)
            Commit(page << 12, (end - page) << 12);
        else
            Decommit(page << 12, (end - page) << 12);
        page = end;
    }
    // every reachable page: its saved bytes, or zero
    size_t next = 0;
    for (uint32_t page = 0; page < 0x100000; page++) {
        if (!Reachable(page)) continue;
        uint8_t* p = g_base + (size_t(page) << 12);
        if (next < pages.size() && pages[next] == page) {
            std::memcpy(p, data + next * kPage, kPage);
            next++;
        } else {
            std::memset(p, 0, kPage);
        }
    }
    g_contig = std::move(contig);
    g_system = std::move(system);
    g_stacks = std::move(stacks);
    g_user = std::move(user);
    g_stack_tops = std::move(stack_tops);
    g_reserved = std::move(reserved);
    // what has to stay: back in the books where the saved ones have it free, committed, its bytes as they were
    for (size_t i = 0; i < keep.size(); i++) {
        const KeepRange& k = keep[i];
        bool ok;
        if (k.va >= kStackBase && k.va < kStackBase + kStackSize) {
            ok = g_stacks.Claim(k.va, k.size);
            if (ok) g_stack_tops[k.va + k.size] = k.va;
        } else if (k.va >= kSystemBase && k.va < kSystemBase + kSystemSize) {
            ok = g_system.Claim(k.va, k.size);
        } else if (InPhysical(k.va)) {
            ok = g_contig.Claim(k.va, k.size);
        } else {
            ok = true;  // user space: reservations are the title's own
        }
        if (!ok) LOGE("memory: save state: %08X+%X kept by the host overlaps an allocation in the state", k.va, k.size);
        uint32_t first = k.va & ~(kPage - 1);
        Commit(first, k.va + k.size - first);
        std::memcpy(g_base + k.va, kept[i].data(), k.size);
    }
    // the named host blocks where the state has them, made here if this run has not yet
    for (const SavedKeyed& k : keyed) {
        const auto it = g_keyed_at.find(k.key);
        if (it != g_keyed_at.end() ? it->second != k.va || g_keyed[k.va].size < k.size : !KeyedFree(k.va, k.size)) {
            // only two names on one place, taken in another order than in the saving run
            LOGE("memory: save state: host block %s at %08X does not fit this run's", k.key.c_str(), k.va);
            continue;
        }
        if (it == g_keyed_at.end()) PutKeyed(k.va, k.key, k.size);
        std::memcpy(g_base + k.va, k.bytes, k.size);
    }
    return true;
}

Counts CountRanges() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return {g_contig.Pieces(), g_system.Pieces(), g_user.Pieces(), g_reserved.size()};
}

Stats Query() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Stats s{};
    s.total_pages = kPhysicalSize / kPage;
    uint64_t vc = 0;
    for (auto& [a, r] : g_reserved)
        for (uint8_t c : r.commit) vc += c;
    s.virtual_committed = uint32_t(vc);
    s.contiguous_used = uint32_t(g_contig.Used() / kPage);
    s.system_used = uint32_t(g_system.Used() / kPage);
    uint64_t used = vc + s.contiguous_used + s.system_used;
    s.available_pages = used >= s.total_pages ? 0 : uint32_t(s.total_pages - used);
    return s;
}

}  // namespace mem
