// rfom-spurecomp: recompiles SPU code to C++ (docs/SPU_PLAN.md §7).
//
//   rfom-spurecomp --elf <ppu.elf> --images <list> --out <dir>
//       SPU images inside a PPU executable, as listed in an image list (addresses + hashes).
//   rfom-spurecomp --elf <ppu.elf> --survey <dir> [--survey <dir> ...] [--embedded <ea> ...] --write-images <list>
//       Builds the image list from an RFOM_SPU_SURVEY run: the DMA transfers that brought executed
//       code into LS give each image's address, LS base and size; executed blocks give the seeds.
//       --embedded <ea>: an SPU ELF inside the PPU executable (raw SPU programs loaded without
//       DMA); "survey" images are code streamed from outside the executable, whose bytes the
//       survey saved as <dir>/img_<hash>.bin — --images needs --image-dir <dir> for those
//       (defaults to the --survey directories).
//   rfom-spurecomp --elf <ppu.elf> --elfmap <list> --image-dir <dir> ... --write-images <new list>
//       Rewrites the list's survey images as "elfmap" images, rebuilt from the executable (no
//       dumps needed to build: what a setup on another PC uses).
//   rfom-spurecomp --relocate <n> --images <list> --write-images <new list>
//       Streamed job images found at n or more LS addresses become one relocatable image ("reloc":
//       compiled once, run at any 16-byte offset) carrying every placement's seeds.
//   rfom-spurecomp --spu-elf <a.elf> [--spu-elf <b.elf> ...] --out <dir>
//       Standalone SPU ELF programs (tests): each loadable segment at its LS address.
//
// Everything is produced from the user's own files; the output is never distributed.
#include "spurecomp.hpp"
#include <rfom/spu_isa.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <variant>

using namespace rfom;
using namespace rfom::spurecomp;

namespace {

std::vector<u8> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<u8>((std::istreambuf_iterator<char>(f)), {});
}

u64 be64(const u8* p) { return (u64(read_be32(p)) << 32) | read_be32(p + 4); }

struct PpuElf {
    std::string name;  // file name, as written in image lists
    std::vector<u8> data;
    struct Seg { u64 off, vaddr, size; };
    std::vector<Seg> segs;

    bool load(const std::string& path) {
        data = read_file(path);
        name = std::filesystem::path(path).filename().string();
        if (data.size() < 64 || data[0] != 0x7F || data[1] != 'E' || data[4] != 2) return false;
        u64 phoff = be64(&data[0x20]);
        u32 phnum = read_be16(&data[0x38]), phent = read_be16(&data[0x36]);
        for (u32 k = 0; k < phnum; k++) {
            const u8* ph = &data[phoff + k * phent];
            if (read_be32(ph) == 1) segs.push_back({be64(ph + 8), be64(ph + 16), be64(ph + 32)});
        }
        return true;
    }
    const u8* at(u64 va, u64 size) const {
        for (auto& s : segs)
            if (va >= s.vaddr && va + size <= s.vaddr + s.size) return &data[s.off + (va - s.vaddr)];
        return nullptr;
    }
};

bool load_spu_elf(const std::string& path, std::vector<Image>& images) {
    std::vector<u8> f = read_file(path);
    if (f.size() < 52 || f[0] != 0x7F || f[1] != 'E' || f[4] != 1 || f[5] != 2 || read_be16(&f[18]) != 0x17) return false;
    u32 entry = read_be32(&f[24]), phoff = read_be32(&f[28]);
    u16 phnum = read_be16(&f[44]), phent = read_be16(&f[42]);
    for (u32 k = 0; k < phnum; k++) {
        const u8* p = &f[phoff + k * phent];
        if (read_be32(p) != 1) continue;
        u32 off = read_be32(p + 4), va = read_be32(p + 8), fs = read_be32(p + 16);
        if (!fs || off + fs > f.size() || va + fs > 0x40000) continue;
        Image img;
        img.elf = std::filesystem::path(path).filename().string();
        img.ls = va;
        img.bytes.assign(f.begin() + off, f.begin() + off + fs);
        if (img.contains(entry)) img.seeds.push_back(entry);
        images.push_back(std::move(img));
    }
    return true;
}

// --- Image lists ------------------------------------------------------------------------------------
// image <elf> <ea> <ls> <size> <fnv1a32> [note...]
// seeds <ls> <ls> ...           (any number of lines, for the image above)
// Images the survey saved from the LS (elf name "survey"): <dir>/img_<fnv1a32>.bin in one of the
// --image-dir directories (the user's own game data; the list holds only the hash).
bool load_survey_image(const std::vector<std::string>& dirs, u32 want, u32 n, std::vector<u8>& out) {
    for (auto& d : dirs) {
        std::string p = d + std::format("/img_{:08X}.bin", want);
        if (!std::filesystem::exists(p)) continue;
        std::vector<u8> b = read_file(p);
        if (b.size() != n || fnv1a(b.data(), n) != want) {
            std::fprintf(stderr, "rfom-spurecomp: %s does not match the list (size %zX, hash %08X)\n", p.c_str(), b.size(), fnv1a(b.data(), b.size()));
            return false;
        }
        out = std::move(b);
        return true;
    }
    return false;
}

