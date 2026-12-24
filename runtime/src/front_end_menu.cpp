// Resistance 2's main menu on the PC (BCES00226): single player only, PC SETTINGS, EXIT TO DESKTOP.
//
// The main menu is Scaleform (scaleform/mainmenu.swf in global_cached.psarc, ActionScript 2): its
// first frame builds `mainArray` (the tabs CAMPAIGN / COOPERATIVE / COMPETITIVE / COMMUNITY /
// OPTIONS) and `subArray` (per tab the entries [label tag, FSCommand, argument, enabled]); Enter
// on an entry calls fscommand(command, argument), which reaches the game's FSCommand dispatcher
// FUN_00769378 (r3 = the movie view, r4 = command, r5 = argument). Labels are text tags the swf
// localizes with fscommand("Localize2", "TAG:localized_str"); the game answers with
// GFxMovieView::SetVariable (vtable +0x30: movie, path, GFxValue*, 1; GFxValue = u32 type at +0,
// value at +8, type 4 = string pointer).
//
// GFx opens "/scaleform/<name>.swf" through the game's own file opener, which reads it from
// global_cached.psarc (FIOS: cellFs reads, zlib blocks inflated by the Edge SPU task; the
// cellFsStat("/scaleform/...") lines in the logs are only GFx asking for the file's time). At start
// the runtime reads mainmenu.swf and bottombar.swf from the user's own global_cached.psarc, checks
// them (size and FNV-1a hash of BCES00226's files, and every patched action's opcode), rewrites
// their ActionScript and serves the archive through a cell_fs overlay (fs_add_overlay): the two
// TOC entries and their block-size slots point at the rewritten files, compressed again into one
// zlib block each past the archive's end. Nothing derived from the disc is written to disk and
// nothing from it is in the repository; the code below holds offsets, checks and our own bytecode.
// FIOS's disc cache then lives in a system cache of its own (<title>_menu, sync_disc_cache).
//
// mainmenu.swf (main DoAction tag at 0x1D6D): the tabs become CAMPAIGN / OPTIONS / PC SETTINGS /
// EXIT TO DESKTOP (OPTIONS without PSP Remote Play), the ALLIES button tip goes, the help line
// follows the new tabs, and Left / Right / Enter on a PC SETTINGS entry send
// fscommand("RfomSet", "<key>[:+1|-1]"); the hook below changes the setting, saves it and answers
// with the entry's new label in `rfom_str`, which the swf's RfomRefresh() puts into the list.
// RFOM_ text tags are answered by the hook (the game's own Localize2 then sees an empty command).
// bottombar.swf (DoAction at 0x69F): the player-2 START / LOGIN hint is hidden.
//
// PC settings: <user>/pc_settings.ini, applied at start as the RFOM_ environment variables the
// renderer reads (a variable already set in the environment wins and is not overridden). Live:
// the frame-rate target, V-sync, and the ray-traced features that were on at start (g_rt_off, as
// F5 / F6 / F7); the others show a * in the menu until the next start.
// RFOM_FRONT_END=0: the game's own menu (no overlay).
#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace rfom {
extern std::atomic<u32> g_rt_off;  // rsx_d3d12.cpp: bit 0 RTAO, 1 RTSHADOW, 2 RTREFLECT switched off
}

namespace rfom::hle {

namespace {

namespace fs = std::filesystem;

// --- PC settings ----------------------------------------------------------------------------

struct Setting {
    const char* key;    // in pc_settings.ini and the RfomSet argument
    const char* env;    // the RFOM_ variable the renderer reads
    const char* label;  // menu text
    std::vector<int> values;
    int value = 0;      // chosen (saved)
    int running = 0;    // in effect since the start
};

std::mutex g_settings_mutex;
fs::path g_settings_file;
std::vector<Setting> g_settings = {
    // (the menu's column fits ~15 characters: label, value and the restart mark)
    {"res_scale", "RFOM_RES_SCALE", "RESOLUTION", {1, 2, 3, 4}},
    {"fps", "RFOM_FPS", "FRAME RATE", {30, 60}},
    {"rtao", "RFOM_RTAO", "RT AO", {0, 1}},
    {"rtshadow", "RFOM_RTSHADOW", "RT SHADOWS", {0, 1}},
    {"rtreflect", "RFOM_RTREFLECT", "RT WATER", {0, 1}},
    {"vsync", "RFOM_VSYNC", "V-SYNC", {0, 1}},
    {"hdr", "RFOM_HDR", "HDR", {0, 1}},
};
std::atomic<float> g_fps_period{0.0f};  // 0 = the game's own frame limiter
std::atomic<bool> g_vsync{false};

Setting* find_setting(const std::string& key) {
    for (auto& s : g_settings)
        if (key == s.key) return &s;
    return nullptr;
}

// The setting's value as the renderer reads its variable.
int value_from_env(const Setting& s, const char* e) {
    const std::string k = s.key;
    if (k == "res_scale") { const int v = std::atoi(e); return v >= 1 && v <= 4 ? v : 1; }
    if (k == "fps") { const float f = float(std::atof(e)); return f >= 10.0f && f <= 1000.0f ? int(f + 0.5f) : 30; }
    if (k == "rtao" || k == "rtreflect") return std::atof(e) > 0.0 ? 1 : 0;
    return *e == '1' ? 1 : 0;
}

bool live(const Setting& s) {
    const std::string k = s.key;
    if (k == "fps" || k == "vsync") return true;
    if (k == "rtao" || k == "rtshadow" || k == "rtreflect") return s.running != 0;  // g_rt_off
    return false;
}

std::string label_of(const Setting& s) {
    const std::string k = s.key;
    char v[32];
    if (k == "res_scale") std::snprintf(v, sizeof v, "%dX", s.value);
    else if (k == "fps") std::snprintf(v, sizeof v, "%d", s.value);
    else std::snprintf(v, sizeof v, "%s", s.value ? "ON" : "OFF");
    std::string r = std::string(s.label) + " " + v;
    if (s.value != s.running && !live(s)) r += " *";  // at the next start
    return r;
}

void save_settings() {
    std::ofstream o(g_settings_file, std::ios::trunc);
    if (!o) { log(Log::Warn, "pc settings: cannot write %s", path_utf8(g_settings_file).c_str()); return; }
    o << "# Resistance 2 PC settings (main menu > PC SETTINGS). An RFOM_ environment variable of the\n"
         "# same setting, when set, overrides the value here.\n";
    for (const auto& s : g_settings) o << s.key << "=" << s.value << "\n";
}

void apply_live(const Setting& s) {
    const std::string k = s.key;
    if (k == "fps") {
        // 30: the game's own period (also undoes a 60 target applied in gameplay)
        g_fps_period.store(1.0f / float(s.value), std::memory_order_relaxed);
    } else if (k == "vsync") {
        g_vsync.store(s.value != 0, std::memory_order_relaxed);
    } else if (s.running) {
        const u32 bit = k == "rtao" ? 1u : k == "rtshadow" ? 2u : 4u;
        if (s.value) g_rt_off.fetch_and(~bit);
        else g_rt_off.fetch_or(bit);
    }
}

// --- Inflate / deflate (RFC 1950 / 1951) for the psarc's zlib blocks ----------------------------

constexpr u16 lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr u8 lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr u16 dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                           4097, 6145, 8193, 12289, 16385, 24577};
constexpr u8 dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

class Inflate {
public:
    Inflate(const u8* src, size_t n, std::vector<u8>& out) : src_(src), n_(n), out_(out) {}
    bool run() {
        if (n_ < 2 || (src_[0] & 0x0F) != 8) return false;
        pos_ = 2;  // zlib header; the Adler-32 at the end is not checked
        for (;;) {
            const u32 last = bits(1), type = bits(2);
            if (err_) return false;
            if (type == 0) { if (!stored()) return false; }
            else if (type == 1) { if (!fixed()) return false; }
            else if (type == 2) { if (!dynamic()) return false; }
            else return false;
            if (last) return !err_;
        }
    }

private:
    struct Huff { u16 count[16]; u16 sym[320]; };
    const u8* src_;
    size_t n_, pos_ = 0;
    u32 buf_ = 0, cnt_ = 0;
    bool err_ = false;
    std::vector<u8>& out_;

