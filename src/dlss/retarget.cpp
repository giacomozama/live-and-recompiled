// See retarget.h. The kernel rewriting is dlssg-open's Vulkan layer (cubin_layer.cpp), MIT licensed, as a pair of
// wrapped Vulkan functions instead of a layer.
#include "retarget.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct Lock {
    pthread_mutex_t* m;
    explicit Lock(pthread_mutex_t& mu) : m(&mu) { pthread_mutex_lock(m); }
    ~Lock() { pthread_mutex_unlock(m); }
};

int g_sm = 0;
PFN_vkGetInstanceProcAddr g_gipa = nullptr;
PFN_vkGetDeviceProcAddr g_gdpa = nullptr;

// ---- CUDA fatbin PTX retargeting ----------------------------------------------------------------
std::optional<std::vector<uint8_t>> RetargetFatbin(const void* data, size_t size) {
    const int sm = g_sm;
    if (sm < 10 || sm > 99 || !data || size < 16) return std::nullopt;
    auto src = static_cast<const uint8_t*>(data);
    uint32_t magic; memcpy(&magic, src, 4);
    uint16_t ver; memcpy(&ver, src + 4, 2);
    uint16_t hdr; memcpy(&hdr, src + 6, 2);
    if (magic != 0xBA55ED50u || ver != 1 || hdr != 16) return std::nullopt;
    {
        // a fatbin that already carries an entry the device runs goes to the driver untouched
        bool runsAsIs = false;
        size_t q = hdr;
        while (q + 64 <= size) {
            uint16_t k; memcpy(&k, src + q, 2);
            uint32_t hs; memcpy(&hs, src + q + 4, 4);
            uint64_t pd; memcpy(&pd, src + q + 8, 8);
            uint32_t ar; memcpy(&ar, src + q + 28, 4);
            if ((k != 1 && k != 2) || hs < 64 || q + hs + pd > size) break;
            runsAsIs |= ar <= static_cast<uint32_t>(sm);
            q += hs + pd;
        }
        if (runsAsIs) return std::nullopt;
    }
    std::vector<uint8_t> buf(src, src + size);
    char want[16];
    snprintf(want, sizeof(want), ".target sm_%d", sm);
    const std::string wantStr(want);
    bool changed = false;
    size_t p = hdr;
    while (p + 64 <= buf.size()) {
        uint16_t kind; memcpy(&kind, &buf[p], 2);
        uint32_t hsz; memcpy(&hsz, &buf[p + 4], 4);
        uint64_t padded; memcpy(&padded, &buf[p + 8], 8);
        uint32_t real; memcpy(&real, &buf[p + 16], 4);
        uint32_t arch; memcpy(&arch, &buf[p + 28], 4);
        if ((kind != 1 && kind != 2) || hsz < 64 || p + hsz + padded > buf.size()) break;
        if (kind == 1 && arch > static_cast<uint32_t>(sm) && arch < 100) {
            auto begin = buf.begin() + p + hsz;
            auto end = begin + std::min<uint64_t>(real, padded);
            const std::string needle = ".target sm_" + std::to_string(arch);
            auto it = std::search(begin, end, needle.begin(), needle.end());
            if (it != end) {
                std::copy(wantStr.begin(), wantStr.end(), it);
                uint32_t a = sm; memcpy(&buf[p + 28], &a, 4);
                changed = true;
            }
        }
        p += hsz + padded;
    }
    if (!changed) return std::nullopt;
    return buf;
}