// "elfmap" images: streamed job code rebuilt from the executable (R2's job code is copied from
// EBOOT.elf to the heap before it is DMA'd, often several pieces into one LS area with data around
// them): the image is <size> zero bytes with "from <image offset> <length> <ea>" runs of the first
// --elf laid over them; <fnv1a32> is the hash of the result. The data the LS held at survey time is
// not part of it (zero), so compiled blocks there fail their byte check and stay interpreted.
bool read_images(const std::string& path, const std::vector<PpuElf>& elfs, const std::vector<std::string>& image_dirs, std::vector<Image>& images) {
    std::ifstream in(path);
    if (!in) { std::fprintf(stderr, "rfom-spurecomp: cannot read %s\n", path.c_str()); return false; }
    std::string line;
    Image* cur = nullptr;
    bool skip = false;
    u32 map_want = 0;  // the elfmap image being built (cur), its expected hash
    bool map_open = false, map_bad = false;
    auto close_map = [&] {
        if (!map_open) return;
        map_open = false;
        if (!map_bad && fnv1a(cur->bytes.data(), cur->bytes.size()) == map_want) return;
        std::fprintf(stderr, "rfom-spurecomp: elfmap image %08X (%zX bytes at LS %05X) does not rebuild from %s; skipped\n", map_want,
                     cur->bytes.size(), cur->ls, elfs.empty() ? "(no --elf)" : elfs[0].name.c_str());
        images.pop_back();
        cur = nullptr;
        skip = true;
    };
    while (std::getline(in, line)) {
        std::istringstream s(line);
        std::string kw;
        if (!(s >> kw) || kw[0] == '#') continue;
        if (kw != "from" && kw != "seeds") close_map();
        if (kw == "from") {
            if (!map_open) continue;
            std::string o, n, ea;
            s >> o >> n >> ea;
            const u32 off = u32(std::stoul(o, nullptr, 16)), len = u32(std::stoul(n, nullptr, 16)), at = u32(std::stoul(ea, nullptr, 16));
            const u8* p = elfs.empty() ? nullptr : elfs[0].at(at, len);
            if (!p || off + len > cur->bytes.size()) { map_bad = true; continue; }
            std::memcpy(cur->bytes.data() + off, p, len);
            continue;
        }
        if (kw == "image") {
            std::string elf, ea, ls, size, fnv, note;
            s >> elf >> ea >> ls >> size >> fnv;
            std::getline(s, note);
            Image img;
            img.elf = elf;
            img.ea = u32(std::stoul(ea, nullptr, 16));
            img.ls = u32(std::stoul(ls, nullptr, 16));
            u32 n = u32(std::stoul(size, nullptr, 16)), want = u32(std::stoul(fnv, nullptr, 16));
            img.note = note.empty() ? note : note.substr(1);
            skip = true;
            if (elf == "elfmap") {
                img.bytes.assign(n, 0);
                images.push_back(std::move(img));
                cur = &images.back();
                skip = false;
                map_open = true;
                map_bad = false;
                map_want = want;
                continue;
            }
            if (elf == "survey") {
                if (load_survey_image(image_dirs, want, n, img.bytes)) skip = false;
                else std::fprintf(stderr, "rfom-spurecomp: survey image %08X (%X bytes) not found in the --image-dir directories; skipped\n", want, n);
            }
            for (auto& e : elfs) {
                if (e.name != elf) continue;
                const u8* p = e.at(img.ea, n);
                if (!p) { std::fprintf(stderr, "rfom-spurecomp: image %08X+%X is outside %s\n", img.ea, n, elf.c_str()); return false; }
                if (fnv1a(p, n) != want) {
                    std::fprintf(stderr, "rfom-spurecomp: image %08X in %s does not match the list (hash %08X, expected %08X)\n",
                                 img.ea, elf.c_str(), fnv1a(p, n), want);
                    return false;
                }
                img.bytes.assign(p, p + n);
                skip = false;
            }
            if (skip) { cur = nullptr; continue; }  // list entry for an executable not given
            images.push_back(std::move(img));
            cur = &images.back();
        } else if (kw == "seeds") {
            if (skip || !cur) continue;
            std::string a;
            while (s >> a) cur->seeds.push_back(u32(std::stoul(a, nullptr, 16)));
        } else if (kw == "reloc") {
            if (!skip && cur) cur->reloc = true;
        } else if (kw == "patch") {
            // patch <ls> <word>: the runtime rewrites this word after loading the image (a game patch
            // that checks its code bytes, e.g. HS's job manager lnop); compiled with the patched word so
            // its blocks match LS. Applied after the hash check of the original bytes.
            if (skip || !cur) continue;
            std::string a, w;
            s >> a >> w;
            const u32 at = u32(std::stoul(a, nullptr, 16)), word = u32(std::stoul(w, nullptr, 16));
            if (!cur->contains(at)) { std::fprintf(stderr, "rfom-spurecomp: patch at LS %05X is outside image %08X\n", at, cur->ea); return false; }
            write_be32(&cur->bytes[at - cur->ls], word);
        }
    }
    close_map();
    return true;
}

// --relocate <n>: streamed job images ("elfmap" / "survey") whose bytes (size, hash) the list has at
// n or more LS addresses become one "reloc" image at the first address, with every placement's seeds
// moved to it: the game loads such jobs wherever its allocator puts them (R3's junkyard: one job at
// 977 addresses 16 bytes apart), so per-address copies never cover them. Other entries are copied
// unchanged. Text only: no executable needed.
bool write_relocated_list(const std::string& in_path, const std::string& out_path, u32 min_placements) {
    std::ifstream in(in_path);
    std::ofstream out(out_path);
    if (!in || !out) { std::fprintf(stderr, "rfom-spurecomp: cannot read %s / write %s\n", in_path.c_str(), out_path.c_str()); return false; }
    struct Entry { std::vector<std::string> head; std::vector<u32> seeds; u32 ls = 0, size = 0, hash = 0; bool streamed = false, reloc = false; };
    std::vector<std::variant<std::string, Entry>> items;  // verbatim lines and image entries, in order
    for (std::string l; std::getline(in, l);) {
        std::istringstream s(l);
        std::string kw;
        s >> kw;
        Entry* cur = items.empty() ? nullptr : std::get_if<Entry>(&items.back());
        if (kw == "image") {
            Entry e;
            std::string src, ea, ls, size, fnv;
            s >> src >> ea >> ls >> size >> fnv;
            e.head.push_back(l);
            e.ls = u32(std::stoul(ls, nullptr, 16));
            e.size = u32(std::stoul(size, nullptr, 16));
            e.hash = u32(std::stoul(fnv, nullptr, 16));
            e.streamed = src == "elfmap" || src == "survey";
            items.push_back(std::move(e));
        } else if (cur && (kw == "from" || kw == "patch")) {
            cur->head.push_back(l);
        } else if (cur && kw == "seeds") {
            for (std::string a; s >> a;) cur->seeds.push_back(u32(std::stoul(a, nullptr, 16)));
        } else if (cur && kw == "reloc") {
            cur->reloc = true;
        } else {
            items.push_back(l);
        }
    }
    std::map<u64, std::set<u32>> placements;  // (size, hash) -> LS addresses
    for (auto& it : items)
        if (auto* e = std::get_if<Entry>(&it); e && e->streamed) placements[u64(e->size) << 32 | e->hash].insert(e->ls);
    std::map<u64, Entry*> first;  // reloc groups: the entry that carries the group
    size_t groups = 0, folded = 0;
    for (auto& it : items) {
        auto* e = std::get_if<Entry>(&it);
        if (!e || !e->streamed) continue;
        const u64 k = u64(e->size) << 32 | e->hash;
        if (placements[k].size() < min_placements && !e->reloc) continue;
        auto [f, fresh] = first.try_emplace(k, e);
        if (fresh) { groups++; e->reloc = true; continue; }
        for (u32 sd : e->seeds)
            if (sd >= e->ls && sd < e->ls + e->size) f->second->seeds.push_back(sd - e->ls + f->second->ls);
        e->size = 0;  // folded into the group's entry
        folded++;
    }
    for (auto& it : items) {
        if (auto* str = std::get_if<std::string>(&it)) { out << *str << '\n'; continue; }
        Entry& e = std::get<Entry>(it);
        if (!e.size) continue;
        for (auto& h : e.head) out << h << '\n';
        if (e.reloc) out << "reloc\n";
        std::sort(e.seeds.begin(), e.seeds.end());
        e.seeds.erase(std::unique(e.seeds.begin(), e.seeds.end()), e.seeds.end());
        for (size_t q = 0; q < e.seeds.size(); q += 12) {
            out << "seeds";
            for (size_t z = q; z < std::min(e.seeds.size(), q + 12); z++) out << std::format(" {:05X}", e.seeds[z]);
            out << '\n';
        }
    }
    std::printf("rfom-spurecomp: %zu relocatable job images (%zu placements folded into them)\n", groups, folded);
    return true;
}