    u32 bits(u32 k) {
        while (cnt_ < k) {
            if (pos_ >= n_) { err_ = true; return 0; }
            buf_ |= u32(src_[pos_++]) << cnt_;
            cnt_ += 8;
        }
        const u32 v = buf_ & ((1u << k) - 1);
        buf_ >>= k;
        cnt_ -= k;
        return v;
    }
    static void build(Huff& h, const u8* lens, int num) {
        std::memset(h.count, 0, sizeof h.count);
        for (int i = 0; i < num; i++) h.count[lens[i]]++;
        h.count[0] = 0;
        u16 offs[16] = {};
        for (int i = 1; i < 15; i++) offs[i + 1] = u16(offs[i] + h.count[i]);
        for (int i = 0; i < num; i++)
            if (lens[i]) h.sym[offs[lens[i]]++] = u16(i);
    }
    int decode(const Huff& h) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; len++) {
            code |= int(bits(1));
            const int count = h.count[len];
            if (code - count < first) return h.sym[index + (code - first)];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        err_ = true;
        return -1;
    }
    bool stored() {
        buf_ = 0;
        cnt_ = 0;
        if (pos_ + 4 > n_) return false;
        const u32 len = src_[pos_] | src_[pos_ + 1] << 8;
        pos_ += 4;
        if (pos_ + len > n_) return false;
        out_.insert(out_.end(), src_ + pos_, src_ + pos_ + len);
        pos_ += len;
        return true;
    }
    bool codes(const Huff& lit, const Huff& dist) {
        for (;;) {
            int sym = decode(lit);
            if (sym < 0 || err_) return false;
            if (sym < 256) { out_.push_back(u8(sym)); continue; }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) return false;
            const u32 len = lbase[sym] + bits(lext[sym]);
            const int ds = decode(dist);
            if (ds < 0 || ds >= 30) return false;
            const u32 d = dbase[ds] + bits(dext[ds]);
            if (err_ || d > out_.size()) return false;
            const size_t from = out_.size() - d;
            for (u32 i = 0; i < len; i++) out_.push_back(out_[from + i]);
        }
    }
    bool fixed() {
        u8 lens[288];
        int i = 0;
        for (; i < 144; i++) lens[i] = 8;
        for (; i < 256; i++) lens[i] = 9;
        for (; i < 280; i++) lens[i] = 7;
        for (; i < 288; i++) lens[i] = 8;
        Huff lit, dist;
        build(lit, lens, 288);
        u8 dl[30];
        std::memset(dl, 5, sizeof dl);
        build(dist, dl, 30);
        return codes(lit, dist);
    }
    bool dynamic() {
        static const u8 order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const int nlen = int(bits(5)) + 257, ndist = int(bits(5)) + 1, ncode = int(bits(4)) + 4;
        if (err_ || nlen > 286 || ndist > 30) return false;
        u8 lens[320] = {};
        for (int i = 0; i < ncode; i++) lens[order[i]] = u8(bits(3));
        Huff lencode;
        build(lencode, lens, 19);
        std::memset(lens, 0, sizeof lens);
        int i = 0;
        while (i < nlen + ndist) {
            const int sym = decode(lencode);
            if (sym < 0 || err_) return false;
            if (sym < 16) { lens[i++] = u8(sym); continue; }
            u8 v = 0;
            u32 rep;
            if (sym == 16) {
                if (i == 0) return false;
                v = lens[i - 1];
                rep = 3 + bits(2);
            } else if (sym == 17) {
                rep = 3 + bits(3);
            } else {
                rep = 11 + bits(7);
            }
            if (i + int(rep) > nlen + ndist) return false;
            while (rep--) lens[i++] = v;
        }
        Huff lit, dist;
        build(lit, lens, nlen);
        build(dist, lens + nlen, ndist);
        return codes(lit, dist);
    }
};

