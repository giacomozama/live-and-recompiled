// Texture packs (texture_pack.h): the folder's pictures found by key, made ready on workers, kept on disk.
//
// ConfigDir/textures/**/<key>.png         a picture by its key
// ConfigDir/textures/**/index.tsv          the dump's index (tools/extract/dump_textures.py): name, package, format, size, frames,
//                                          keys (one per frame, "-" none); <name>.png and <name>.<frame>.png beside it
// A conker-live-recompiled pack (github.com/cdetv/conker-live-recompiled) goes by its own hash of level 0 (ClarHash):
// ConfigDir/textures/**/textures.tsv       its dump's manifest, found by its columns hash, replace and png (a path from
//                                          the manifest's folder, '\\' between folders)
// ConfigDir/textures/**/<hash>_any.png     a picture by that hash, whatever follows it
// ConfigDir/textures/**/zpackage/...png    a picture by where its dump puts the texture (texture/...png too), through
//                                          the built-in table (texture_pack_paths.inc)
// ConfigDir/textures/**/<name>.png         our dump's layout without its index.tsv, through texture_pack_names.inc
//
// CacheDir/texture_pack/<key>.bin          a picture made ready: its levels' blocks, kept while the PNG's size and
//                                          time match
#include "gpu/texture_pack.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <list>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#define STB_DXT_IMPLEMENTATION
#define STB_DXT_STATIC
#include <stb_dxt.h>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"

namespace fs = std::filesystem;

namespace gpu::pack {
namespace {

constexpr uint32_t kMinSide = 16, kMaxSide = 1024;
constexpr uint32_t kMaxScale = 16;
// pictures kept in memory once made, past the textures that hold them on the GPU: a level loaded again finds its own
// here, older ones read back from the disk cache
constexpr size_t kKeptBytes = size_t(384) << 20;
constexpr uint32_t kCacheMagic = 0x324B5054;  // "TPK2": levels averaged per channel (TPK1 premultiplied)

struct Job {
    uint64_t key;
    uint32_t w, h, levels;  // the texture's
};

struct Kept {
    PictureRef pic;
    size_t bytes;
    std::list<uint64_t>::iterator age;
};

struct Shared {
    std::mutex lock;
    std::condition_variable wake;
    std::atomic<bool> active{false};
    fs::path dir, cache;
    std::unordered_map<uint64_t, fs::path> files;  // by key, the other packs' added as their textures are met
    // conker-live-recompiled pictures by ClarHash; written by Scan alone
    std::unordered_map<uint64_t, fs::path> clar;
    std::unordered_set<uint64_t> matched;  // keys already looked for in clar
    size_t pictures = 0;
    std::unordered_set<uint64_t> loading, failed;
    std::unordered_map<uint64_t, Kept> kept;
    std::list<uint64_t> ages;  // kept, the most recently asked for first
    size_t kept_bytes = 0;
    std::deque<Job> jobs;
    std::atomic<size_t> loaded{0};
};
// never destroyed: the workers wait on it to the end
Shared& g = *new Shared;

uint64_t HexKey(const std::string& s) {
    if (s.size() != 16) return 0;
    uint64_t k = 0;
    for (char c : s) {
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return 0;
        k = k << 4 | uint64_t(v);
    }
    return k;
}

std::string Hex(uint64_t key) {
    char s[17];
    std::snprintf(s, sizeof(s), "%016llx", static_cast<unsigned long long>(key));
    return s;
}

// a path in a manifest, `sep` between folders, as the file beside it
fs::path Beside(const fs::path& dir, const std::string& name, char sep = '/') {
    fs::path p = dir;
    size_t from = 0;
    for (size_t at; (at = name.find(sep, from)) != std::string::npos; from = at + 1) p /= name.substr(from, at - from);
    return p / name.substr(from);
}

// a PNG's width from its header, 0 where it isn't one
uint32_t PngWidth(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    uint8_t h[24];
    if (!f.read(reinterpret_cast<char*>(h), sizeof(h)) || std::memcmp(h + 1, "PNG", 3) || std::memcmp(h + 12, "IHDR", 4))
        return 0;
    return uint32_t(h[16]) << 24 | uint32_t(h[17]) << 16 | uint32_t(h[18]) << 8 | h[19];
}

// conker-live-recompiled's texture hash over level 0 (its src/texkit.c): FNV-1a taking 8 bytes at a time
uint64_t ClarHash(const uint8_t* p, size_t n) {
    constexpr uint64_t kPrime = 0x100000001B3ull;
    uint64_t h = 0xCBF29CE484222325ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * kPrime;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * kPrime;
    return h;
}

// where each dump puts each texture: the path's FNV-1a and the texture's hash, by the first
struct DumpPath {
    uint64_t path, hash;
};
// conker-live-recompiled's dump, by its ClarHash
constexpr DumpPath kClarPaths[] = {
#include "gpu/texture_pack_paths.inc"
};
// our named textures (tools/extract/dump_textures.py), by their keys
constexpr DumpPath kNamePaths[] = {
#include "gpu/texture_pack_names.inc"
};

// the hash the table gives a path, 0 for none
template <size_t N>
uint64_t ByPath(const DumpPath (&table)[N], const std::string& path, size_t from) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = from; i < path.size(); i++) h = (h ^ uint8_t(path[i])) * 0x100000001B3ull;
    const DumpPath* it = std::lower_bound(std::begin(table), std::end(table), h,
                                          [](const DumpPath& e, uint64_t v) { return e.path < v; });
    return it != std::end(table) && it->path == h ? it->hash : 0;
}