// --elfmap: rewrites a list's "survey" images (bytes from LS dumps, --image-dir) as "elfmap" images
// rebuilt from the executable: every 16-byte line of the dump that lies in the ELF (found by a
// 64-byte window at 16-byte alignment, then extended line by line) becomes a "from" run; zero lines
// and lines not in the ELF (data, relocated words) stay zero. Seeds on lines not rebuilt are
// dropped; images that rebuild to the same bytes at the same LS address are merged. Other entries
// are copied unchanged.
bool write_elfmap_list(const std::string& in_path, const std::string& out_path, const PpuElf& elf, const std::vector<std::string>& dirs) {
    auto key = [](const u8* p) { u64 k = 0; for (int j = 0; j < 8; j++) k = k << 8 | p[j]; return k; };
    std::unordered_map<u64, std::vector<u32>> index;  // first 8 bytes of a 64-byte window -> file offset
    for (auto& sg : elf.segs)
        for (u64 o = sg.off; o + 64 <= sg.off + sg.size && o + 64 <= elf.data.size(); o += 16) {
            const u64 k = key(&elf.data[o]);
            if (k) index[k].push_back(u32(o));
        }
    auto vaddr = [&](u32 off) -> u32 {
        for (auto& sg : elf.segs) if (off >= sg.off && off < sg.off + sg.size) return u32(sg.vaddr + (off - sg.off));
        return 0;
    };
    std::ifstream in(in_path);
    std::ofstream out(out_path);
    if (!in || !out) { std::fprintf(stderr, "rfom-spurecomp: cannot read %s / write %s\n", in_path.c_str(), out_path.c_str()); return false; }
    struct Run { u32 off, len, ea; };
    struct Mapped { u32 ea, ls, size, hash; std::vector<Run> runs; std::set<u32> seeds; size_t order; };
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) lines.push_back(l);
    std::map<u64, Mapped> mapped;  // by rebuilt hash and LS address (same bytes at another LS: another image)
    std::vector<std::variant<std::string, u64>> outl;  // verbatim lines, or a mapped image (its key)
    size_t converted = 0, failed = 0, seeds_in = 0, seeds_kept = 0;
    for (size_t k = 0; k < lines.size(); k++) {
        std::istringstream s(lines[k]);
        std::string kw, src, ea, ls, size, fnv;
        if (!(s >> kw) || kw != "image" || !(s >> src >> ea >> ls >> size >> fnv) || src != "survey") { outl.push_back(lines[k]); continue; }
        std::vector<u32> seeds;
        size_t j = k + 1;
        for (; j < lines.size(); j++) {
            std::istringstream t(lines[j]);
            std::string w;
            if (!(t >> w) || w != "seeds") break;
            while (t >> w) seeds.push_back(u32(std::stoul(w, nullptr, 16)));
        }
        const u32 n = u32(std::stoul(size, nullptr, 16)), want = u32(std::stoul(fnv, nullptr, 16)), lsa = u32(std::stoul(ls, nullptr, 16));
        std::vector<u8> m;
        if (!load_survey_image(dirs, want, n, m)) {  // no dump here: keep the entry as it is
            for (size_t q = k; q < j; q++) outl.push_back(lines[q]);
            k = j - 1;
            failed++;
            continue;
        }
        std::vector<u8> rebuilt(n, 0);
        std::vector<bool> got(n / 16 + 1, false);
        std::vector<Run> runs;
        for (u32 o = 0; o + 16 <= n;) {
            bool zero = true;
            for (u32 b = 0; b < 16 && zero; b++) zero = m[o + b] == 0;
            if (zero) { got[o / 16] = true; o += 16; continue; }
            u32 at = ~0u;
            if (o + 64 <= n)
                if (auto it = index.find(key(&m[o])); it != index.end())
                    for (u32 p : it->second)
                        if (p + 64 <= elf.data.size() && std::memcmp(&elf.data[p], &m[o], 64) == 0) { at = p; break; }
            if (at == ~0u) { o += 16; continue; }
            Run r{o, 0, vaddr(at)};
            while (o + 16 <= n && at + 16 <= elf.data.size() && std::memcmp(&elf.data[at], &m[o], 16) == 0 && vaddr(at) == r.ea + r.len) {
                std::memcpy(&rebuilt[o], &m[o], 16);
                got[o / 16] = true;
                o += 16;
                at += 16;
                r.len += 16;
            }
            if (!runs.empty() && runs.back().off + runs.back().len == r.off && runs.back().ea + runs.back().len == r.ea) runs.back().len += r.len;
            else runs.push_back(r);
        }
        if (runs.empty()) { for (size_t q = k; q < j; q++) outl.push_back(lines[q]); k = j - 1; failed++; continue; }
        const u32 h = fnv1a(rebuilt.data(), n);
        const u64 mk = u64(h) << 32 | lsa;
        auto [it, fresh] = mapped.try_emplace(mk, Mapped{u32(std::stoul(ea, nullptr, 16)), lsa, n, h, runs, {}, outl.size()});
        for (u32 sd : seeds) {
            seeds_in++;
            if (sd >= lsa && sd < lsa + n && got[(sd - lsa) / 16]) { it->second.seeds.insert(sd); seeds_kept++; }
        }
        if (fresh) outl.push_back(mk);
        converted++;
        k = j - 1;
    }
    out << "# rfom-spurecomp image list: SPU code inside the game's executables (addresses and hashes only).\n"
           "# Written by --elfmap: streamed job images rebuilt from the executable (\"elfmap\": from <image offset> <length> <ea>).\n";
    size_t merged_out = 0;
    for (auto& l : outl) {
        if (auto* str = std::get_if<std::string>(&l)) {
            if (str->rfind("# rfom-spurecomp image list", 0) == 0 || str->rfind("# Written by --elfmap", 0) == 0) continue;
            out << *str << '\n';
            continue;
        }
        const Mapped& mp = mapped.at(std::get<u64>(l));
        if (mp.seeds.empty()) continue;  // nothing to compile there
        merged_out++;
        out << std::format("image elfmap {:08X} {:05X} {:05X} {:08X} streamed job code rebuilt from the executable\n", mp.ea, mp.ls, mp.size, mp.hash);
        for (const Run& r : mp.runs) out << std::format("from {:05X} {:05X} {:08X}\n", r.off, r.len, r.ea);
        std::vector<u32> sv(mp.seeds.begin(), mp.seeds.end());
        for (size_t q = 0; q < sv.size(); q += 12) {
            out << "seeds";
            for (size_t z = q; z < std::min(sv.size(), q + 12); z++) out << std::format(" {:05X}", sv[z]);
            out << '\n';
        }
    }
    std::printf("rfom-spurecomp: %zu survey images rebuilt from %s as %zu elfmap images (%zu kept as survey); seeds kept %zu of %zu\n", converted,
                elf.name.c_str(), merged_out, failed, seeds_kept, seeds_in);
    return true;
}