// A zlib stream (fixed Huffman codes, greedy LZ77): the patched menu files go back into the psarc
// as ordinary compressed blocks.
std::vector<u8> deflate(const std::vector<u8>& in) {
    std::vector<u8> out = {0x78, 0x01};
    u32 buf = 0;
    int cnt = 0;
    auto put = [&](u32 v, int n) {
        buf |= v << cnt;
        cnt += n;
        while (cnt >= 8) { out.push_back(u8(buf)); buf >>= 8; cnt -= 8; }
    };
    auto huff = [&](u32 code, int len) {  // Huffman codes go out most significant bit first
        u32 r = 0;
        for (int i = 0; i < len; i++) r |= ((code >> i) & 1) << (len - 1 - i);
        put(r, len);
    };
    auto sym = [&](int s) {
        if (s < 144) huff(0x30 + s, 8);
        else if (s < 256) huff(0x190 + s - 144, 9);
        else if (s < 280) huff(s - 256, 7);
        else huff(0xC0 + s - 280, 8);
    };
    put(1, 1);  // final block
    put(1, 2);  // fixed codes
    const size_t n = in.size();
    std::vector<int> head(1 << 15, -1), prev(n, -1);
    auto hash = [&](size_t p) { return ((in[p] << 10) ^ (in[p + 1] << 5) ^ in[p + 2]) & 0x7FFF; };
    auto add = [&](size_t p) {
        if (p + 3 > n) return;
        const int h = hash(p);
        prev[p] = head[h];
        head[h] = int(p);
    };
    size_t i = 0;
    while (i < n) {
        int best = 0, dist = 0;
        if (i + 3 <= n) {
            int steps = 0;
            for (int c = head[hash(i)]; c >= 0 && i - size_t(c) <= 32768 && steps < 256; c = prev[c], steps++) {
                const size_t lim = std::min<size_t>(258, n - i);
                size_t l = 0;
                while (l < lim && in[size_t(c) + l] == in[i + l]) l++;
                if (int(l) > best) { best = int(l); dist = int(i - size_t(c)); if (l == lim) break; }
            }
        }
        if (best >= 3) {
            int k = best == 258 ? 28 : 27;
            while (best != 258 && lbase[k] > best) k--;
            sym(257 + k);
            put(u32(best - lbase[k]), lext[k]);
            int d = 29;
            while (dbase[d] > dist) d--;
            huff(u32(d), 5);
            put(u32(dist - dbase[d]), dext[d]);
            for (int k2 = 0; k2 < best; k2++) add(i + k2);
            i += size_t(best);
        } else {
            sym(in[i]);
            add(i);
            i++;
        }
    }
    sym(256);
    if (cnt) out.push_back(u8(buf));
    u32 a = 1, b = 0;
    for (u8 c : in) { a = (a + c) % 65521; b = (b + a) % 65521; }
    const u32 adler = b << 16 | a;
    for (int k = 3; k >= 0; k--) out.push_back(u8(adler >> (8 * k)));
    return out;
}

// --- PSARC: files by their manifest path -------------------------------------------------------

struct Psarc {
    std::ifstream f;
    u64 file_size = 0;
    u32 entry_size = 0, entries = 0, block = 0, per = 2;
    std::vector<u8> toc;  // from file offset 32
    size_t sizes_at = 0;  // the block-size table, in `toc`
    std::vector<std::string> names;

    bool open(const fs::path& archive) {
        std::error_code ec;
        file_size = u64(fs::file_size(archive, ec));
        f.open(archive, std::ios::binary);
        u8 h[32];
        if (ec || !f || !f.read(reinterpret_cast<char*>(h), 32) || read_be32(h) != 0x50534152u /* PSAR */ ||
            read_be32(h + 8) != 0x7A6C6962u /* zlib */)
            return false;
        const u32 toc_len = read_be32(h + 12);
        entry_size = read_be32(h + 16);
        entries = read_be32(h + 20);
        block = read_be32(h + 24);
        if (toc_len < 32 || toc_len > (64u << 20) || entry_size < 30 || entries == 0 || block == 0) return false;
        toc.resize(toc_len - 32);
        if (!f.read(reinterpret_cast<char*>(toc.data()), std::streamsize(toc.size()))) return false;
        per = block <= 0x10000 ? 2 : block <= 0x1000000 ? 3 : 4;
        sizes_at = size_t(entries) * entry_size;
        auto manifest = read(0);
        if (!manifest) return false;
        size_t s = 0;
        while (s < manifest->size()) {  // the manifest's n-th name is entry n
            size_t e = s;
            while (e < manifest->size() && (*manifest)[e] != '\n') e++;
            names.emplace_back(reinterpret_cast<const char*>(manifest->data() + s), e - s);
            s = e + 1;
        }
        return true;
    }
    int find(const std::string& name) const {
        for (size_t k = 0; k < names.size(); k++)
            if (names[k] == name) return int(k) + 1;
        return -1;
    }
    size_t entry_at(int i) const { return size_t(i) * entry_size; }
    u64 size_of(int i) const { const size_t e = entry_at(i); return u64(toc[e + 20]) << 32 | read_be32(&toc[e + 21]); }
    std::optional<std::vector<u8>> read(int i) {
        const size_t e = entry_at(i);
        if (i < 0 || e + 30 > toc.size()) return std::nullopt;
        u32 bi = read_be32(&toc[e + 16]);
        const u64 size = size_of(i);
        u64 pos = u64(toc[e + 25]) << 32 | read_be32(&toc[e + 26]);
        if (size > (64u << 20)) return std::nullopt;
        std::vector<u8> out, blk;
        while (out.size() < size) {
            const size_t at = sizes_at + size_t(bi) * per;
            if (at + per > toc.size()) return std::nullopt;
            u32 bs = 0;
            for (u32 k = 0; k < per; k++) bs = bs << 8 | toc[at + k];
            if (bs == 0) bs = block;  // a block stored whole
            blk.resize(bs);
            f.seekg(std::streamoff(pos));
            if (!f.read(reinterpret_cast<char*>(blk.data()), bs)) return std::nullopt;
            pos += bs;
            bi++;
            if (bs == block || blk[0] != 0x78) {
                out.insert(out.end(), blk.begin(), blk.begin() + std::min<u64>(bs, size - out.size()));
                continue;
            }
            if (!Inflate(blk.data(), blk.size(), out).run()) return std::nullopt;
        }
        out.resize(size_t(size));
        return out;
    }
    // Entry i becomes `data` in one compressed block appended to the overlay's tail (it keeps its
    // first block-size slot; data that does not fit one block is refused).
    bool replace(int i, const std::vector<u8>& data, FileOverlay& ov) {
        const size_t e = entry_at(i);
        if (i < 0 || e + 30 > toc.size() || data.size() > block || per != 2) return false;
        std::vector<u8> z = deflate(data), check;
        if (z.size() >= data.size() || !Inflate(z.data(), z.size(), check).run() || check != data) return false;
        const u64 off = file_size + ov.tail.size();
        ov.tail.insert(ov.tail.end(), z.begin(), z.end());
        std::vector<u8> ent(toc.begin() + std::ptrdiff_t(e), toc.begin() + std::ptrdiff_t(e + 30));
        const u64 size = data.size();
        for (int k = 0; k < 5; k++) ent[20 + k] = u8(size >> (8 * (4 - k)));
        for (int k = 0; k < 5; k++) ent[25 + k] = u8(off >> (8 * (4 - k)));
        ov.patches.push_back({32 + e, ent});
        const size_t slot = sizes_at + size_t(read_be32(&toc[e + 16])) * per;
        ov.patches.push_back({32 + slot, {u8(z.size() >> 8), u8(z.size())}});
        return true;
    }
};