// ---- raw ELF cubin substitution -----------------------------------------------------------------
namespace elf {
struct Cubin {
    std::vector<uint8_t> data;
    uint32_t sm = 0;
    std::string kernel;
    size_t textOff = 0, textSize = 0;
    std::vector<uint8_t> c2;
    size_t c0Size = 0;
    int sharedShdr = -1;  // the .nv.shared.<k> section header
    int rwPhdr = -1;      // the RW PT_LOAD
};

bool parse(const uint8_t* d, size_t n, Cubin& out) {
    if (n < 64 || memcmp(d, "\x7f" "ELF", 4) != 0 || d[4] != 2) return false;
    uint16_t machine; memcpy(&machine, d + 18, 2);
    if (machine != 190) return false;
    uint32_t flags; memcpy(&flags, d + 48, 4);
    uint64_t phoff, shoff; memcpy(&phoff, d + 32, 8); memcpy(&shoff, d + 40, 8);
    uint16_t phentsize, phnum, shentsize, shnum, shstrndx;
    memcpy(&phentsize, d + 54, 2); memcpy(&phnum, d + 56, 2);
    memcpy(&shentsize, d + 58, 2); memcpy(&shnum, d + 60, 2); memcpy(&shstrndx, d + 62, 2);
    size_t end = std::max<size_t>(shoff + size_t(shentsize) * shnum, phoff + size_t(phentsize) * phnum);
    if (end > n || shstrndx >= shnum || shentsize < 64) return false;
    auto sh = [&](int i, int field) { uint64_t v; memcpy(&v, d + shoff + size_t(i) * shentsize + field, 8); return v; };
    auto sh32 = [&](int i, int field) { uint32_t v; memcpy(&v, d + shoff + size_t(i) * shentsize + field, 4); return v; };
    uint64_t strOff = sh(shstrndx, 24), strSize = sh(shstrndx, 32);
    if (strOff + strSize > n) return false;
    out.data.assign(d, d + end);
    out.sm = flags & 0xff;
    for (int i = 0; i < shnum; i++) {
        uint32_t nameIdx = sh32(i, 0);
        if (nameIdx >= strSize) continue;
        std::string name(reinterpret_cast<const char*>(d + strOff + nameIdx));
        uint64_t off = sh(i, 24), size = sh(i, 32);
        if (name.rfind(".text.", 0) == 0 && out.kernel.empty()) { out.kernel = name.substr(6); out.textOff = off; out.textSize = size; }
        else if (name.rfind(".nv.constant2.", 0) == 0 && off + size <= n) out.c2.assign(d + off, d + off + size);
        else if (name.rfind(".nv.constant0.", 0) == 0) out.c0Size = size;
        else if (name.rfind(".nv.shared.", 0) == 0) out.sharedShdr = i;
    }
    for (int i = 0; i < phnum; i++) {
        uint32_t type, pflags; memcpy(&type, d + phoff + size_t(i) * phentsize, 4); memcpy(&pflags, d + phoff + size_t(i) * phentsize + 4, 4);
        if (type == 1 && (pflags & 2) && !(pflags & 1)) out.rwPhdr = i;  // PT_LOAD, W, not X
    }
    return !out.kernel.empty() && out.textOff + out.textSize <= n;
}

uint64_t sharedSize(const Cubin& c) {
    if (c.sharedShdr < 0) return 0;
    uint64_t shoff; memcpy(&shoff, c.data.data() + 40, 8);
    uint16_t shentsize; memcpy(&shentsize, c.data.data() + 58, 2);
    uint64_t v; memcpy(&v, c.data.data() + shoff + size_t(c.sharedShdr) * shentsize + 32, 8);
    return v;
}

void setSharedSize(Cubin& c, uint64_t v) {
    if (c.sharedShdr < 0) return;
    uint64_t shoff; memcpy(&shoff, c.data.data() + 40, 8);
    uint16_t shentsize; memcpy(&shentsize, c.data.data() + 58, 2);
    memcpy(c.data.data() + shoff + size_t(c.sharedShdr) * shentsize + 32, &v, 8);
    if (c.rwPhdr >= 0) {
        uint64_t phoff; memcpy(&phoff, c.data.data() + 32, 8);
        uint16_t phentsize; memcpy(&phentsize, c.data.data() + 54, 2);
        memcpy(c.data.data() + phoff + size_t(c.rwPhdr) * phentsize + 40, &v, 8);  // p_memsz
    }
}

double score(const Cubin& a, const Cubin& b) {
    if (a.textSize != b.textSize || a.textSize == 0) return 0.0;
    size_t chunks = a.textSize / 16, eq = 0;
    for (size_t i = 0; i < chunks; i++)
        if (memcmp(a.data.data() + a.textOff + i * 16, b.data.data() + b.textOff + i * 16, 16) == 0) eq++;
    return chunks ? double(eq) / double(chunks) : 0.0;
}
}  // namespace elf