// a picture's path from the pack folder, '/' between folders
std::string Generic(const fs::path& relative) {
    const std::u8string utf8 = relative.generic_u8string();
    return std::string(utf8.begin(), utf8.end());
}

// the ClarHash of a picture laid out as that dump, 0 for another: its path from its zpackage or texture folder, in any
// case, wherever in the pack folder those lie
uint64_t ClarByPath(std::string path) {
    for (char& c : path) c = char(std::tolower(static_cast<unsigned char>(c)));
    size_t from = std::string::npos;
    for (size_t at = 0; at != std::string::npos; at = path.find('/', at), at += at != std::string::npos)
        if (!path.compare(at, 9, "zpackage/") || !path.compare(at, 8, "texture/")) from = at;
    return from == std::string::npos ? 0 : ByPath(kClarPaths, path, from);
}

// the key of a picture laid out as our dump, 0 for another: the longest end of its path that names a texture
uint64_t KeyByPath(const std::string& path) {
    for (size_t at = 0; path.find('/', at) != std::string::npos; at = path.find('/', at) + 1)
        if (const uint64_t key = ByPath(kNamePaths, path, at)) return key;
    return 0;
}

// a tab-separated line's columns
std::vector<std::string> Columns(std::string& line) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::vector<std::string> col;
    std::stringstream ss(line);
    for (std::string c; std::getline(ss, c, '\t');) col.push_back(c);
    return col;
}