// --- ActionScript 2 bytecode: parse, edit, write back ------------------------------------------

struct Act {
    u8 op = 0;
    std::vector<u8> d;  // payload of ops >= 0x80
    int tgt = -1;       // Jump / If: index of the target action (== size: the end)
    int end = -1;       // DefineFunction / DefineFunction2 / With: index of the first action after the body
    int lbl = -1;       // while building: the label a Jump / If goes to
};
using Code = std::vector<Act>;

bool is_branch(u8 op) { return op == 0x99 || op == 0x9D; }
bool has_body(u8 op) { return op == 0x9B || op == 0x8E || op == 0x94; }
u32 act_size(const Act& a) { return a.op >= 0x80 ? 3 + u32(a.d.size()) : 1; }

// Parses an action block; `offs` gets each action's offset in it.
bool parse_actions(const u8* p, size_t n, Code& out, std::vector<u32>& offs) {
    size_t i = 0;
    while (i < n) {
        Act a;
        a.op = p[i];
        if (a.op == 0x8F) return false;  // Try blocks are not handled
        if (a.op >= 0x80) {
            if (i + 3 > n) return false;
            const size_t len = p[i + 1] | p[i + 2] << 8;
            if (i + 3 + len > n) return false;
            a.d.assign(p + i + 3, p + i + 3 + len);
        }
        offs.push_back(u32(i));
        i += act_size(a);
        out.push_back(std::move(a));
    }
    auto index_of = [&](s64 off) -> int {
        if (off == s64(n)) return int(out.size());
        auto it = std::lower_bound(offs.begin(), offs.end(), u32(off));
        return off >= 0 && it != offs.end() && *it == u32(off) ? int(it - offs.begin()) : -1;
    };
    for (size_t k = 0; k < out.size(); k++) {
        Act& a = out[k];
        const s64 next = s64(offs[k]) + act_size(a);
        if (is_branch(a.op)) {
            if (a.d.size() != 2) return false;
            a.tgt = index_of(next + s16(u16(a.d[0] | a.d[1] << 8)));
            if (a.tgt < 0) return false;
        }
        if (has_body(a.op)) {
            if (a.d.size() < 2) return false;
            a.end = index_of(next + (a.d[a.d.size() - 2] | a.d.back() << 8));
            if (a.end < 0) return false;
        }
    }
    return true;
}

bool write_actions(const Code& c, std::vector<u8>& out) {
    std::vector<u32> off(c.size() + 1, 0);
    for (size_t k = 0; k < c.size(); k++) off[k + 1] = off[k] + act_size(c[k]);
    for (size_t k = 0; k < c.size(); k++) {
        Act a = c[k];
        if (is_branch(a.op)) {
            if (a.tgt < 0 || size_t(a.tgt) > c.size()) return false;
            const s64 rel = s64(off[a.tgt]) - s64(off[k + 1]);
            if (rel < -32768 || rel > 32767) return false;
            a.d = {u8(rel), u8(u64(rel) >> 8)};
        }
        if (has_body(a.op)) {
            if (a.end < 0 || size_t(a.end) > c.size() || a.end <= int(k)) return false;
            const u32 size = off[a.end] - off[k + 1];
            if (size > 0xFFFF) return false;
            a.d[a.d.size() - 2] = u8(size);
            a.d[a.d.size() - 1] = u8(size >> 8);
        }
        out.push_back(a.op);
        if (a.op >= 0x80) {
            out.push_back(u8(a.d.size()));
            out.push_back(u8(a.d.size() >> 8));
            out.insert(out.end(), a.d.begin(), a.d.end());
        }
    }
    return true;
}

// Replaces `count` actions at `at` by `code` (its targets / bodies are indices into `code`).
// Branches to `at` go to the new code; branches to an action after the range follow it; nothing
// may branch into the middle of the range or have a body that ends there.
bool splice(Code& c, int at, int count, Code code) {
    if (count <= 0) return false;
    const int grow = int(code.size()) - count;
    for (auto& a : c) {
        if (a.tgt > at && a.tgt < at + count) return false;
        if (a.end > at && a.end < at + count) return false;
        if (a.tgt >= at + count) a.tgt += grow;
        if (a.end >= at + count) a.end += grow;
    }
    for (auto& a : code) {
        if (a.tgt >= 0) a.tgt += at;
        if (a.end >= 0) a.end += at;
    }
    c.erase(c.begin() + at, c.begin() + at + count);
    c.insert(c.begin() + at, code.begin(), code.end());
    return true;
}
// Inserts `code` before action `at`, reached only by falling through from the action before it:
// branches to `at` skip it, a body that ends at `at` does not include it.
bool insert(Code& c, int at, Code code) {
    const int grow = int(code.size());
    for (auto& a : c) {
        if (a.tgt >= at) a.tgt += grow;
        if (a.end > at) a.end += grow;
    }
    for (auto& a : code) {
        if (a.tgt >= 0) a.tgt += at;
        if (a.end >= 0) a.end += at;
    }
    c.insert(c.begin() + at, code.begin(), code.end());
    return true;
}

// Builds new bytecode.
class Asm {
public:
    struct V {
        u8 type;
        std::string s;
        s32 i = 0;
    };
    static V str(const std::string& s) { return {0, s}; }
    static V num(s32 v) { return {7, {}, v}; }
    static V boolean(bool b) { return {5, {}, b ? 1 : 0}; }
    static V undef() { return {3, {}}; }

    Code code;