// --- Survey -> image list ------------------------------------------------------------------------
struct SurveyBlock { u32 pc; std::vector<u8> bytes; };
struct SurveyDma { u32 ea, lsa, size; };
struct SurveyImg { u32 ea, lsa, size, hash; std::string dir; };

// SPU ELFs embedded in the PPU executable (--embedded <ea>): one image per loadable segment,
// addressed through the PPU ELF (ea + segment offset), entry point as the first seed.
bool embedded_spu_elf(const PpuElf& elf, u32 ea, std::vector<Image>& images) {
    const u8* f = elf.at(ea, 52);
    if (!f || f[0] != 0x7F || f[1] != 'E' || f[4] != 1 || f[5] != 2 || read_be16(&f[18]) != 0x17) {
        std::fprintf(stderr, "rfom-spurecomp: no SPU ELF at %08X in %s\n", ea, elf.name.c_str());
        return false;
    }
    u32 entry = read_be32(&f[24]), phoff = read_be32(&f[28]);
    u16 phnum = read_be16(&f[44]), phent = read_be16(&f[42]);
    for (u32 k = 0; k < phnum; k++) {
        const u8* p = elf.at(ea + phoff + k * phent, phent);
        if (!p || read_be32(p) != 1) continue;
        u32 off = read_be32(p + 4), va = read_be32(p + 8), fs = read_be32(p + 16);
        const u8* bytes = fs ? elf.at(ea + off, fs) : nullptr;
        if (!bytes || va + fs > 0x40000) continue;
        Image img;
        img.elf = elf.name;
        img.ea = ea + off;
        img.ls = va;
        img.bytes.assign(bytes, bytes + fs);
        img.note = std::format("embedded SPU ELF at {:08X}", ea);
        if (img.contains(entry)) img.seeds.push_back(entry);
        images.push_back(std::move(img));
    }
    return true;
}

// --- Static seeds (Killzone 2, 2026-11-10: native code first, no survey needed) ------------------
// Entry points the control-flow walk cannot see (function pointers, jump tables, vtables) are found
// from the program's own constants: `ila rt, <ls>` immediates in its code and aligned 32-bit words in
// any of its segments that hold an LS address inside a code image. A candidate becomes a seed when the
// word there decodes and sits where a function can start: the image start, or right after a terminator
// (bi / br / bra / stop / stopd / iret) or padding (lnop / nop). A seed that is really data only costs
// compiled code that is never entered (the dispatcher runs compiled blocks only on a byte match).
struct StaticSeedStats { size_t ila = 0, words = 0, kept = 0, gaps = 0; };

bool is_padding(u32 w) { return (w & 0xFFFFFF80u) == 0x00200000u || (w & 0xFFFFFF80u) == 0x40200000u; }  // lnop / nop (any rt)

bool can_start(const Image& img, u32 a) {
    const u32 w = img.word(a);
    if (spu::decode(w) == spu::Op::invalid || w == 0) return false;
    if (a == img.ls) return true;
    const u32 prev = img.word(a - 4);
    if (is_padding(prev)) return true;
    switch (spu::decode(prev)) {
    case spu::Op::bi: case spu::Op::br: case spu::Op::bra: case spu::Op::stop: case spu::Op::stopd: case spu::Op::iret:
        return true;
    default: return false;
    }
}