// the folder's pictures, by name and through each manifest; one found twice keeps the larger picture (an upscaled
// copy over the dump it was made from)
void Scan() {
    std::error_code ec;
    size_t dups = 0;
    std::unordered_set<std::string> found;  // the pictures some key or hash names
    auto add = [&](std::unordered_map<uint64_t, fs::path>& to, uint64_t key, const fs::path& p) {
        if (!key) return;
        found.insert(p.string());
        auto [it, added] = to.emplace(key, p);
        if (added || it->second == p) return;
        dups++;
        if (PngWidth(p) > PngWidth(it->second)) it->second = p;
    };
    std::vector<fs::path> indexes, manifests;
    for (auto it = fs::recursive_directory_iterator(g.dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path& p = it->path();
        if (p.filename() == "index.tsv") indexes.push_back(p);
        else if (p.filename() == "textures.tsv") manifests.push_back(p);
        else if (p.extension() == ".png" || p.extension() == ".PNG") {
            // a bare 16 digits may be either hash; with more after them, conker-live-recompiled's
            const std::string stem = p.stem().string();
            if (const uint64_t k = HexKey(stem)) add(g.files, k, p), add(g.clar, k, p);
            else if (const uint64_t named = stem.size() > 16 && !std::isxdigit(static_cast<unsigned char>(stem[16]))
                                                ? HexKey(stem.substr(0, 16))
                                                : 0)
                add(g.clar, named, p);
            else {
                const std::string path = Generic(p.lexically_relative(g.dir));
                if (const uint64_t hash = ClarByPath(path)) add(g.clar, hash, p);
                else add(g.files, KeyByPath(path), p);
            }
        }
    }
    for (const fs::path& index : indexes) {
        std::ifstream f(index);
        std::string line;
        std::getline(f, line);  // the header
        const fs::path dir = index.parent_path();
        while (std::getline(f, line)) {
            const std::vector<std::string> col = Columns(line);
            if (col.size() < 6) continue;
            std::stringstream keys(col[5]);
            int frame = 0;
            for (std::string k; std::getline(keys, k, ','); frame++) {
                const uint64_t key = HexKey(k);
                if (!key) continue;
                const fs::path p = Beside(dir, col[0] + (frame ? "." + std::to_string(frame) : "") + ".png");
                if (fs::is_regular_file(p, ec)) add(g.files, key, p);
            }
        }
    }
    for (const fs::path& manifest : manifests) {
        std::ifstream f(manifest);
        std::string line;
        std::getline(f, line);
        const std::vector<std::string> head = Columns(line);
        auto column = [&](const char* name) { return size_t(std::find(head.begin(), head.end(), name) - head.begin()); };
        const size_t hash = column("hash"), replace = column("replace"), png = column("png");
        const size_t need = std::max({hash, replace, png});
        if (need >= head.size()) continue;
        const fs::path dir = manifest.parent_path();
        while (std::getline(f, line)) {
            const std::vector<std::string> col = Columns(line);
            // "no (...)" is a texture that pack's game never replaces
            if (col.size() <= need || col[replace].rfind("no", 0) == 0) continue;
            const uint64_t k = HexKey(col[hash]);
            if (!k) continue;
            const fs::path p = Beside(dir, col[png], '\\');
            if (fs::is_regular_file(p, ec)) add(g.clar, k, p);
        }
    }
    g.pictures = found.size();
    if (dups) LOGR("Texture pack: %zu keys with more than one picture, the largest kept", dups);
}

struct Rgba {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
};

bool ReadPng(const fs::path& p, Rgba& out) {
    const std::u8string utf8 = p.u8string();  // SDL's paths are UTF-8, on Windows too
    SDL_Surface* loaded = SDL_LoadPNG(reinterpret_cast<const char*>(utf8.c_str()));
    if (!loaded) return false;
    SDL_Surface* rgba = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(loaded);
    if (!rgba) return false;
    out.w = uint32_t(rgba->w);
    out.h = uint32_t(rgba->h);
    out.px.resize(size_t(out.w) * out.h * 4);
    for (uint32_t y = 0; y < out.h; y++)
        std::memcpy(&out.px[size_t(y) * out.w * 4], static_cast<const uint8_t*>(rgba->pixels) + size_t(y) * rgba->pitch,
                    size_t(out.w) * 4);
    SDL_DestroySurface(rgba);
    return true;
}

// a box over the level above, each channel on its own: the title's alpha is often not coverage (a decal's mask, a
// shine mask) and keeps colour where it is 0, which a premultiplied box would turn black (838 textures do)
void Halve(const Rgba& src, Rgba& dst) {
    dst.w = std::max(1u, src.w / 2);
    dst.h = std::max(1u, src.h / 2);
    dst.px.resize(size_t(dst.w) * dst.h * 4);
    for (uint32_t y = 0; y < dst.h; y++)
        for (uint32_t x = 0; x < dst.w; x++) {
            const uint32_t xs[2] = {std::min(x * 2, src.w - 1), std::min(x * 2 + 1, src.w - 1)};
            const uint32_t ys[2] = {std::min(y * 2, src.h - 1), std::min(y * 2 + 1, src.h - 1)};
            uint32_t c[4] = {};
            for (uint32_t sy : ys)
                for (uint32_t sx : xs) {
                    const uint8_t* t = &src.px[(size_t(sy) * src.w + sx) * 4];
                    for (int i = 0; i < 4; i++) c[i] += t[i];
                }
            uint8_t* o = &dst.px[(size_t(y) * dst.w + x) * 4];
            for (int i = 0; i < 4; i++) o[i] = uint8_t((c[i] + 2) / 4);
        }
}

void Compress(const Rgba& pic, bool alpha, std::vector<uint8_t>& out) {
    const uint32_t bw = (pic.w + 3) / 4, bh = (pic.h + 3) / 4;
    const size_t bytes = alpha ? 16 : 8;
    out.resize(size_t(bw) * bh * bytes);
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint8_t block[16 * 4];
            // a level smaller than a block repeats its edge
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 4; x++)
                    std::memcpy(&block[(y * 4 + x) * 4],
                                &pic.px[(size_t(std::min(by * 4 + y, pic.h - 1)) * pic.w + std::min(bx * 4 + x, pic.w - 1)) * 4],
                                4);
            stb_compress_dxt_block(&out[(size_t(by) * bw + bx) * bytes], block, alpha ? 1 : 0, STB_DXT_HIGHQUAL);
        }
}