    Asm& op(u8 o) { code.push_back({o}); return *this; }
    Asm& push(std::initializer_list<V> vs) {
        Act a{0x96};
        for (const V& v : vs) {
            a.d.push_back(v.type);
            if (v.type == 0) { a.d.insert(a.d.end(), v.s.begin(), v.s.end()); a.d.push_back(0); }
            else if (v.type == 7) for (int k = 0; k < 4; k++) a.d.push_back(u8(u32(v.i) >> (8 * k)));
            else if (v.type == 5) a.d.push_back(u8(v.i));
        }
        code.push_back(std::move(a));
        return *this;
    }
    // GetVariable name, then GetMember for each further name
    Asm& path(std::initializer_list<const char*> names) {
        bool first = true;
        for (const char* n : names) {
            push({str(n)});
            op(first ? 0x1C : 0x4E);
            first = false;
        }
        return *this;
    }
    Asm& get_url(const std::string& url, const std::string& target) {
        Act a{0x83};
        a.d.insert(a.d.end(), url.begin(), url.end());
        a.d.push_back(0);
        a.d.insert(a.d.end(), target.begin(), target.end());
        a.d.push_back(0);
        code.push_back(std::move(a));
        return *this;
    }
    int label() { labels_.push_back(-1); return int(labels_.size()) - 1; }
    Asm& bind(int l) { labels_[l] = int(code.size()); return *this; }
    Asm& branch(u8 o, int l) { Act a{o, {0, 0}}; a.lbl = l; code.push_back(std::move(a)); return *this; }
    // DefineFunction (v1) name(params): the body is what follows until end_function()
    int begin_function(const std::string& name, std::initializer_list<const char*> params) {
        Act a{0x9B};
        a.d.insert(a.d.end(), name.begin(), name.end());
        a.d.push_back(0);
        a.d.push_back(u8(params.size()));
        a.d.push_back(0);
        for (const char* p : params) { a.d.insert(a.d.end(), p, p + std::strlen(p)); a.d.push_back(0); }
        a.d.push_back(0);
        a.d.push_back(0);
        code.push_back(std::move(a));
        return int(code.size()) - 1;
    }
    Asm& end_function(int f) { code[f].end = int(code.size()); return *this; }
    Code done() {
        for (auto& a : code)
            if (a.lbl >= 0) { a.tgt = labels_[a.lbl]; a.lbl = -1; }
        return std::move(code);
    }

private:
    std::vector<int> labels_;
};

using A = Asm;
constexpr u8 kGetVariable = 0x1C, kSetVariable = 0x1D, kGetMember = 0x4E, kSetMember = 0x4F, kCallFunction = 0x3D,
             kCallMethod = 0x52, kPop = 0x17, kReturn = 0x3E, kInitArray = 0x42, kDefineLocal = 0x3C, kEquals2 = 0x49,
             kNot = 0x12, kAdd2 = 0x47, kIf = 0x9D, kGetUrl2 = 0x9A;

// A patched action: absolute file offset of the action and its expected opcode.
struct Site {
    u32 file_off;
    u8 op;
};

// One top-level DoAction tag of a swf: its action block parsed, with offsets in the file.
struct SwfAction {
    std::vector<u8>* swf = nullptr;
    u32 tag_off = 0, body_off = 0, body_len = 0;
    Code code;
    std::vector<u32> offs;  // file offsets
    bool ok = false;

    SwfAction(std::vector<u8>& f, u32 tag) : swf(&f), tag_off(tag) {
        if (tag + 6 > f.size()) return;
        const u16 h = u16(f[tag] | f[tag + 1] << 8);
        if ((h >> 6) != 12) return;  // DoAction
        body_len = h & 0x3F;
        body_off = tag + 2;
        if (body_len == 0x3F) { body_len = f[tag + 2] | f[tag + 3] << 8 | f[tag + 4] << 16 | u32(f[tag + 5]) << 24; body_off = tag + 6; }
        if (body_off + body_len > f.size()) return;
        if (!parse_actions(f.data() + body_off, body_len, code, offs)) return;
        for (u32& o : offs) o += body_off;
        ok = true;
    }
    // index of the action at a file offset, if it has the expected opcode
    int at(Site s) const {
        auto it = std::lower_bound(offs.begin(), offs.end(), s.file_off);
        if (it == offs.end() || *it != s.file_off) return -1;
        const int i = int(it - offs.begin());
        return code[i].op == s.op ? i : -1;
    }
    // writes the edited block back into the file (tag length and the header's file length)
    bool commit() {
        std::vector<u8> body;
        if (!write_actions(code, body)) return false;
        std::vector<u8>& f = *swf;
        const u32 old_end = body_off + body_len;
        std::vector<u8> tag = {u8(12 << 6 | 0x3F), u8((12 << 6 | 0x3F) >> 8)};
        for (int k = 0; k < 4; k++) tag.push_back(u8(u32(body.size()) >> (8 * k)));
        tag.insert(tag.end(), body.begin(), body.end());
        std::vector<u8> out(f.begin(), f.begin() + tag_off);
        out.insert(out.end(), tag.begin(), tag.end());
        out.insert(out.end(), f.begin() + old_end, f.end());
        const u32 len = u32(out.size());
        for (int k = 0; k < 4; k++) out[4 + k] = u8(len >> (8 * k));
        f.swap(out);
        return true;
    }
};

u64 fnv1a(const std::vector<u8>& d) {
    u64 h = 0xcbf29ce484222325ull;
    for (u8 c : d) { h ^= c; h *= 0x100000001b3ull; }
    return h;
}

// An entry of a sub list: [label tag, FSCommand, argument, enabled] (pushed in reverse)
void item(Asm& a, const char* tag, const char* command, const char* arg) {
    a.push({A::boolean(true), A::str(arg), A::str(command), A::str(tag), A::num(4)}).op(kInitArray);
}