// Gap seeds (Killzone 2, 2026-11-10; the PPU recompiler's gap scan, for SPU code): code the walk from the entry
// point and the constants never reaches is entered through pointers the program computes (the Edge zlib task's
// inflate core: 38 % of its words reached, 60-72 % interpreted during a level load). Every unreached word that
// can start a function (after a terminator or padding, not padding itself) and decodes word by word up to an
// unconditional branch, or into code already reached, becomes a seed; lowest address first, so a function's
// start is taken before its aligned loop heads. Data that happens to decode costs compiled code that never
// runs (blocks run only on a byte match).
size_t add_gap_seeds(std::vector<Image>& images, size_t first) {
    size_t added = 0;
    for (size_t k = first; k < images.size(); k++) {
        Image& img = images[k];
        if (img.seeds.empty()) continue;  // (a data segment: nothing pointed into it)
        const u32 end = img.ls + u32(img.bytes.size());
        u32 from = img.ls;
        for (;;) {
            std::set<u32> covered;
            for (const Function& f : discover(img)) covered.insert(f.body.begin(), f.body.end());
            u32 pick = UINT32_MAX;
            for (u32 a = from; a + 4 <= end && pick == UINT32_MAX; a += 4) {
                if (covered.count(a) || is_padding(img.word(a)) || !can_start(img, a)) continue;
                u32 n = 0;
                for (u32 pc = a; pc + 4 <= end; pc += 4, n++) {
                    if (pc != a && covered.count(pc)) { if (n >= 2) pick = a; break; }
                    const u32 w = img.word(pc);
                    const spu::Op op = spu::decode(w);
                    if (w == 0 || op == spu::Op::invalid || op == spu::Op::stop || op == spu::Op::stopd) break;
                    if (op == spu::Op::bi || op == spu::Op::br || op == spu::Op::bra || op == spu::Op::iret) { if (n >= 1) pick = a; break; }
                }
            }
            if (pick == UINT32_MAX) break;
            img.seeds.push_back(pick);
            from = pick + 4;
            added++;
        }
    }
    return added;
}

StaticSeedStats add_static_seeds(std::vector<Image>& images, size_t first) {
    StaticSeedStats st;
    auto code_image = [&](u32 a) -> Image* {
        for (size_t k = first; k < images.size(); k++)
            if (images[k].contains(a) && !(a & 3)) return &images[k];
        return nullptr;
    };
    std::set<std::pair<Image*, u32>> cands;
    for (size_t k = first; k < images.size(); k++) {
        const Image& src = images[k];
        for (u32 a = src.ls; a + 4 <= src.ls + u32(src.bytes.size()); a += 4) {
            const u32 w = src.word(a);
            u32 target = UINT32_MAX;
            if (spu::decode(w) == spu::Op::ila) { target = spu::i18(w); st.ila++; }
            if (target != UINT32_MAX) if (Image* t = code_image(target)) cands.insert({t, target});
            if (w && w < 0x40000 && !(w & 3)) if (Image* t = code_image(w)) { cands.insert({t, w}); st.words++; }
        }
    }
    for (auto& [img, a] : cands)
        if (can_start(*img, a)) { img->seeds.push_back(a); st.kept++; }
    return st;
}

// Job images inside the PPU executable, found by their header (Killzone 2, 2026-11-10; Heavenly Sword's job
// manager used the same layout): +0x10 header size (0x30: code starts there), +0x14 the job's LS footprint,
// +0x20 0xC0DEC0DE, +0x28 its LS base (0x4000). The file image runs to the next job / embedded SPU ELF / the
// footprint, whichever comes first. They become relocatable images (the job manager may place a job at
// another LS address than its header says: HS), seeded at the code start and from their own constants.
size_t add_job_images(const PpuElf& elf, const std::vector<u32>& elf_eas, std::vector<Image>& images) {
    std::vector<u32> starts;  // job image EAs
    for (auto& s : elf.segs)
        for (u64 o = 0x20; o + 0x30 <= s.size; o += 4)
            if (read_be32(&elf.data[s.off + o]) == 0xC0DEC0DEu) starts.push_back(u32(s.vaddr + o - 0x20));
    std::vector<u32> bounds(starts.begin(), starts.end());
    bounds.insert(bounds.end(), elf_eas.begin(), elf_eas.end());
    std::sort(bounds.begin(), bounds.end());
    size_t added = 0;
    for (u32 ea : starts) {
        const u8* h = elf.at(ea, 0x30);
        if (!h) continue;
        const u32 hdr = read_be32(h + 0x10), footprint = read_be32(h + 0x14), ls = read_be32(h + 0x28);
        if (hdr < 0x30 || hdr > 0x100 || (ls & 15) || ls >= 0x40000) {
            std::fprintf(stderr, "rfom-spurecomp: C0DEC0DE at %08X: unexpected header (size %X, LS %X); skipped\n", ea + 0x20, hdr, ls);
            continue;
        }
        u32 end = ea + std::min<u32>(footprint ? footprint : 0x3C000, 0x40000 - ls);
        if (auto nx = std::upper_bound(bounds.begin(), bounds.end(), ea); nx != bounds.end()) end = std::min(end, *nx);
        u32 size = (end - ea) & ~15u;
        while (size > hdr && !elf.at(ea, size)) size -= 16;
        const u8* p = elf.at(ea, size);
        if (!p || size <= hdr) continue;
        Image img;
        img.elf = elf.name;
        img.ea = ea;
        img.ls = ls;
        img.bytes.assign(p, p + size);
        img.reloc = true;
        img.note = std::format("job image (C0DEC0DE header, code at +{:X}, LS footprint {:X})", hdr, footprint);
        img.seeds.push_back(ls + hdr);
        images.push_back(std::move(img));
        added++;
    }
    return added;
}

