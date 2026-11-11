// Minimal PS3 (CELL OS Lv-2) ELF64 big-endian parser, header-only.
// Used both by the recompiler (code analysis) and the runtime (loading the
// user's executable segments into guest memory at launch).
#pragma once
#include "types.hpp"
#include <string>
#include <vector>
#include <optional>

namespace rfom::elf {

enum : u32 {
    PT_LOAD = 1,
    PT_TLS = 7,
    PT_PROC_PARAM = 0x60000001,
    PT_PROC_PRX = 0x60000002,
};
enum : u32 { PF_X = 1, PF_W = 2, PF_R = 4 };

struct Segment {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 filesz;
    u64 memsz;
    u64 align;
};

struct Section {
    std::string name;
    u32 type;
    u64 flags;
    u64 addr;
    u64 offset;
    u64 size;
};

struct Import {
    std::string module;
    u32 nid;
    u32 stub_slot;   // guest address of the u32 slot the loader patches
    bool is_variable;
};

struct Export {
    std::string module;
    u32 nid;
    u32 addr;        // OPD address for functions
};

struct ProcParam {
    bool present = false;
    u32 sdk_version = 0;
    s32 primary_prio = 1001;
    u32 primary_stacksize = 0x10000;
    u32 malloc_pagesize = 0x100000;
    u32 ppc_seg = 0;
};

struct TLSInfo {
    bool present = false;
    u32 addr = 0, filesz = 0, memsz = 0, align = 0;
};

struct Image {
    std::vector<u8> file;           // raw file bytes
    u16 machine = 0;
    u8 osabi = 0;
    u64 entry = 0;                  // address of the entry OPD
    u32 entry_func = 0;             // resolved code address
    u32 toc = 0;                    // TOC (r2) from the entry OPD
    bool opd64 = false;             // 24-byte OPDs (non-PS3 ELFv1, test binaries only)
    std::vector<Segment> segments;
    std::vector<Section> sections;
    std::vector<Import> imports;
    std::vector<Export> exports;
    ProcParam proc_param;
    TLSInfo tls;

