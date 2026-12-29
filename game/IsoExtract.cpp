// Minimal ISO9660 reader: enough for PS2 DVD images (2048-byte sectors, no Joliet needed).
#include "Launcher.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <vector>

namespace app {

namespace fs = std::filesystem;

namespace {
constexpr uint32_t kSector = 2048;

uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

bool readSectors(std::ifstream& f, uint32_t lba, uint32_t bytes, std::vector<uint8_t>& out) {
    out.resize(bytes);
    f.seekg(std::streamoff(lba) * kSector);
    f.read(reinterpret_cast<char*>(out.data()), bytes);
    return bool(f);
}
}  // namespace

bool extractIso(const std::wstring& iso, const std::wstring& dir, std::wstring& error) {
    std::ifstream f(fs::path(iso), std::ios::binary);
    if (!f) { error = L"Cannot open the disc image."; return false; }
    std::vector<uint8_t> pvd;
    if (!readSectors(f, 16, kSector, pvd) || pvd[0] != 1 || std::memcmp(&pvd[1], "CD001", 5) != 0) {
        error = L"Not an ISO9660 disc image.";
        return false;
    }
    const uint8_t* root = &pvd[156];
    std::vector<char> copyBuf(8 << 20);

    std::function<bool(uint32_t, uint32_t, const fs::path&, int)> walk =
        [&](uint32_t lba, uint32_t size, const fs::path& out, int depth) -> bool {
        if (depth > 16) return true;
        std::vector<uint8_t> d;
        if (!readSectors(f, lba, size, d)) { error = L"Read error in the disc image."; return false; }
        fs::create_directories(out);
        for (uint32_t off = 0; off < size;) {
            const uint8_t len = d[off];
            if (len == 0) { off = (off / kSector + 1) * kSector; continue; }
            const uint8_t* r = &d[off];
            const uint32_t elba = le32(r + 2), esize = le32(r + 10);
            const uint8_t flags = r[25], nameLen = r[32];
            std::string name(reinterpret_cast<const char*>(r + 33), nameLen);
            off += len;
            if (nameLen == 1 && (name[0] == 0 || name[0] == 1)) continue;  // . and ..
            if (auto semi = name.find(';'); semi != std::string::npos) name.resize(semi);
            const fs::path target = out / name;
            if (flags & 2) {
                if (!walk(elba, esize, target, depth + 1)) return false;
                continue;
            }
            std::error_code ec;
            if (fs::exists(target, ec) && fs::file_size(target, ec) == esize) continue;
            std::ofstream o(target, std::ios::binary);
            f.seekg(std::streamoff(elba) * kSector);
            for (uint64_t left = esize; left;) {
                const size_t n = size_t(std::min<uint64_t>(left, copyBuf.size()));
                f.read(copyBuf.data(), n);
                o.write(copyBuf.data(), n);
                left -= n;
            }
            if (!f || !o) { error = L"Could not extract " + target.wstring(); return false; }
        }
        return true;
    };
    return walk(le32(root + 2), le32(root + 10), fs::path(dir), 0);
}

bool unpackDisc(const std::wstring& iso, std::wstring& error) {
    const fs::path game = fs::path(exeDirW()) / L"game";
    std::error_code ec;
    if (fs::exists(game / L"SLUS_202.16", ec) && fs::exists(game / L"DATA" / L"MOVIE", ec)) return true;
    try {
        const std::vector<IsoFile> files = listIsoFiles(iso);
        if (!files.empty() && std::none_of(files.begin(), files.end(), [](const IsoFile& f) { return f.path == "SLUS_202.16"; })) {
            error = L"This is not Devil May Cry (USA) SLUS-20216: SLUS_202.16 is missing from the disc.";
            return false;
        }
        return extractIso(iso, game.wstring(), error);
    } catch (const std::exception& e) {
        const std::string what = e.what();
        error.assign(what.begin(), what.end());
        return false;
    }
}

std::vector<IsoFile> listIsoFiles(const std::wstring& iso) {
    std::vector<IsoFile> files;
    std::ifstream f(fs::path(iso), std::ios::binary);
    std::vector<uint8_t> pvd;
    if (!f || !readSectors(f, 16, kSector, pvd) || pvd[0] != 1 || std::memcmp(&pvd[1], "CD001", 5) != 0) return files;
    std::function<void(uint32_t, uint32_t, const std::string&, int)> walk =
        [&](uint32_t lba, uint32_t size, const std::string& prefix, int depth) {
        std::vector<uint8_t> d;
        if (depth > 16 || !readSectors(f, lba, size, d)) return;
        for (uint32_t off = 0; off < size;) {
            const uint8_t len = d[off];
            if (len == 0) { off = (off / kSector + 1) * kSector; continue; }
            const uint8_t* r = &d[off];
            const uint32_t elba = le32(r + 2), esize = le32(r + 10);
            const uint8_t flags = r[25], nameLen = r[32];
            std::string name(reinterpret_cast<const char*>(r + 33), nameLen);
            off += len;
            if (nameLen == 1 && (name[0] == 0 || name[0] == 1)) continue;
            if (auto semi = name.find(';'); semi != std::string::npos) name.resize(semi);
            if (flags & 2) walk(elba, esize, prefix + name + "/", depth + 1);
            else files.push_back({prefix + name, elba, esize});
        }
    };
    walk(le32(&pvd[156] + 2), le32(&pvd[156] + 10), "", 0);
    return files;
}

}  // namespace app