bool images_from_survey(const std::vector<std::string>& dirs, const PpuElf& elf, std::vector<Image>& images) {
    std::vector<SurveyBlock> blocks;
    std::vector<SurveyDma> dmas;
    std::vector<SurveyImg> imgs;  // DMA'd images outside the executable, saved by the survey
    std::vector<std::filesystem::directory_entry> files;
    for (auto& dir : dirs)
        for (auto& e : std::filesystem::directory_iterator(dir)) files.push_back(e);
    for (auto& e : files) {
        if (e.path().extension() != ".txt") continue;
        std::ifstream in(e.path());
        std::string line;
        std::vector<SurveyBlock> file_blocks;
        std::vector<SurveyDma> file_dmas;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (line.rfind("dma ", 0) == 0) {
                SurveyDma d{};
                if (std::sscanf(line.c_str() + 4, "%x %x %x", &d.ea, &d.lsa, &d.size) == 3) file_dmas.push_back(d);
                continue;
            }
            if (line.rfind("img ", 0) == 0) {
                SurveyImg i{};
                if (std::sscanf(line.c_str() + 4, "%x %x %x %x", &i.ea, &i.lsa, &i.size, &i.hash) == 4) {
                    i.dir = e.path().parent_path().string();
                    imgs.push_back(i);
                }
                continue;
            }
            unsigned pc, hash, end;
            unsigned long long ent, n, ind;
            char hex[80];
            if (std::sscanf(line.c_str(), "%x %x %llu %llu %x %llu %70s", &pc, &hash, &ent, &n, &end, &ind, hex) != 7) continue;
            SurveyBlock b{pc, {}};
            for (int k = 0; hex[2 * k] && hex[2 * k + 1]; k++) { unsigned v; std::sscanf(hex + 2 * k, "%2x", &v); b.bytes.push_back(u8(v)); }
            file_blocks.push_back(std::move(b));
        }
        // Chunks of one image: contiguous in both EA and LS, all but the last 16 KB.
        std::sort(file_dmas.begin(), file_dmas.end(), [](auto& x, auto& y) { return std::tie(x.lsa, x.ea) < std::tie(y.lsa, y.ea); });
        std::vector<SurveyDma> merged;
        std::map<std::pair<u32, u32>, size_t> open_end;  // (ea end, ls end) of full-chunk runs -> merged index
        for (auto& d : file_dmas) {
            auto it = open_end.find({d.ea, d.lsa});
            size_t k;
            if (it != open_end.end()) {
                k = it->second;
                open_end.erase(it);
                merged[k].size += d.size;
            } else {
                k = merged.size();
                merged.push_back(d);
            }
            if ((merged[k].size & 0x3FFF) == 0 && d.size == 0x4000)
                open_end[{merged[k].ea + merged[k].size, merged[k].lsa + merged[k].size}] = k;
        }
        std::sort(file_blocks.begin(), file_blocks.end(), [](auto& x, auto& y) { return x.pc < y.pc; });
        for (auto& m : merged) {
            const u8* p = elf.at(m.ea, m.size);
            if (!p) continue;  // not in the executable: a streamed image, see `imgs` below
            bool code = false;
            auto b0 = std::lower_bound(file_blocks.begin(), file_blocks.end(), m.lsa, [](auto& b, u32 a) { return b.pc < a; });
            for (auto b = b0; b != file_blocks.end() && b->pc < m.lsa + m.size && !code; ++b)
                code = b->pc + b->bytes.size() <= m.lsa + m.size && b->bytes.size() >= 8 &&
                       std::memcmp(p + (b->pc - m.lsa), b->bytes.data(), b->bytes.size()) == 0;
            if (!code) continue;
            bool dup = false;
            for (auto& d : dmas) dup |= d.ea == m.ea && d.lsa == m.lsa && d.size == m.size;
            if (!dup) dmas.push_back(m);
        }
        blocks.insert(blocks.end(), file_blocks.begin(), file_blocks.end());
    }
    std::sort(dmas.begin(), dmas.end(), [](auto& x, auto& y) { return x.ea < y.ea; });
    for (auto& d : dmas) {
        Image img;
        img.elf = elf.name;
        img.ea = d.ea;
        img.ls = d.lsa;
        const u8* p = elf.at(d.ea, d.size);
        img.bytes.assign(p, p + d.size);
        images.push_back(std::move(img));
    }
    // Streamed images: the survey saved their bytes; one image per distinct hash and LS address (the
    // EA of a level's job code changes between runs, the bytes do not; the same job loaded at another
    // LS address is another image to compile: keyed by hash alone, a later survey's placement
    // replaced the earlier one and its compiled code was lost, 2026-10-30).
    // An image inside the executable normally comes from its "dma" lines above; the survey writes those only
    // below 0x10000000 (FoM / R2 / R3 code), and Heavenly Sword's job programs sit at 0x100xxxxx, recorded as
    // "img" lines only (its whole job manager at LS 0x4000 was left out, 2026-11-03): take those here, as
    // survey images (--elfmap rebuilds them from the executable), unless a "dma" line gave the same image.
    std::set<u64> seen;
    for (auto& i : imgs) {
        bool from_dma = false;
        for (auto& d : dmas) from_dma |= d.ea == i.ea && d.lsa == i.lsa && d.size == i.size;
        if (from_dma || !seen.insert(u64(i.hash) << 32 | i.lsa).second) continue;
        std::vector<u8> bytes = read_file(i.dir + std::format("/img_{:08X}.bin", i.hash));
        if (bytes.size() != i.size || fnv1a(bytes.data(), bytes.size()) != i.hash) {
            std::fprintf(stderr, "rfom-spurecomp: survey image %08X (%X bytes at LS %05X) is missing or damaged; skipped\n", i.hash, i.size, i.lsa);
            continue;
        }
        Image img;
        img.elf = "survey";
        img.ea = i.ea;
        img.ls = i.lsa;
        img.bytes = std::move(bytes);
        img.note = "streamed job code (bytes from the survey's LS dump)";
        images.push_back(std::move(img));
    }
    // Seeds: every executed block whose bytes match the image (embedded ELFs given with --embedded too).
    for (auto& img : images) {
        const u8* p = img.bytes.data();
        for (auto& b : blocks)
            if (b.pc >= img.ls && b.pc + b.bytes.size() <= img.ls + img.bytes.size() && b.bytes.size() >= 8 &&
                std::memcmp(p + (b.pc - img.ls), b.bytes.data(), b.bytes.size()) == 0)
                img.seeds.push_back(b.pc);
    }
    // Streamed images with no executed block at all are not code (data DMA'd next to code).
    std::erase_if(images, [](const Image& img) { return img.elf == "survey" && img.seeds.empty(); });
    return !images.empty();
}