uint32_t Log2(uint32_t v) {
    uint32_t n = 0;
    while (v > 1) v >>= 1, n++;
    return n;
}

// the cache file's header: what it was made from and for
struct CacheHead {
    uint32_t magic;
    uint32_t tw, th, tlevels;  // the texture's
    uint64_t png_size;
    int64_t png_time;
    uint32_t w, h, levels, shift, alpha, pad;
};

bool ReadCache(const fs::path& p, const CacheHead& want, Picture& pic) {
    std::ifstream f(p, std::ios::binary);
    CacheHead h{};
    if (!f.read(reinterpret_cast<char*>(&h), sizeof(h))) return false;
    if (h.magic != want.magic || h.tw != want.tw || h.th != want.th || h.tlevels != want.tlevels ||
        h.png_size != want.png_size || h.png_time != want.png_time || !h.levels || h.levels > 16)
        return false;
    pic.width = h.w;
    pic.height = h.h;
    pic.levels = h.levels;
    pic.shift = h.shift;
    pic.alpha = h.alpha != 0;
    pic.mips.resize(h.levels);
    for (uint32_t l = 0; l < h.levels; l++) {
        const size_t n = size_t((std::max(1u, h.w >> l) + 3) / 4) * ((std::max(1u, h.h >> l) + 3) / 4) * (pic.alpha ? 16 : 8);
        pic.mips[l].resize(n);
        if (!f.read(reinterpret_cast<char*>(pic.mips[l].data()), std::streamsize(n))) return false;
    }
    return true;
}

// written beside and renamed over: a reader never sees half a file
void WriteCache(const fs::path& p, CacheHead h, const Picture& pic) {
    h.w = pic.width;
    h.h = pic.height;
    h.levels = pic.levels;
    h.shift = pic.shift;
    h.alpha = pic.alpha;
    fs::path tmp = p;
    tmp += ".part";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(&h), sizeof(h));
        for (const auto& m : pic.mips) f.write(reinterpret_cast<const char*>(m.data()), std::streamsize(m.size()));
        if (!f) return;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
}

PictureRef Prepare(const Job& job, const fs::path& file) {
    std::error_code ec;
    CacheHead head{};
    head.magic = kCacheMagic;
    head.tw = job.w;
    head.th = job.h;
    head.tlevels = job.levels;
    head.png_size = fs::file_size(file, ec);
    head.png_time = int64_t(fs::last_write_time(file, ec).time_since_epoch().count());
    const fs::path cached = g.cache / (Hex(job.key) + ".bin");
    auto r = std::make_shared<Picture>();
    if (ReadCache(cached, head, *r)) return r;

    Rgba pic;
    if (!ReadPng(file, pic)) {
        LOGW("texture pack: %s doesn't read as a PNG", file.string().c_str());
        return nullptr;
    }
    // a power of two times the texture's size, the same both ways: the title's levels lie under it
    const uint32_t sx = pic.w / job.w, sy = pic.h / job.h;
    if (!sx || pic.w % job.w || pic.h % job.h || sx != sy || (sx & (sx - 1)) || sx > kMaxScale) {
        LOGW("texture pack: %s is %ux%u, not a power of two times the texture's %ux%u", file.string().c_str(), pic.w,
             pic.h, job.w, job.h);
        return nullptr;
    }
    r->width = pic.w;
    r->height = pic.h;
    r->shift = Log2(sx);
    r->levels = std::min(std::max(job.levels, 1u) + r->shift, Log2(std::max(pic.w, pic.h)) + 1);
    for (size_t i = 3; i < pic.px.size() && !r->alpha; i += 4)
        if (pic.px[i] != 255) r->alpha = true;
    r->mips.resize(r->levels);
    for (uint32_t l = 0; l < r->levels; l++) {
        if (l) {
            Rgba next;
            Halve(pic, next);
            pic = std::move(next);
        }
        Compress(pic, r->alpha, r->mips[l]);
    }
    WriteCache(cached, head, *r);
    return r;
}

