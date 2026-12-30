// PS3 disc images: sector source, disc decryption, ISO 9660 / Joliet file list. Used by rfom-discdec and by the
// release's setup program. Holds no keys: the disc key is the user's, and a decrypted image needs none.
#pragma once
#include "aes128.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u32 kSector = 2048;

inline u32 be32(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
inline u32 le32(const u8* p) { return u32(p[3]) << 24 | u32(p[2]) << 16 | u32(p[1]) << 8 | p[0]; }

// ---------------------------------------------------------------------------
// Raw sector source: an image file, or (Windows) a physical drive like \\.\E:
class SectorSource {
public:
    virtual ~SectorSource() = default;
    virtual bool read(u64 lba, u32 count, u8* out) = 0;
};

class FileSource : public SectorSource {
public:
    explicit FileSource(const fs::path& path) : f_(path, std::ios::binary) {}
    bool ok() const { return bool(f_); }
    bool read(u64 lba, u32 count, u8* out) override {
        f_.clear();
        f_.seekg(std::streamoff(lba * kSector));
        f_.read(reinterpret_cast<char*>(out), std::streamsize(u64(count) * kSector));
        return f_.gcount() == std::streamsize(u64(count) * kSector);
    }
private:
    std::ifstream f_;
};

#ifdef _WIN32
class DriveSource : public SectorSource {
public:
    explicit DriveSource(const std::string& path) {
        h_ = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_NO_BUFFERING, nullptr);
    }
    ~DriveSource() override { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    bool ok() const { return h_ != INVALID_HANDLE_VALUE; }
    bool read(u64 lba, u32 count, u8* out) override {
        LARGE_INTEGER off; off.QuadPart = LONGLONG(lba * kSector);
        if (!SetFilePointerEx(h_, off, nullptr, FILE_BEGIN)) return false;
        DWORD want = count * kSector, got = 0;
        // FILE_FLAG_NO_BUFFERING needs a sector-aligned buffer.
        if (!aligned_ || aligned_size_ < want) {
            if (aligned_) VirtualFree(aligned_, 0, MEM_RELEASE);
            aligned_ = static_cast<u8*>(VirtualAlloc(nullptr, want, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            aligned_size_ = want;
        }
        if (!ReadFile(h_, aligned_, want, &got, nullptr) || got != want) return false;
        std::memcpy(out, aligned_, want);
        return true;
    }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    u8* aligned_ = nullptr;
    DWORD aligned_size_ = 0;
};
#endif

// ---------------------------------------------------------------------------
class Disc {
public:
    Disc(SectorSource& src, const u8 key[16]) : src_(src), aes_(key) {}
    // An image that is already decrypted: every sector as it is, whatever the region table says (decrypting
    // tools leave it unchanged).
    explicit Disc(SectorSource& src) : src_(src), aes_(kNoKey), plain_all_(true) {}

    bool init(std::string& err) {
        u8 s0[kSector];
        if (!src_.read(0, 1, s0)) { err = "cannot read sector 0"; return false; }
        u32 n = be32(s0);
        if (n == 0 || n > 255) { err = "sector 0 does not contain a PS3 region table (is this a PS3 disc image?)"; return false; }
        for (u32 i = 0; i < n; i++) plain_.push_back({be32(s0 + 8 + 8 * i), be32(s0 + 12 + 8 * i)});
        return true;
    }
    bool encrypted(u64 lba) const {
        if (plain_all_) return false;
        for (auto& r : plain_) if (lba >= r.first && lba <= r.second) return false;
        return true;
    }
    bool read(u64 lba, u32 count, u8* out) {
        if (!src_.read(lba, count, out)) return false;
        for (u32 k = 0; k < count; k++) {
            u64 s = lba + k;
            if (!encrypted(s)) continue;
            u8 iv[16] = {};
            iv[12] = u8(s >> 24); iv[13] = u8(s >> 16); iv[14] = u8(s >> 8); iv[15] = u8(s);
            aes_.cbc_decrypt(out + u64(k) * kSector, kSector, iv);
        }
        return true;
    }
    const std::vector<std::pair<u32, u32>>& plain_regions() const { return plain_; }

private:
    SectorSource& src_;
    static constexpr u8 kNoKey[16] = {};
    aes::AES128 aes_;
    bool plain_all_ = false;
    std::vector<std::pair<u32, u32>> plain_;
};

// ---------------------------------------------------------------------------
// ISO 9660 (+ Joliet) directory walker with multi-extent support (> 4 GiB files).
struct Extent { u32 lba; u32 size; };
struct Entry {
    std::string path;
    bool dir = false;
    std::vector<Extent> extents;
    u64 size() const { u64 s = 0; for (auto& e : extents) s += e.size; return s; }
};

class Iso {
public:
    explicit Iso(Disc& d) : d_(d) {}

    bool init(std::string& err) {
        u8 vd[kSector];
        std::optional<std::pair<u32, u32>> pri, jol;
        for (u32 lba = 16; lba < 64; lba++) {
            if (!d_.read(lba, 1, vd)) { err = "cannot read volume descriptors"; return false; }
            if (std::memcmp(vd + 1, "CD001", 5) != 0) { err = "no ISO 9660 volume descriptor (wrong disc key?)"; return false; }
            if (vd[0] == 255) break;
            if (vd[0] == 1) { pri = {le32(vd + 156 + 2), le32(vd + 156 + 10)}; volume_sectors_ = le32(vd + 80); }
            if (vd[0] == 2 && vd[88] == '%' && vd[89] == '/' && (vd[90] == '@' || vd[90] == 'C' || vd[90] == 'E'))
                jol = {le32(vd + 156 + 2), le32(vd + 156 + 10)};
        }
        if (!pri && !jol) { err = "no primary volume descriptor"; return false; }
        joliet_ = jol.has_value();
        auto root = joliet_ ? *jol : *pri;
        return walk(root.first, root.second, "", err, 0);
    }
    const std::vector<Entry>& entries() const { return entries_; }
    u32 volume_sectors() const { return volume_sectors_; }
    const Entry* find(const std::string& path) const {
        for (auto& e : entries_) {
            if (e.path.size() != path.size()) continue;
            bool eq = true;
            for (size_t i = 0; i < path.size() && eq; i++) eq = std::tolower(u8(e.path[i])) == std::tolower(u8(path[i]));
            if (eq) return &e;
        }
        return nullptr;
    }

private:
    std::string decode_name(const u8* p, u32 len) const {
        std::string s;
        if (joliet_) {
            for (u32 i = 0; i + 1 < len; i += 2) {
                u16 c = u16(p[i] << 8 | p[i + 1]);
                if (c < 0x80) s.push_back(char(c));
                else if (c < 0x800) { s.push_back(char(0xC0 | (c >> 6))); s.push_back(char(0x80 | (c & 63))); }
                else { s.push_back(char(0xE0 | (c >> 12))); s.push_back(char(0x80 | ((c >> 6) & 63))); s.push_back(char(0x80 | (c & 63))); }
            }
        } else {
            s.assign(reinterpret_cast<const char*>(p), len);
        }
        if (auto semi = s.find(';'); semi != std::string::npos) s.resize(semi);
        if (!s.empty() && s.back() == '.') s.pop_back();
        return s;
    }

    bool walk(u32 lba, u32 size, const std::string& prefix, std::string& err, int depth) {
        if (depth > 32) { err = "directory nesting too deep"; return false; }
        std::vector<u8> buf((size + kSector - 1) / kSector * kSector);
        if (!d_.read(lba, u32(buf.size() / kSector), buf.data())) { err = "cannot read directory"; return false; }
        std::vector<std::pair<u32, u32>> subdirs;
        std::vector<std::string> subnames;
        for (size_t o = 0; o < size;) {
            u8 len = buf[o];
            if (len == 0) { o = (o / kSector + 1) * kSector; continue; }
            const u8* r = &buf[o];
            u32 ext = le32(r + 2), dlen = le32(r + 10);
            u8 flags = r[25], nlen = r[32];
            o += len;
            if (nlen == 1 && (r[33] == 0 || r[33] == 1)) continue; // "." and ".."
            std::string name = decode_name(r + 33, nlen);
            std::string path = prefix.empty() ? name : prefix + "/" + name;
            if (flags & 2) {
                subdirs.push_back({ext, dlen}); subnames.push_back(path);
                entries_.push_back({path, true, {}});
                continue;
            }
            if (!entries_.empty() && pending_multi_ && entries_.back().path == path) {
                entries_.back().extents.push_back({ext, dlen});
            } else {
                entries_.push_back({path, false, {{ext, dlen}}});
            }
            pending_multi_ = (flags & 0x80) != 0;
        }
        for (size_t k = 0; k < subdirs.size(); k++)
            if (!walk(subdirs[k].first, subdirs[k].second, subnames[k], err, depth + 1)) return false;
        return true;
    }

    Disc& d_;
    bool joliet_ = false;
    bool pending_multi_ = false;
    u32 volume_sectors_ = 0;
    std::vector<Entry> entries_;
};

// ---------------------------------------------------------------------------
inline bool parse_key(const std::string& arg, u8 key[16], std::string& err) {
    std::string text = arg;
    if (fs::exists(arg)) {
        std::ifstream in(arg, std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(in)), {});
        if (data.size() == 16) { std::memcpy(key, data.data(), 16); return true; } // raw binary key
        text = data;
    }
    std::string hex;
    for (char c : text) if (std::isxdigit(u8(c))) hex.push_back(c);
    if (hex.size() != 32) { err = "disc key must be 32 hex characters (or a 16-byte binary .dkey file)"; return false; }
    for (int i = 0; i < 16; i++) key[i] = u8(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return true;
}

inline bool read_file(Disc& d, const Entry& e, u64 max_bytes, std::vector<u8>& out) {
    out.clear();
    u64 want = std::min<u64>(e.size(), max_bytes);
    std::vector<u8> buf(kSector * 64);
    for (auto& x : e.extents) {
        u64 left = std::min<u64>(x.size, want - out.size());
        u64 lba = x.lba;
        while (left) {
            u32 n = u32(std::min<u64>((left + kSector - 1) / kSector, 64));
            if (!d.read(lba, n, buf.data())) return false;
            u64 take = std::min<u64>(left, u64(n) * kSector);
            out.insert(out.end(), buf.begin(), buf.begin() + take);
            left -= take; lba += n;
        }
        if (out.size() >= want) break;
    }
    return true;
}


// Copies one file of the image out. `on_data` sees every piece (hashes, progress).
inline bool extract_file(Disc& d, const Entry& e, const fs::path& to, std::string& err,
                         const std::function<void(const u8*, size_t)>& on_data = nullptr) {
    std::ofstream f(to, std::ios::binary);
    if (!f) { err = "cannot create the file"; return false; }
    std::vector<u8> buf(kSector * 512);
    for (auto& x : e.extents) {
        u64 left = x.size, lba = x.lba;
        while (left) {
            u32 n = u32(std::min<u64>((left + kSector - 1) / kSector, 512));
            if (!d.read(lba, n, buf.data())) { err = "read error at sector " + std::to_string(lba); return false; }
            u64 take = std::min<u64>(left, u64(n) * kSector);
            f.write(reinterpret_cast<char*>(buf.data()), std::streamsize(take));
            if (!f) { err = "write error (is the drive full?)"; return false; }
            if (on_data) on_data(buf.data(), size_t(take));
            left -= take; lba += n;
        }
    }
    f.close();
    if (!f) { err = "write error (is the drive full?)"; return false; }
    return true;
}

// The names in an image come from the image: true only for a path that stays inside the folder it is put in.
inline bool safe_path(const std::string& p) {
    if (p.empty() || p.front() == '/' || p.find_first_of(":\\") != std::string::npos) return false;
    return ("/" + p + "/").find("/../") == std::string::npos;
}