// mainmenu.swf of BCES00226 (44 643 bytes): see the file comment. Offsets are file offsets of
// actions in the main DoAction tag (0x1D6D).
bool patch_main_menu(std::vector<u8>& f) {
    if (f.size() != 44643 || fnv1a(f) != 0x5D7320A7125DFF27ull) return false;
    SwfAction m(f, 0x1D6D);
    if (!m.ok) return false;
    const Site kAlliesTip{0x2F74, 0x96};        // SetButtonTips: AddButtonTip "triangle|" ALLIES (6 actions)
    const Site kCompOffline{0x2B8E, 0x96};      // Init: if (!compOfflineAvailable) subArray[2].pop() (Push, GetVariable)
    const Site kMsgMain0{0x30C2, 0x96};         // DetermineMessage, main tab 0 (it names COOPERATIVE / COMPETITIVE)
    const Site kMsgMain[3] = {{0x30CD, 0x96}, {0x30D8, 0x96}, {0x30E3, 0x96}};  // main tabs 1-3
    const Site kMsgSub[3] = {{0x317C, 0x96}, {0x3187, 0x96}, {0x3192, 0x96}};   // and their sub lists
    const Site kDownLimit{0x4683, 0x96};        // onKeyDown, down: SetButtonTips if !(sel < 3) || sel == 0
    const Site kUpLimit{0x47A3, 0x96};          // up: SetButtonTips unless sel < 2
    const Site kRight{0x47E3, 0x96};            // after the empty "if (IsRightPressed())"
    const Site kLeft{0x47FE, 0x96};             // after the empty "if (IsLeftPressed())"
    const Site kAfterCommand{0x49E0, 0x83};     // Enter on a sub entry: after its GetURL2 "FSCommand:" + command
    const Site kArraysFirst{0x4BE2, 0x96};      // frame code: mainArray = [...] ... subArray = [...] (DefineLocal)
    const Site kArraysLast{0x4DC2, kDefineLocal};
    int idx[16];  // as `all`
    const Site all[] = {kAlliesTip, kCompOffline, kMsgMain[0], kMsgMain[1], kMsgMain[2], kMsgSub[0], kMsgSub[1], kMsgSub[2],
                        kDownLimit, kUpLimit, kRight, kLeft, kAfterCommand, kArraysFirst, kArraysLast, kMsgMain0};
    for (size_t k = 0; k < std::size(all); k++)
        if ((idx[k] = m.at(all[k])) < 0) { log(Log::Warn, "front end: mainmenu.swf action at %05X differs", all[k].file_off); return false; }
    const int i_allies = idx[0], i_comp = idx[1], i_down = idx[8], i_up = idx[9], i_right = idx[10], i_left = idx[11],
              i_after = idx[12], i_first = idx[13], i_last = idx[14], i_msg0 = idx[15];
    const u8 allies_ops[6] = {0x96, kCallFunction, 0x96, kCallMethod, kAdd2, kGetUrl2};
    for (int k = 0; k < 6; k++)
        if (m.code[i_allies + k].op != allies_ops[k]) return false;
    if (m.code[i_comp + 1].op != kGetVariable || m.code[i_down].d != std::vector<u8>{7, 3, 0, 0, 0} ||
        m.code[i_up].d != std::vector<u8>{7, 2, 0, 0, 0} || m.code[i_after - 1].op != kGetUrl2)
        return false;

    // Frame code: the new tabs and lists, and two functions for the PC SETTINGS entries.
    Asm a;
    a.push({A::str("mainArray")});
    for (const char* t : {"RFOM_EXIT", "RFOM_PC_SETTINGS", "LOBBY_TITLE_OPTIONS", "LOBBY_OPTION_TYPECAMPAIGN"})
        a.push({A::str(t), A::num(1)}).op(kInitArray);
    a.push({A::num(4)}).op(kInitArray).op(kDefineLocal);
    a.push({A::str("subArray")});
    item(a, "RFOM_EXIT_NOW", "RfomExit", "");  // EXIT TO DESKTOP
    a.push({A::num(1)}).op(kInitArray);
    for (size_t k = g_settings.size(); k-- > 0;) {  // PC SETTINGS
        const std::string tag = "RFOM_PC_" + std::string(g_settings[k].key);
        item(a, tag.c_str(), "RfomSet", g_settings[k].key);
    }
    a.push({A::num(s32(g_settings.size()))}).op(kInitArray);
    item(a, "LOBBY_OPTION_CREDITS", "SetScreen", "Credits|6");  // OPTIONS, without PSP Remote Play
    item(a, "LOBBY_OPTION_AUDIOVISUAL", "SetScreen", "AVOptions");
    item(a, "LOBBY_OPTION_CONTROLS", "SetScreen", "Controls");
    a.push({A::num(3)}).op(kInitArray);
    item(a, "LOBBY_TITLE_CINEMATICS", "SetScreen", "Cinematics");  // CAMPAIGN, as the game has it
    item(a, "LOBBY_OPTION_LOADLEVEL", "SetScreen", "CampaignLoad");
    item(a, "LOBBY_OPTION_NEWGAME", "SetScreen", "CampaignDifficulty");
    item(a, "LOBBY_OPTION_CONTINUEGAME", "ContinueGame", "");
    a.push({A::num(4)}).op(kInitArray);
    a.push({A::num(4)}).op(kInitArray).op(kDefineLocal);
    // function RfomRefresh(): the host's answer (rfom_str) becomes the selected entry's label
    {
        const int f = a.begin_function("RfomRefresh", {});
        const int skip = a.label();
        a.path({"rfom_str"}).push({A::undef()}).op(kEquals2).branch(kIf, skip);
        a.path({"subArray"}).path({"mainMenu", "mc", "mainList", "currentSelection"}).op(kGetMember);
        a.path({"mainMenu", "mc", "subList", "currentSelection"}).op(kGetMember);
        a.push({A::num(0), A::str("rfom_str")}).op(kGetVariable).op(kSetMember);
        a.push({A::str("rfom_str"), A::undef()}).op(kSetVariable);
        for (const char* method : {"UpdateList", "UpdateSelectionBox"}) {
            a.push({A::num(0)}).path({"mainMenu", "mc", "subList"}).push({A::str(method)}).op(kCallMethod).op(kPop);
        }
        a.bind(skip).end_function(f);
    }
    // function RfomAdjust(d): Left / Right on a PC SETTINGS entry
    {
        const int f = a.begin_function("RfomAdjust", {"d"});
        const int skip = a.label();
        a.path({"section"}).push({A::str("sub")}).op(kEquals2).op(kNot).branch(kIf, skip);
        a.path({"mainMenu", "mc", "mainList", "currentSelection"}).push({A::num(2)}).op(kEquals2).op(kNot).branch(kIf, skip);
        a.push({A::str("FSCommand:RfomSet")});
        a.path({"subArray"}).push({A::num(2)}).op(kGetMember);
        a.path({"mainMenu", "mc", "subList", "currentSelection"}).op(kGetMember);
        a.push({A::num(2)}).op(kGetMember).push({A::str(":")}).op(kAdd2).path({"d"}).op(kAdd2);
        a.code.push_back({kGetUrl2, {0}});
        a.push({A::num(0), A::str("RfomRefresh")}).op(kCallFunction).op(kPop);
        a.get_url("FSCommand:PlaySound", "CursorSelect");
        a.bind(skip).end_function(f);
    }
    Code arrays = a.done();

    auto call = [](const char* fn, std::initializer_list<A::V> args, bool ret) {
        Asm c;
        if (args.size()) c.push(args);
        c.push({A::num(s32(args.size())), A::str(fn)}).op(kCallFunction).op(kPop);
        if (ret) c.push({A::undef()}).op(kReturn);
        return c.done();
    };
    auto one = [](std::initializer_list<A::V> vs) { Asm c; c.push(vs); return c.done(); };

    // Highest index first: the indices below stay valid.
    bool ok = splice(m.code, i_first, i_last - i_first + 1, arrays);
    ok = ok && insert(m.code, i_after, call("RfomRefresh", {}, false));
    ok = ok && insert(m.code, i_left, call("RfomAdjust", {A::num(-1)}, true));
    ok = ok && insert(m.code, i_right, call("RfomAdjust", {A::num(1)}, true));
    ok = ok && splice(m.code, i_up, 1, one({A::num(0)}));    // the help line follows every move
    ok = ok && splice(m.code, i_down, 1, one({A::num(0)}));
    const char* sub_msgs[3] = {"LOBBY_DESC_OPTIONS", "RFOM_DESC_PC", "RFOM_DESC_EXIT"};
    const char* main_msgs[3] = {"LOBBY_DESC_SELECTOPTIONS", "RFOM_DESC_PC", "RFOM_DESC_EXIT"};
    for (int k = 2; k >= 0; k--) ok = ok && splice(m.code, idx[5 + k], 1, one({A::str(sub_msgs[k])}));
    for (int k = 2; k >= 0; k--) ok = ok && splice(m.code, idx[2 + k], 1, one({A::str(main_msgs[k])}));
    ok = ok && splice(m.code, i_msg0, 1, one({A::str("RFOM_DESC_MAIN")}));
    ok = ok && splice(m.code, i_allies, 6, {});
    ok = ok && splice(m.code, i_comp, 2, one({A::boolean(true)}));  // tab 2 is PC SETTINGS: never pop its last entry
    return ok && m.commit();
}