pthread_mutex_t g_twinMutex = PTHREAD_MUTEX_INITIALIZER;
std::vector<elf::Cubin> g_twins;
std::vector<std::string> g_twinSources;  // the runtimes indexed already

struct RuntimeImage {
    std::string name;
    std::vector<uint8_t> data;
};

// The DLSS runtimes mapped into this process (libnvidia-ngx-dlss*.so.*), as file images rebuilt from their mappings:
// NGX loads them from a memfd copy, so there is no file to open and each readable mapping is copied to its file offset.
std::vector<RuntimeImage> runtimeImages() {
    std::vector<RuntimeImage> out;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return out;
    const int mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    char line[4352];
    while (mem >= 0 && fgets(line, sizeof line, f)) {
        unsigned long lo, hi, off;
        char perms[8];
        int pos = 0;
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %n", &lo, &hi, perms, &off, &pos) < 4 || !pos) continue;
        std::string p(line + pos);
        while (!p.empty() && (p.back() == '\n' || p.back() == ' ')) p.pop_back();
        if (p.size() > 10 && p.compare(p.size() - 10, 10, " (deleted)") == 0) p.resize(p.size() - 10);
        auto slash = p.find_last_of('/');
        if (slash == std::string::npos) continue;
        if (p.compare(slash + 1, 18, "libnvidia-ngx-dlss") != 0) continue;
        if (perms[0] != 'r') continue;
        RuntimeImage* img = nullptr;
        for (auto& i : out) if (i.name == p) img = &i;
        if (!img) out.push_back({p, {}}), img = &out.back();
        if (img->data.size() < off + (hi - lo)) img->data.resize(off + (hi - lo));
        for (size_t done = 0; done < hi - lo;) {
            const ssize_t n = pread(mem, img->data.data() + off + done, hi - lo - done, (off_t)(lo + done));
            if (n <= 0) break;
            done += (size_t)n;
        }
    }
    if (mem >= 0) close(mem);
    fclose(f);
    return out;
}

// the sm_<target> cubins of every runtime mapped now and not indexed yet
size_t loadTwins(int targetSm) {
    Lock lock(g_twinMutex);
    size_t added = 0;
    for (const auto& img : runtimeImages()) {
        if (std::find(g_twinSources.begin(), g_twinSources.end(), img.name) != g_twinSources.end()) continue;
        g_twinSources.push_back(img.name);
        const auto& file = img.data;
        size_t found = 0;
        for (size_t i = 0; i + 64 <= file.size(); i++) {
            if (file[i] != 0x7f || memcmp(&file[i], "\x7f" "ELF", 4) != 0) continue;
            elf::Cubin c;
            if (elf::parse(file.data() + i, file.size() - i, c) && int(c.sm) == targetSm) { g_twins.push_back(std::move(c)); found++; }
        }
        DlssLogf("dlss: frame generation kernels: %zu sm_%d from %s", found, targetSm, img.name.c_str());
        added += found;
    }
    return added;
}

