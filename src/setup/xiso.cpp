#include "xiso.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace setup {

namespace {

namespace fs = std::filesystem;

// the layout kernel::Disc reads (runtime/kernel/disc.cpp): 2048-byte sectors, the volume descriptor in sector 32, each
// folder a table of entries in a binary tree whose root is the table's first entry
constexpr uint32_t kSector = 2048;
constexpr uint32_t kVolumeSector = 32;
constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";
constexpr uint32_t kEntryHead = 0xE;
constexpr uint8_t kFolder = 0x10, kArchive = 0x20;

struct Node {
    std::string name;
    fs::path path;
    bool dir = false;
    uint64_t size = 0;           // a file's bytes
    std::vector<Node> kids;      // sorted by name, as the entries' tree is
    // placement
    uint32_t sector = 0;
    uint32_t table = 0;          // a folder's table, bytes (0: empty)
    uint32_t at = 0;             // this entry's offset in its parent's table
    uint16_t left = 0, right = 0;  // its children in the tree, in 4-byte units (0: none)
};

std::string Upper(std::string s) {
    for (char& c : s) c = char(std::toupper(uint8_t(c)));
    return s;
}

uint32_t EntrySize(const Node& n) { return (kEntryHead + uint32_t(n.name.size()) + 3) & ~3u; }

bool Scan(Node& dir, std::string& error) {
    std::error_code ec;
    for (auto it = fs::directory_iterator(dir.path, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        Node n;
        n.name = it->path().filename().string();
        n.path = it->path();
        n.dir = it->is_directory(ec);
        if (n.name.empty() || n.name.size() > 255) {
            error = "the name " + n.name + " does not fit a disc image";
            return false;
        }
        if (n.dir) {
            if (!Scan(n, error)) return false;
        } else if (it->is_regular_file(ec)) {
            n.size = it->file_size(ec);
            if (n.size > 0xFFFFFFFFull) {
                error = n.path.string() + " is too big for a disc image";
                return false;
            }
        } else {
            continue;
        }
        dir.kids.push_back(std::move(n));
    }
    if (ec) {
        error = "cannot read " + dir.path.string() + ": " + ec.message();
        return false;
    }
    std::sort(dir.kids.begin(), dir.kids.end(),
              [](const Node& a, const Node& b) { return Upper(a.name) < Upper(b.name); });
    return true;
}

// the entries as a balanced tree in preorder (the root first, at the table's start), none across a sector's end;
// returns the table's bytes
uint32_t Layout(Node& dir) {
    if (dir.kids.empty()) return 0;
    uint32_t cur = 0;
    struct Walk {
        std::vector<Node>& k;
        uint32_t& cur;
        // places [lo, hi) and returns the root's offset in 4-byte units
        uint16_t operator()(size_t lo, size_t hi) {
            if (lo >= hi) return 0;
            const size_t mid = (lo + hi) / 2;
            Node& n = k[mid];
            const uint32_t size = EntrySize(n);
            if (cur % kSector + size > kSector) cur = (cur / kSector + 1) * kSector;
            n.at = cur;
            cur += size;
            n.left = (*this)(lo, mid);
            n.right = (*this)(mid + 1, hi);
            return uint16_t(n.at / 4);
        }
    } walk{dir.kids, cur};
    walk(0, dir.kids.size());
    return (cur + kSector - 1) / kSector * kSector;
}

void Put16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
void Put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
void Put64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }

struct Out {
    FILE* f = nullptr;
    uint64_t at = 0;
    bool ok = true;
    void Write(const void* p, size_t n) {
        if (ok && n && std::fwrite(p, 1, n, f) != n) ok = false;
        at += n;
    }
    void Pad(uint8_t b, uint64_t to) {
        uint8_t block[4096];
        std::memset(block, b, sizeof block);
        while (at < to) Write(block, size_t(std::min<uint64_t>(sizeof block, to - at)));
    }
};

// the folder tables of dir and below in the order their sectors were given
void WriteTables(Node& dir, Out& out) {
    if (dir.table) {
        std::vector<uint8_t> t(dir.table, 0xFF);
        for (const Node& n : dir.kids) {
            uint8_t* e = &t[n.at];
            Put16(e, n.left);
            Put16(e + 2, n.right);
            Put32(e + 4, n.sector);
            Put32(e + 8, n.dir ? n.table : uint32_t(n.size));
            e[0xC] = n.dir ? kFolder : kArchive;
            e[0xD] = uint8_t(n.name.size());
            std::memcpy(e + kEntryHead, n.name.data(), n.name.size());
        }
        out.Pad(0, uint64_t(dir.sector) * kSector);
        out.Write(t.data(), t.size());
    }
    for (Node& n : dir.kids)
        if (n.dir) WriteTables(n, out);
}

void GiveSectors(Node& dir, uint32_t& next, bool dirs) {
    for (Node& n : dir.kids) {
        if (n.dir) {
            if (dirs) {
                n.table = Layout(n);
                n.sector = n.table ? next : 0;
                next += n.table / kSector;
            }
            GiveSectors(n, next, dirs);
        } else if (!dirs) {
            n.sector = n.size ? next : 0;
            next += uint32_t((n.size + kSector - 1) / kSector);
        }
    }
}

void Total(const Node& dir, uint64_t& sum) {
    for (const Node& n : dir.kids) n.dir ? Total(n, sum) : void(sum += n.size);
}

bool WriteFiles(Node& dir, Out& out, uint64_t& done, uint64_t total,
                const std::function<void(uint64_t, uint64_t)>& progress, std::string& error) {
    static std::vector<uint8_t> buf(4u << 20);
    for (Node& n : dir.kids) {
        if (n.dir) {
            if (!WriteFiles(n, out, done, total, progress, error)) return false;
            continue;
        }
        if (!n.size) continue;
        FILE* f = std::fopen(n.path.string().c_str(), "rb");
        if (!f) {
            error = "cannot read " + n.path.string();
            return false;
        }
        out.Pad(0, uint64_t(n.sector) * kSector);
        uint64_t left = n.size;
        while (left) {
            const size_t got = std::fread(buf.data(), 1, size_t(std::min<uint64_t>(buf.size(), left)), f);
            if (!got) {
                error = n.path.string() + " is shorter than it was";
                std::fclose(f);
                return false;
            }
            out.Write(buf.data(), got);
            left -= got;
            done += got;
            if (progress) progress(done, total);
        }
        std::fclose(f);
        if (!out.ok) {
            error = "cannot write the image (is the disk full?)";
            return false;
        }
    }
    return true;
}

}  // namespace