// bottombar.swf of BCES00226 (20 413 bytes): Init (DoAction 0x69F) calls CreateP2Join() then
// ShowP2Join() at 0xE4F; the latter becomes bottomBar.loginHint._visible = false.
bool patch_bottom_bar(std::vector<u8>& f) {
    if (f.size() != 20413 || fnv1a(f) != 0xF92B974D483CA6AAull) return false;
    SwfAction m(f, 0x69F);
    if (!m.ok) return false;
    const int i = m.at({0xE4F, 0x96});
    if (i < 0 || m.code[i + 1].op != kCallFunction || m.code[i + 2].op != kPop) return false;
    Asm a;
    a.path({"bottomBar", "loginHint"}).push({A::str("_visible"), A::boolean(false)}).op(kSetMember);
    return splice(m.code, i, 3, a.done()) && m.commit();
}

// --- The FSCommand hook ---------------------------------------------------------------------

constexpr u32 kFsCommand = 0x00769378;  // FUN_00769378(movie, command, argument)

bool fscommand_ok(u8* base) {
    static const bool ok = [&] {
        const bool bytes = read_be32(base + kFsCommand) == 0xF821F3D1u &&      // stdu r1,-0xC30(r1)
                           read_be32(base + kFsCommand + 4) == 0x7C0802A6u &&  // mflr r0
                           read_be32(base + kFsCommand + 0x44) == 0x3AE01505u;  // li r23,0x1505 (command hash)
        if (!bytes) log(Log::Warn, "front end: FSCommand dispatcher code bytes differ; PC SETTINGS / EXIT TO DESKTOP inactive");
        return bytes;
    }();
    return ok;
}

std::string guest_string(u8* base, u32 addr) {
    if (!addr || !mem::is_committed(addr)) return {};
    const char* s = reinterpret_cast<const char*>(base + addr);
    return std::string(s, strnlen(s, 512));
}

// GFxMovieView::SetVariable(path, string value) on the game's thread, as the game itself does it.
void set_variable(PPUContext& ctx, u8* base, u32 movie, const std::string& path, const std::string& text) {
    if (!mem::is_committed(movie)) return;
    const u32 vt = read_be32(base + movie);
    if (!mem::is_committed(vt + 0x30)) return;
    const u32 fn = read_be32(base + vt + 0x30);
    if (!mem::is_committed(fn)) return;
    GuestStackScratch s(ctx);
    const u32 p = s.alloc(u32(path.size()) + 1);
    std::memcpy(base + p, path.c_str(), path.size() + 1);
    const u32 t = s.alloc(u32(text.size()) + 1);
    std::memcpy(base + t, text.c_str(), text.size() + 1);
    const u32 v = s.alloc(16);
    write_be32(base + v, 4);  // GFxValue string
    write_be32(base + v + 8, t);
    call_guest_callback(ctx, fn, {movie, p, v, 1});
}

std::string text_for(const std::string& tag) {
    if (tag == "RFOM_PC_SETTINGS") return "PC Settings";
    if (tag == "RFOM_EXIT") return "Exit to Desktop";
    if (tag == "RFOM_EXIT_NOW") return "Confirm Exit";
    if (tag == "RFOM_DESC_MAIN") return "Select Campaign to play the single player story, PC Settings for the display and renderer.";
    if (tag == "RFOM_DESC_PC") return "Display and renderer settings of this PC. Left / right or confirm changes a setting; "
                                      "* = takes effect when the game is started again.";
    if (tag == "RFOM_DESC_EXIT") return "Close Resistance 2 and return to the desktop.";
    if (tag.rfind("RFOM_PC_", 0) == 0) {
        std::lock_guard<std::mutex> lk(g_settings_mutex);
        if (const Setting* s = find_setting(tag.substr(8))) return label_of(*s);
    }
    return tag;
}

// RfomSet "<key>" (Enter: next value) or "<key>:<+1|-1>"
std::string change_setting(const std::string& arg) {
    const size_t colon = arg.find(':');
    const std::string key = arg.substr(0, colon);
    const int step = colon == std::string::npos ? 1 : (std::atoi(arg.c_str() + colon + 1) < 0 ? -1 : 1);
    std::lock_guard<std::mutex> lk(g_settings_mutex);
    Setting* s = find_setting(key);
    if (!s) return {};
    const int n = int(s->values.size());
    auto it = std::find(s->values.begin(), s->values.end(), s->value);
    const int cur = it == s->values.end() ? (step > 0 ? -1 : n) : int(it - s->values.begin());
    s->value = s->values[size_t(((cur + step) % n + n) % n)];
    save_settings();
    if (live(*s)) apply_live(*s);
    log(Log::Info, "pc settings: %s = %d%s", s->key, s->value, live(*s) ? " (applied)" : s->value != s->running ? " (at the next start)" : "");
    return label_of(*s);
}

void fscommand_hook(PPUContext& ctx, u8* base) {
    if (!fscommand_ok(base)) return;
    const u32 movie = u32(ctx.r[3]), cmd_addr = u32(ctx.r[4]);
    const std::string cmd = guest_string(base, cmd_addr);
    if (cmd.empty() || (cmd[0] != 'R' && cmd[0] != 'L')) return;
    const std::string arg = guest_string(base, u32(ctx.r[5]));
    if (cmd == "Localize2") {
        // "TAG:variable": our tags only; the game's Localize2 then gets an empty command (ignored)
        const size_t colon = arg.find(':');
        if (arg.rfind("RFOM_", 0) != 0 || colon == std::string::npos) return;
        set_variable(ctx, base, movie, arg.substr(colon + 1), text_for(arg.substr(0, colon)));
    } else if (cmd == "RfomSet") {
        const std::string label = change_setting(arg);
        if (!label.empty()) set_variable(ctx, base, movie, "rfom_str", label);
    } else if (cmd == "RfomExit") {
        log(Log::Info, "main menu: EXIT TO DESKTOP");
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(0);
    } else {
        return;
    }
    ctx.r[4] = cmd_addr + u32(cmd.size());  // the dispatcher sees "" (no command of the game's)
}

} // namespace