// the oldest pictures past the budget let go; the textures drawing them keep their own images
void Trim() {
    while (g.kept_bytes > kKeptBytes && !g.ages.empty()) {
        const uint64_t k = g.ages.back();
        g.ages.pop_back();
        auto it = g.kept.find(k);
        g.kept_bytes -= it->second.bytes;
        g.kept.erase(it);
    }
}

void Worker() {
    for (;;) {
        Job job;
        fs::path file;
        {
            std::unique_lock<std::mutex> lock(g.lock);
            g.wake.wait(lock, [] { return !g.jobs.empty(); });
            job = g.jobs.front();
            g.jobs.pop_front();
            file = g.files[job.key];
        }
        PictureRef r = Prepare(job, file);
        std::lock_guard<std::mutex> lock(g.lock);
        g.loading.erase(job.key);
        if (!r) {
            g.failed.insert(job.key);
            continue;
        }
        size_t bytes = 0;
        for (const auto& m : r->mips) bytes += m.size();
        g.ages.push_front(job.key);
        g.kept[job.key] = {std::move(r), bytes, g.ages.begin()};
        g.kept_bytes += bytes;
        g.loaded.fetch_add(1, std::memory_order_relaxed);
        Trim();
    }
}

}  // namespace

void Start() {
    static bool started = false;
    if (started) return;
    started = true;
    g.dir = app::ConfigDir() / "textures";
    g.cache = app::CacheDir() / "texture_pack";
    std::error_code ec;
    fs::create_directories(g.dir, ec);
    const auto t0 = std::chrono::steady_clock::now();
    Scan();
    if (g.files.empty() && g.clar.empty()) return;
    fs::create_directories(g.cache, ec);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    LOGR("Texture pack: %zu pictures in %s (%.0f ms)", g.pictures, g.dir.string().c_str(), ms);
    // the PNG decode and the BC compression are the cost, the first time a picture is drawn
    const unsigned n = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
    for (unsigned i = 0; i < n; i++) std::thread(Worker).detach();
    g.active.store(true, std::memory_order_release);
}

bool Active() { return g.active.load(std::memory_order_acquire); }

size_t Files() { return Active() ? g.pictures : 0; }

size_t Loaded() { return g.loaded.load(std::memory_order_relaxed); }

std::string Folder() { return (app::ConfigDir() / "textures").string(); }

bool Eligible(const TextureDesc& d) { return Active() && Keyable(d); }

bool Keyable(const TextureDesc& d) {
    if (d.linear || d.cube || d.depth != 1) return false;
    if (d.width < kMinSide || d.height < kMinSide || d.width > kMaxSide || d.height > kMaxSide) return false;
    const FormatInfo& fi = Format(d.format);
    if (fi.depth) return false;
    return fi.host == Host::BGRA8 || fi.host == Host::BC1 || fi.host == Host::BC2 || fi.host == Host::BC3;
}

uint64_t Key(const TextureDesc& d, const uint8_t* guest, uint64_t palette_hash) {
    const uint64_t head[4] = {d.format, d.width, d.height, palette_hash};
    const size_t size = LevelSize(d, 0);
    const uint64_t key = Hash(guest, size, Hash(head, sizeof(head)));
    // a conker-live-recompiled picture for these bytes goes under our key from here on
    if (Active() && !g.clar.empty()) {
        std::lock_guard<std::mutex> lock(g.lock);
        if (g.matched.insert(key).second)
            if (const auto it = g.clar.find(ClarHash(guest, size)); it != g.clar.end()) {
                auto [own, added] = g.files.emplace(key, it->second);
                if (!added && PngWidth(it->second) > PngWidth(own->second)) own->second = it->second;
            }
    }
    return key;
}

State Find(uint64_t key, const TextureDesc& d, PictureRef& out) {
    if (!Active()) return State::None;
    std::lock_guard<std::mutex> lock(g.lock);
    if (auto it = g.kept.find(key); it != g.kept.end()) {
        g.ages.splice(g.ages.begin(), g.ages, it->second.age);
        out = it->second.pic;
        return State::Ready;
    }
    if (g.loading.count(key)) return State::Pending;
    if (g.failed.count(key) || !g.files.count(key)) return State::None;
    g.loading.insert(key);
    g.jobs.push_back({key, d.width, d.height, d.levels});
    g.wake.notify_one();
    return State::Pending;
}

}  // namespace gpu::pack