    // Read a big-endian value at a guest virtual address (from file image).
    const u8* ptr(u64 vaddr, u64 len = 1) const {
        for (const auto& s : segments) {
            if (s.type != PT_LOAD) continue;
            if (vaddr >= s.vaddr && vaddr + len <= s.vaddr + s.filesz)
                return file.data() + s.offset + (vaddr - s.vaddr);
        }
        return nullptr;
    }
    bool mapped(u64 vaddr) const {
        for (const auto& s : segments)
            if (s.type == PT_LOAD && vaddr >= s.vaddr && vaddr < s.vaddr + s.memsz) return true;
        return false;
    }
    bool executable(u64 vaddr) const {
        for (const auto& s : segments)
            if (s.type == PT_LOAD && (s.flags & PF_X) && vaddr >= s.vaddr && vaddr < s.vaddr + s.filesz) return true;
        return false;
    }
    std::optional<u32> r32(u64 vaddr) const { auto p = ptr(vaddr, 4); if (!p) return std::nullopt; return read_be32(p); }
    std::optional<u16> r16(u64 vaddr) const { auto p = ptr(vaddr, 2); if (!p) return std::nullopt; return read_be16(p); }
    std::optional<u8> r8(u64 vaddr) const { auto p = ptr(vaddr, 1); if (!p) return std::nullopt; return *p; }
    std::string cstr(u64 vaddr, size_t max = 256) const {
        std::string s;
        for (size_t i = 0; i < max; i++) { auto c = r8(vaddr + i); if (!c || !*c) break; s.push_back(char(*c)); }
        return s;
    }
};

// Parse an ELF file already loaded into memory. Returns an error string on failure.
inline std::optional<std::string> parse(Image& img) {
    const auto& f = img.file;
    if (f.size() < 64 || f[0] != 0x7F || f[1] != 'E' || f[2] != 'L' || f[3] != 'F')
        return "not an ELF file (is it still an encrypted SELF? decrypt it with RPCS3 first)";
    if (f[4] != 2 || f[5] != 2) return "not a 64-bit big-endian ELF";
    img.osabi = f[7];
    img.machine = read_be16(&f[18]);
    if (img.machine != 21) return "not a PowerPC64 ELF";
    img.entry = read_be64(&f[24]);
    u64 phoff = read_be64(&f[32]);
    u64 shoff = read_be64(&f[40]);
    u16 phentsize = read_be16(&f[54]), phnum = read_be16(&f[56]);
    u16 shentsize = read_be16(&f[58]), shnum = read_be16(&f[60]), shstrndx = read_be16(&f[62]);

    for (u32 i = 0; i < phnum; i++) {
        u64 o = phoff + u64(i) * phentsize;
        if (o + 56 > f.size()) return "truncated program headers";
        Segment s;
        s.type = read_be32(&f[o]);
        s.flags = read_be32(&f[o + 4]);
        s.offset = read_be64(&f[o + 8]);
        s.vaddr = read_be64(&f[o + 16]);
        s.filesz = read_be64(&f[o + 32]);
        s.memsz = read_be64(&f[o + 40]);
        s.align = read_be64(&f[o + 48]);
        if (s.offset + s.filesz > f.size()) return "segment exceeds file size";
        img.segments.push_back(s);
    }

    if (shoff && shnum && shoff + u64(shnum) * shentsize <= f.size()) {
        u64 stroff = 0;
        if (shstrndx < shnum) stroff = read_be64(&f[shoff + u64(shstrndx) * shentsize + 24]);
        for (u32 i = 0; i < shnum; i++) {
            u64 o = shoff + u64(i) * shentsize;
            Section s;
            u32 nameoff = read_be32(&f[o]);
            s.type = read_be32(&f[o + 4]);
            s.flags = read_be64(&f[o + 8]);
            s.addr = read_be64(&f[o + 16]);
            s.offset = read_be64(&f[o + 24]);
            s.size = read_be64(&f[o + 32]);
            if (stroff && stroff + nameoff < f.size())
                for (u64 k = stroff + nameoff; k < f.size() && f[k]; k++) s.name.push_back(char(f[k]));
            img.sections.push_back(s);
        }
    }

    // Entry: e_entry points at an OPD. PS3 uses 8-byte descriptors
    // {u32 func, u32 toc}; generic PPC64 ELFv1 (our test binaries) uses
    // 24-byte {u64 func, u64 toc, u64 env}. ELFv2 points straight at code.
    if (img.executable(img.entry)) {
        img.entry_func = u32(img.entry);
    } else if (auto fn = img.r32(img.entry)) {
        if (*fn == 0 && img.r32(img.entry + 4) && img.executable(*img.r32(img.entry + 4))) {
            img.opd64 = true;
            img.entry_func = *img.r32(img.entry + 4);
            img.toc = img.r32(img.entry + 12).value_or(0);
        } else {
            img.entry_func = *fn;
            img.toc = img.r32(img.entry + 4).value_or(0);
        }
    } else {
        img.entry_func = u32(img.entry);
    }

    for (const auto& s : img.segments) {
        if (s.type == PT_TLS) {
            img.tls.present = true;
            img.tls.addr = u32(s.vaddr); img.tls.filesz = u32(s.filesz);
            img.tls.memsz = u32(s.memsz); img.tls.align = u32(s.align);
        } else if (s.type == PT_PROC_PARAM && s.filesz >= 0x20) {
            const u8* p = f.data() + s.offset;
            if (read_be32(p + 4) == 0x13bcc5f6) {
                img.proc_param.present = true;
                img.proc_param.sdk_version = read_be32(p + 12);
                img.proc_param.primary_prio = s32(read_be32(p + 16));
                img.proc_param.primary_stacksize = read_be32(p + 20);
                img.proc_param.malloc_pagesize = read_be32(p + 24);
                img.proc_param.ppc_seg = read_be32(p + 28);
            }
        } else if (s.type == PT_PROC_PRX && s.filesz >= 0x20) {
            const u8* p = f.data() + s.offset;
            if (read_be32(p + 4) != 0x1b434cec) continue;
            u32 libent_start = read_be32(p + 16), libent_end = read_be32(p + 20);
            u32 libstub_start = read_be32(p + 24), libstub_end = read_be32(p + 28);
            // Imports (libstub): ppu_prx_module_info entries.
            for (u32 a = libstub_start; a < libstub_end;) {
                auto sz = img.r8(a);
                if (!sz || *sz == 0) break;
                u16 nfunc = img.r16(a + 6).value_or(0);
                u16 nvar = img.r16(a + 8).value_or(0);
                std::string name = img.cstr(img.r32(a + 0x10).value_or(0));
                u32 nids = img.r32(a + 0x14).value_or(0);
                u32 addrs = img.r32(a + 0x18).value_or(0);
                u32 vnids = img.r32(a + 0x1C).value_or(0);
                u32 vstubs = img.r32(a + 0x20).value_or(0);
                for (u32 k = 0; k < nfunc; k++)
                    img.imports.push_back({name, img.r32(nids + 4 * k).value_or(0), addrs + 4 * k, false});
                for (u32 k = 0; k < nvar; k++)
                    img.imports.push_back({name, img.r32(vnids + 4 * k).value_or(0), vstubs + 4 * k, true});
                a += *sz;
            }
            // Exports (libent): ppu_prx_module_export entries.
            for (u32 a = libent_start; a < libent_end;) {
                auto sz = img.r8(a);
                if (!sz || *sz == 0) break;
                u16 nfunc = img.r16(a + 6).value_or(0);
                u32 name_addr = img.r32(a + 0x10).value_or(0);
                std::string name = name_addr ? img.cstr(name_addr) : std::string("(main)");
                u32 nids = img.r32(a + 0x14).value_or(0);
                u32 addrs = img.r32(a + 0x18).value_or(0);
                for (u32 k = 0; k < nfunc; k++)
                    img.exports.push_back({name, img.r32(nids + 4 * k).value_or(0), img.r32(addrs + 4 * k).value_or(0)});
                a += *sz;
            }
        }
    }
    return std::nullopt;
}

} // namespace rfom::elf
