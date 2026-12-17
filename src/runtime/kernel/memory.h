#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>
#include <string_view>

namespace serial {
class Writer;
class Reader;
}  // namespace serial

namespace mem {

constexpr uint32_t kPage = 0x1000;
constexpr uint32_t kUserLow = 0x00010000;
constexpr uint32_t kUserHigh = 0x7FFE0000;
constexpr uint32_t kContiguousBase = 0x80000000;  // guest VA = kContiguousBase | physical
constexpr uint32_t kPhysicalSize = 64u << 20;
constexpr uint32_t kWriteCombineBase = 0xF0000000;
constexpr uint32_t kKernelDataBase = 0x80000000;   // first physical megabyte holds kernel variables
constexpr uint32_t kKernelDataSize = 0x00100000;
constexpr uint32_t kSystemBase = 0xB0000000;       // pool, system memory, thread blocks
constexpr uint32_t kSystemSize = 0x10000000;
constexpr uint32_t kHostBase = 0xC0000000;         // the host's own blocks (AllocHost*), which no state touches
constexpr uint32_t kHostSize = 0x10000000;
constexpr uint32_t kStackBase = 0xD0000000;
constexpr uint32_t kStackSize = 0x10000000;
constexpr uint32_t kGpuRegisterBase = 0xFD000000;  // NV2A register window, backed by scratch
constexpr uint32_t kGpuRegisterSize = 0x01000000;
constexpr uint32_t kApuRegisterBase = 0xFE800000;  // MCPX APU register window, backed by scratch
constexpr uint32_t kApuRegisterSize = 0x01000000;

// NT allocation flags
constexpr uint32_t kMemCommit = 0x1000, kMemReserve = 0x2000, kMemDecommit = 0x4000, kMemRelease = 0x8000,
                   kMemTopDown = 0x100000, kMemNoZero = 0x800000;

bool Init();
uint8_t* Base();
bool Commit(uint32_t va, uint32_t size);
void Decommit(uint32_t va, uint32_t size);
bool IsCommitted(uint32_t va);

// user virtual space, NTSTATUS results
uint32_t AllocateVirtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect);
uint32_t FreeVirtual(uint32_t& base, uint32_t& size, uint32_t type);
struct RegionInfo {
    uint32_t base, alloc_base, alloc_protect, size, state, protect, type;
};
bool QueryVirtual(uint32_t addr, RegionInfo& out);
void ReserveImage(uint32_t base, uint32_t size);

uint32_t AllocContiguous(uint32_t size, uint32_t lowest, uint32_t highest, uint32_t align);
void FreeContiguous(uint32_t va);
uint32_t AllocationSize(uint32_t va);  // any allocator, 0 if unknown

uint32_t AllocSystem(uint32_t size, uint32_t align = 16);
void FreeSystem(uint32_t va);

// Blocks the host makes for itself (stand-in textures, vertex copies, rings, cached headers), not the title's, in a
// range of their own (kHostBase), so a block made after a save never sits where a state has the title's. Those of
// AllocHostSystem and AllocHostContiguous are the run's alone: save states neither copy nor put them back, so their
// addresses must not be left anywhere a state keeps (guest memory, the D3D state) past the frame; AllocHostKeyed is
// for those. Not physical memory: their addresses go into headers as they are
// (PhysicalFromVirtual and VirtualFromPhysical pass them through). Freed with FreeSystem or FreeContiguous
uint32_t AllocHostSystem(uint32_t size, uint32_t align = 16);
uint32_t AllocHostContiguous(uint32_t size);
// A host block known by name: its address comes from the name, so it is the same in every run, and save states keep
// its bytes. The first call makes it, zeroed; a later one (or one after a state from another run put it there) gives
// the same block as it is. The name says which block and, where the contents differ, which contents. page_aligned
// for texture and vertex data. Never freed
uint32_t AllocHostKeyed(std::string_view key, uint32_t size, bool page_aligned = false);

uint32_t AllocStack(uint32_t size);  // returns the top, guard below the bottom
void FreeStack(uint32_t top);

uint32_t PhysicalFromVirtual(uint32_t va);
uint32_t VirtualFromPhysical(uint32_t pa);

// Save states (app/savestate.cpp): every page the guest can reach (the committed ones, physical memory, the GPU
// and APU register windows, all-zero pages left out) and the allocators' books. Load puts them back: pages committed
// since are decommitted, pages committed then and not now committed again. The keep ranges (the host threads' stacks
// and blocks) keep their bytes and stay allocated; the host's own range is not touched. False, nothing changed, when
// the state's memory part doesn't read whole. Both with no guest code running.
struct KeepRange {
    uint32_t va, size;
};
void Save(serial::Writer& w, size_t* bytes = nullptr);
bool Load(serial::Reader& r, const std::vector<KeepRange>& keep);

struct Stats {
    uint32_t total_pages, available_pages, virtual_committed, contiguous_used, system_used;
};
Stats Query();

// free pieces of each allocator and the virtual reservations, for XBE_TRACE_LOAD
struct Counts {
    size_t contiguous_free, system_free, user_free, reserved;
};
Counts CountRanges();

}  // namespace mem