float pc_fps_period() { return g_fps_period.load(std::memory_order_relaxed); }
bool pc_vsync() { return g_vsync.load(std::memory_order_relaxed); }

void pc_settings_init(const fs::path& user) {
    std::lock_guard<std::mutex> lk(g_settings_mutex);
    g_settings_file = user / "pc_settings.ini";
    std::ifstream in(g_settings_file);
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        Setting* s = find_setting(line.substr(0, eq));
        if (!s) continue;
        const int v = std::atoi(line.c_str() + eq + 1);
        if (std::find(s->values.begin(), s->values.end(), v) == s->values.end()) continue;
        if (const char* e = std::getenv(s->env); e && *e) {
            log(Log::Info, "pc settings: %s=%s from the environment overrides %s=%d", s->env, e, s->key, v);
            continue;
        }
        // fps 30 = the game's own limiter: no variable
        if (std::string(s->key) == "fps" && v == 30) continue;
        _putenv_s(s->env, std::to_string(v).c_str());
    }
    for (auto& s : g_settings) {
        const char* e = std::getenv(s.env);
        s.value = s.running = e && *e ? value_from_env(s, e) : (std::string(s.key) == "res_scale" ? 1 : std::string(s.key) == "fps" ? 30 : 0);
    }
    if (const char* e = std::getenv("RFOM_FPS")) {
        const float fps = float(std::atof(e));
        if (fps >= 10.0f && fps <= 1000.0f) g_fps_period.store(1.0f / fps);
    }
    g_vsync.store(find_setting("vsync")->value != 0);
    std::string all;
    for (const auto& s : g_settings) all += std::string(all.empty() ? "" : ", ") + s.key + "=" + std::to_string(s.value);
    log(Log::Info, "pc settings (%s): %s", path_utf8(g_settings_file).c_str(), all.c_str());
}

namespace {

// FIOS keeps disc blocks in the system cache (cellSysCacheMount: /dev_hdd1/caches/<title>/cache.idx +
// cache.dat) and serves later reads of them from there, the archive's TOC included: blocks cached
// without the overlay would hide it, and blocks cached with it would point a build without it past
// the archive's end. While the overlay is on, the game's system cache is <title>_menu instead
// (front_end_cache_suffix), so the two never mix; <user>/dev_hdd1/caches/rfom_front_end.txt names
// the overlay the _menu caches were filled with, and when it changes their cache.idx / cache.dat go
// (the game builds them again).
std::atomic<bool> g_overlay_on{false};
constexpr const char* kCacheSuffix = "_menu";

void sync_disc_cache(const fs::path& user, const std::string& id) {
    const fs::path caches = user / "dev_hdd1" / "caches", marker = caches / "rfom_front_end.txt";
    std::string was;
    {
        std::ifstream in(marker);
        std::getline(in, was);
    }
    if (was == id) return;
    std::error_code ec;
    int removed = 0;
    for (const auto& d : fs::directory_iterator(caches, ec)) {
        std::error_code e2;
        const std::string name = d.path().filename().string();
        if (!d.is_directory(e2) || name.size() <= std::strlen(kCacheSuffix) ||
            name.compare(name.size() - std::strlen(kCacheSuffix), std::string::npos, kCacheSuffix) != 0)
            continue;
        for (const char* n : {"cache.idx", "cache.dat"})
            if (fs::remove(d.path() / n, e2)) removed++;
    }
    fs::create_directories(caches, ec);
    std::ofstream(marker, std::ios::trunc) << id << "\n";
    if (removed) log(Log::Info, "front end: menu overlay %s (was %s): its FIOS cache cleared (%d files)", id.c_str(), was.c_str(), removed);
}

} // namespace

std::string front_end_cache_suffix() { return g_overlay_on.load() ? kCacheSuffix : ""; }

void front_end_init(const fs::path& game, const fs::path& user) {
    auto ov = std::make_shared<FileOverlay>();
    int patched = 0;
    if (const char* e = std::getenv("RFOM_FRONT_END"); !e || *e != '0') {
        // the disc's archive; the game opens it as /app_home/packed/game/global_cached.psarc
        const fs::path archive = game / "PS3_GAME" / "USRDIR" / "packed" / "game" / "global_cached.psarc";
        Psarc pa;
        if (pa.open(archive)) {
            struct File {
                const char* name;
                bool (*patch)(std::vector<u8>&);
            };
            ov->host_size = pa.file_size;
            for (const File& file : {File{"mainmenu.swf", patch_main_menu}, File{"bottombar.swf", patch_bottom_bar}}) {
                const int i = pa.find(std::string("/scaleform/") + file.name);
                auto data = i > 0 ? pa.read(i) : std::nullopt;
                if (!data) { log(Log::Warn, "front end: %s not found in %s", file.name, path_utf8(archive).c_str()); continue; }
                if (!file.patch(*data)) { log(Log::Warn, "front end: %s is not the expected BCES00226 file; left as it is", file.name); continue; }
                if (!pa.replace(i, *data, *ov)) { log(Log::Warn, "front end: %s does not fit its psarc entry; left as it is", file.name); continue; }
                patched++;
            }
        } else {
            log(Log::Warn, "front end: cannot read %s; the game's own main menu", path_utf8(archive).c_str());
        }
    }
    if (!patched) return;
    u64 h = fnv1a(ov->tail);  // the overlay's id: a hash of what it changes
    for (const auto& [off, bytes] : ov->patches) h = (h ^ off) * 0x100000001b3ull ^ fnv1a(bytes);
    char id[20];
    std::snprintf(id, sizeof id, "%016llX", (unsigned long long)h);
    g_overlay_on.store(true);
    sync_disc_cache(user, id);
    fs_add_overlay("/packed/game/global_cached.psarc", ov);
    register_guest_hook(kFsCommand, fscommand_hook);
    log(Log::Info, "front end: %d patched menu file(s) served in global_cached.psarc (main menu: CAMPAIGN / OPTIONS / "
        "PC SETTINGS / EXIT TO DESKTOP; system cache <title>%s)", patched, kCacheSuffix);
}

} // namespace rfom::hle