std::optional<std::vector<uint8_t>> SubstituteCubin(const void* data, size_t size) {
    const int sm = g_sm;
    if (sm < 10 || sm > 99 || !data || size < 64) return std::nullopt;
    elf::Cubin up;
    if (!elf::parse(static_cast<const uint8_t*>(data), size, up)) return std::nullopt;
    if (int(up.sm) <= sm) return std::nullopt;
    const elf::Cubin* best = nullptr;
    double bestScore = -1;
    const auto find = [&] {
        Lock lock(g_twinMutex);
        for (auto& t : g_twins) {
            if (t.kernel != up.kernel) continue;
            bool strict = t.textSize == up.textSize && t.c2 == up.c2 && t.c0Size == up.c0Size;
            double s = elf::score(up, t) + (strict ? 1.0 : 0.0);
            if (s > bestScore) { bestScore = s; best = &t; }
        }
    };
    find();
    if (!best && loadTwins(sm)) find();
    Lock lock(g_twinMutex);
    if (!best) {
        DlssLogf("dlss: frame generation has no sm_%d kernel for '%s' (sm_%u)", sm, up.kernel.c_str(), up.sm);
        return std::nullopt;
    }
    elf::Cubin twin = *best;
    if (uint64_t shared = elf::sharedSize(up)) elf::setSharedSize(twin, shared);
    return twin.data;
}

std::optional<std::vector<uint8_t>> RewriteCubin(const void* data, size_t size) {
    if (auto r = RetargetFatbin(data, size)) return r;
    return SubstituteCubin(data, size);
}

// the rewritten kernels, kept while their modules live
pthread_mutex_t g_keptMutex = PTHREAD_MUTEX_INITIALIZER;
std::unordered_map<uint64_t, std::vector<uint8_t>> g_kept;

VKAPI_ATTR VkResult VKAPI_CALL CreateCuModule(VkDevice device, const VkCuModuleCreateInfoNVX* info, const VkAllocationCallbacks* alloc,
                                              VkCuModuleNVX* module) {
    auto real = reinterpret_cast<PFN_vkCreateCuModuleNVX>(g_gdpa(device, "vkCreateCuModuleNVX"));
    if (!real) return VK_ERROR_EXTENSION_NOT_PRESENT;
    auto rewritten = RewriteCubin(info->pData, info->dataSize);
    VkCuModuleCreateInfoNVX local = *info;
    if (rewritten) {
        local.pData = rewritten->data();
        local.dataSize = rewritten->size();
    }
    VkResult r = real(device, &local, alloc, module);
    if (r != VK_SUCCESS) {
        DlssLogf("dlss: frame generation kernel refused by the driver (%d, %zu bytes%s)", int(r), local.dataSize, rewritten ? ", rewritten" : "");
        return r;
    }
    if (rewritten) {
        Lock lock(g_keptMutex);
        g_kept.insert_or_assign(uint64_t(*module), std::move(*rewritten));
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyCuModule(VkDevice device, VkCuModuleNVX module, const VkAllocationCallbacks* alloc) {
    if (auto real = reinterpret_cast<PFN_vkDestroyCuModuleNVX>(g_gdpa(device, "vkDestroyCuModuleNVX"))) real(device, module, alloc);
    Lock lock(g_keptMutex);
    g_kept.erase(uint64_t(module));
}

PFN_vkVoidFunction Ours(const char* name) {
    if (!strcmp(name, "vkCreateCuModuleNVX")) return reinterpret_cast<PFN_vkVoidFunction>(CreateCuModule);
    if (!strcmp(name, "vkDestroyCuModuleNVX")) return reinterpret_cast<PFN_vkVoidFunction>(DestroyCuModule);
    return nullptr;
}

}  // namespace

void RetargetStart(int sm, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa) {
    g_sm = sm;
    g_gipa = gipa;
    g_gdpa = gdpa;
}

PFN_vkVoidFunction VKAPI_CALL RetargetGetDeviceProcAddr(VkDevice device, const char* name) {
    PFN_vkVoidFunction real = g_gdpa(device, name);
    if (real && g_sm)
        if (auto ours = Ours(name)) return ours;
    return real;
}

PFN_vkVoidFunction VKAPI_CALL RetargetGetInstanceProcAddr(VkInstance instance, const char* name) {
    if (g_sm && !strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(RetargetGetDeviceProcAddr);
    PFN_vkVoidFunction real = g_gipa(instance, name);
    if (real && g_sm)
        if (auto ours = Ours(name)) return ours;
    return real;
}