bool WriteXiso(const fs::path& dir, const fs::path& out_path, const std::function<void(uint64_t, uint64_t)>& progress,
               std::string& error) {
    Node root;
    root.path = dir;
    root.dir = true;
    if (!Scan(root, error)) return false;
    root.table = Layout(root);
    // the volume descriptor is sector 32, the folders' tables after it, then the files
    uint32_t next = kVolumeSector + 1;
    root.sector = root.table ? next : 0;
    next += root.table / kSector;
    GiveSectors(root, next, true);
    GiveSectors(root, next, false);
    uint64_t total = 0;
    Total(root, total);

    FILE* f = std::fopen(out_path.string().c_str(), "wb");
    if (!f) {
        error = "cannot write " + out_path.string();
        return false;
    }
    std::setvbuf(f, nullptr, _IOFBF, 1 << 20);
    Out out{f};
    // the descriptor: magic, the root table's sector and size, the time (some FILETIME), the magic again
    std::vector<uint8_t> volume(kSector, 0);
    std::memcpy(volume.data(), kMagic, sizeof(kMagic) - 1);
    Put32(&volume[0x14], root.sector);
    Put32(&volume[0x18], root.table);
    Put64(&volume[0x1C], 0x01D0000000000000ull);
    std::memcpy(&volume[0x7EC], kMagic, sizeof(kMagic) - 1);
    out.Pad(0, uint64_t(kVolumeSector) * kSector);
    out.Write(volume.data(), volume.size());
    WriteTables(root, out);
    uint64_t done = 0;
    bool ok = WriteFiles(root, out, done, total, progress, error);
    if (ok) out.Pad(0, (out.at + kSector - 1) / kSector * kSector);
    if (std::fclose(f) != 0 || !out.ok) ok = false;
    if (!ok) {
        if (error.empty()) error = "cannot write the image (is the disk full?)";
        std::error_code ec;
        fs::remove(out_path, ec);
        return false;
    }
    return true;
}

}  // namespace setup