bool write_images(const std::string& path, std::vector<Image>& images) {
    std::ofstream o(path);
    if (!o) return false;
    o << "# rfom-spurecomp image list: SPU code inside the game's executables (addresses and hashes only).\n"
         "# Generated with --survey/--write-images from an RFOM_SPU_SURVEY run; see docs/SPU_PLAN.md section 7.\n"
         "# image <elf> <ea> <ls base> <size> <fnv1a32 of the bytes> [note]; seeds = entry points not reached statically\n";
    for (auto& img : images) {
        std::vector<u32> kept;
        discover(img, &kept);
        o << std::format("image {} {:08X} {:05X} {:05X} {:08X}{}{}\n", img.elf, img.ea, img.ls, u32(img.bytes.size()),
                         fnv1a(img.bytes.data(), img.bytes.size()), img.note.empty() ? "" : " ", img.note);
        if (img.reloc) o << "reloc\n";  // (static job images: compiled position-independently)
        for (size_t k = 0; k < kept.size(); k += 12) {
            o << "seeds";
            for (size_t j = k; j < std::min(kept.size(), k + 12); j++) o << std::format(" {:05X}", kept[j]);
            o << '\n';
        }
        std::printf("image %08X -> LS %05X, 0x%X bytes: %zu survey seeds, %zu kept\n", img.ea, img.ls, u32(img.bytes.size()),
                    img.seeds.size(), kept.size());
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> elf_paths, spu_elfs, survey_dirs, raw_specs, image_dirs, pm_specs;
    std::vector<u32> embedded;
    u32 relocate = 0;
    bool jobs = false;  // --jobs: the C0DEC0DE job images inside the PPU executable (static list)
    std::string images_path, write_path, out_dir, elfmap_path;
    for (int k = 1; k < argc; k++) {
        std::string a = argv[k];
        auto val = [&]() -> std::string { return k + 1 < argc ? argv[++k] : ""; };
        if (a == "--elf") elf_paths.push_back(val());
        else if (a == "--spu-elf") spu_elfs.push_back(val());
        else if (a == "--images") images_path = val();
        else if (a == "--image-dir") image_dirs.push_back(val());  // where "survey" images' img_<hash>.bin files are
        else if (a == "--survey") survey_dirs.push_back(val());  // repeatable: surveys are merged
        else if (a == "--embedded") embedded.push_back(u32(std::stoul(val(), nullptr, 16)));  // SPU ELF inside the PPU ELF (survey mode)
        else if (a == "--elfmap") elfmap_path = val();  // rewrite this list's survey images as elfmap images (--write-images)
        else if (a == "--relocate") relocate = u32(std::stoul(val()));  // with --images / --write-images: fold jobs at >= n LS addresses
        else if (a == "--jobs") jobs = true;
        else if (a == "--pm") pm_specs.push_back(val());  // <ea>:<size>[:<ls>] (hex): a SPURS policy module in the executable (static list)
        else if (a == "--write-images") write_path = val();
        else if (a == "--out") out_dir = val();
        else if (a == "--raw") raw_specs.push_back(val());  // <file>@<ls base hex>: rfom-spu-fuzz test blobs
        else if (a == "--natives") {  // native kernels (spurecomp.hpp g_natives)
            std::ifstream nf(val());
            if (!nf) { std::fprintf(stderr, "rfom-spurecomp: cannot read --natives file\n"); return 2; }
            for (std::string ln; std::getline(nf, ln);) {
                std::istringstream ss(ln.substr(0, ln.find('#')));
                std::string fn, sym;
                if (ss >> fn >> sym) g_natives[fn] = sym;
            }
        }
        else { std::fprintf(stderr, "rfom-spurecomp: unknown option %s\n", a.c_str()); return 2; }
    }
    if (relocate) {
        // (n = 1: every streamed job image becomes relocatable. Heavenly Sword's job manager runs each job at
        // a different LS address than the survey saw it at, and a survey sees most jobs at one placement only.)
        if (images_path.empty() || write_path.empty() || relocate < 1) { std::fprintf(stderr, "rfom-spurecomp: --relocate <n >= 1> needs --images and --write-images\n"); return 2; }
        return write_relocated_list(images_path, write_path, relocate) ? 0 : 1;
    }
    std::vector<PpuElf> elfs(elf_paths.size());
    for (size_t k = 0; k < elf_paths.size(); k++)
        if (!elfs[k].load(elf_paths[k])) { std::fprintf(stderr, "rfom-spurecomp: %s is not a PPU ELF\n", elf_paths[k].c_str()); return 1; }

    if (!elfmap_path.empty()) {
        if (elfs.size() != 1 || write_path.empty() || image_dirs.empty()) { std::fprintf(stderr, "rfom-spurecomp: --elfmap needs one --elf, --image-dir and --write-images\n"); return 2; }
        return write_elfmap_list(elfmap_path, write_path, elfs[0], image_dirs) ? 0 : 1;
    }
    std::vector<Image> images;
    images.reserve(1024);  // functions keep pointers to their image
    // Static image list (no survey): every --embedded SPU ELF, seeded from its entry point and its own
    // code-address constants (add_static_seeds). Killzone 2, 2026-11-10.
    if (survey_dirs.empty() && (!embedded.empty() || jobs || !pm_specs.empty()) && !write_path.empty() && images_path.empty()) {
        if (elfs.size() != 1) { std::fprintf(stderr, "rfom-spurecomp: --embedded / --jobs need one --elf\n"); return 2; }
        // One group per program: an embedded ELF's segments seed each other; a job image seeds itself.
        auto report = [&](const char* what, u32 ea, size_t first, const StaticSeedStats& st) {
            size_t insns = 0, words = 0, funcs = 0;
            for (size_t k = first; k < images.size(); k++) {
                std::set<u32> body;
                for (const Function& f : discover(images[k])) { body.insert(f.body.begin(), f.body.end()); funcs++; }
                insns += body.size();
                words += images[k].bytes.size() / 4;
            }
            std::printf("static: %s %08X: %zu images, %zu functions, %zu of %zu words reached; seeds %zu from constants, %zu from gaps "
                        "(%zu ila, %zu address words seen)\n", what, ea, images.size() - first, funcs, insns, words, st.kept, st.gaps, st.ila, st.words);
        };
        for (u32 ea : embedded) {
            const size_t first = images.size();
            if (!embedded_spu_elf(elfs[0], ea, images)) return 1;
            StaticSeedStats st = add_static_seeds(images, first);
            st.gaps = add_gap_seeds(images, first);
            report("SPU ELF", ea, first, st);
        }
        // --pm <ea>:<size>[:<ls>]: a SPURS policy module in the executable. The runtime's SPURS kernel copies it to LS 0xA00
        // itself (no DMA, so no survey sees it); seeded at its entry (its first word) and like an embedded program.
        for (const std::string& spec : pm_specs) {
            u32 ea = 0, size = 0, ls = 0xA00;
            if (std::sscanf(spec.c_str(), "%x:%x:%x", &ea, &size, &ls) < 2 || !elfs[0].at(ea, size)) { std::fprintf(stderr, "rfom-spurecomp: --pm %s: not <ea>:<size>[:<ls>] inside %s\n", spec.c_str(), elfs[0].name.c_str()); return 2; }
            const size_t first = images.size();
            Image img;
            img.elf = elfs[0].name;
            img.ea = ea;
            img.ls = ls;
            img.bytes.assign(elfs[0].at(ea, size), elfs[0].at(ea, size) + size);
            img.note = std::format("SPURS policy module (loaded at LS {:05X} by the SPURS kernel)", ls);
            img.seeds.push_back(ls);
            images.push_back(std::move(img));
            StaticSeedStats st = add_static_seeds(images, first);
            st.gaps = add_gap_seeds(images, first);
            report("policy module", ea, first, st);
        }
        if (jobs) {
            std::vector<Image> found;
            const size_t n = add_job_images(elfs[0], embedded, found);
            std::printf("static: %zu C0DEC0DE job images in %s\n", n, elfs[0].name.c_str());
            for (Image& img : found) {
                const size_t first = images.size();
                images.push_back(std::move(img));
                StaticSeedStats st = add_static_seeds(images, first);
                st.gaps = add_gap_seeds(images, first);
                report("job", images.back().ea, first, st);
            }
        }
        return write_images(write_path, images) ? 0 : 1;
    }
    if (!survey_dirs.empty()) {
        if (elfs.size() != 1 || write_path.empty()) { std::fprintf(stderr, "rfom-spurecomp: --survey needs one --elf and --write-images\n"); return 2; }
        for (u32 ea : embedded)
            if (!embedded_spu_elf(elfs[0], ea, images)) return 1;
        if (!images_from_survey(survey_dirs, elfs[0], images)) { std::fprintf(stderr, "rfom-spurecomp: no code images in the surveys\n"); return 1; }
        return write_images(write_path, images) ? 0 : 1;
    }
    if (image_dirs.empty()) image_dirs = survey_dirs;
    if (!images_path.empty() && !read_images(images_path, elfs, image_dirs, images)) return 1;
    for (auto& p : spu_elfs)
        if (!load_spu_elf(p, images)) { std::fprintf(stderr, "rfom-spurecomp: %s is not an SPU ELF\n", p.c_str()); return 1; }
    // --raw <file>@<ls>: raw big-endian code at LS <ls>, an entry every 8 bytes (one instruction
    // under test + bi $0 each, written by rfom-spu-fuzz --gen).
    for (auto& spec : raw_specs) {
        size_t at = spec.rfind('@');
        std::ifstream in(spec.substr(0, at), std::ios::binary);
        Image img;
        img.bytes.assign(std::istreambuf_iterator<char>(in), {});
        img.elf = "raw";
        img.ls = at == std::string::npos ? 0 : std::strtoul(spec.c_str() + at + 1, nullptr, 16);
        img.reloc = spec.ends_with(",reloc");  // (rfom-spu-fuzz-rc --base: compiled code run at another address)
        if (img.bytes.empty() || img.bytes.size() % 8 || img.ls % 8 || img.ls + img.bytes.size() > 0x40000) {
            std::fprintf(stderr, "rfom-spurecomp: %s: expected <file>@<ls base> with whole 8-byte entries\n", spec.c_str());
            return 1;
        }
        for (u32 o = 0; o < img.bytes.size(); o += 8) img.seeds.push_back(img.ls + o);
        images.push_back(std::move(img));
    }
    if (images.empty() || out_dir.empty()) {
        std::fprintf(stderr, "usage: rfom-spurecomp (--elf <ppu.elf> --images <list> | --spu-elf <elf>...) --out <dir>\n"
                             "       rfom-spurecomp --elf <ppu.elf> --survey <dir> --write-images <list>\n");
        return 2;
    }

    // Discover, name (start + hash of bytes and entry points) and number the functions.
    std::vector<Function> all;
    std::map<std::string, u32> ids;
    for (auto& img : images) {
        for (Function& f : discover(img)) {
            // Masked immediates and branch hints are not part of the code: variants that differ
            // only there share one compiled function.
            u32 h = 2166136261u;
            for (u32 a : f.body) {
                u32 w = img.word(a);
                if (u32 m = masked_mask(w)) w &= m;
                else if (spu::Op op = spu::decode(w); op == spu::Op::hbr || op == spu::Op::hbra || op == spu::Op::hbrr) w &= 0xFE000000u;
                h = fnv1a(reinterpret_cast<const u8*>(&w), 4, h);
            }
            for (u32 l : f.labels) h = fnv1a(reinterpret_cast<const u8*>(&l), 4, h);
            f.name = std::format("spu_{}{:05X}_{:08X}", img.reloc ? "r" : "", f.start, h);  // (relocatable code: other code)
            auto [it, fresh] = ids.try_emplace(f.name, u32(ids.size()));
            f.id = it->second;
            all.push_back(std::move(f));
        }
    }
    std::string desc = std::format("{} images", images.size());
    if (!elfs.empty()) desc += " from " + elfs[0].name;
    else if (!spu_elfs.empty()) desc += " from SPU ELF tests";
    else if (!raw_specs.empty()) desc += " from raw test blobs";
    return emit(all, out_dir, desc) ? 0 : 1;
}
