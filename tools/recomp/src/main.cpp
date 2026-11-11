// rfom-recomp: statically recompiles the PPU code of a decrypted PS3 ELF into C++.
//
//   rfom-recomp --elf <EBOOT.elf> --out <dir> [--config <file>] [--cia] [-v]
//
// The output directory receives generated C++ sources only. They are derived
// from the user's own game files at install time and must never be
// distributed (the project's .gitignore excludes them).
#include "recomp.hpp"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <format>
#include <sstream>

namespace fs = std::filesystem;
using namespace recomp;

namespace recomp {

static u32 parse_u32(const std::string& s) { return u32(std::stoul(s, nullptr, 0)); }

bool load_config(const std::string& path, Config& cfg, std::string& err) {
    std::ifstream in(path);
    if (!in) { err = "cannot open config " + path; return false; }
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        n++;
        if (auto h = line.find('#'); h != std::string::npos) line.resize(h);
        std::istringstream ss(line);
        std::string kw;
        if (!(ss >> kw)) continue;
        try {
            std::string a;
            if (kw == "function") {
                ss >> a; u32 addr = parse_u32(a);
                cfg.extra_functions.insert(addr);
                std::string name; if (ss >> name) cfg.names[addr] = name;
            } else if (kw == "nofunction") {
                ss >> a; cfg.no_functions.insert(parse_u32(a));
            } else if (kw == "name") {
                std::string name; ss >> a >> name; cfg.names[parse_u32(a)] = name;
            } else if (kw == "jumptable") {
                ss >> a; u32 at = parse_u32(a);
                std::vector<u32> t; std::string x;
                while (ss >> x) t.push_back(parse_u32(x));
                cfg.jump_tables[at] = t;
            } else if (kw == "hook") {
                ss >> a; cfg.hooks.insert(parse_u32(a));
            } else if (kw == "setjmp_call") {
                ss >> a; cfg.setjmp_calls.insert(parse_u32(a));
            } else if (kw == "longjmp_call") {
                ss >> a; cfg.longjmp_calls.insert(parse_u32(a));
            } else if (kw == "funcs_per_file") {
                ss >> a; cfg.funcs_per_file = parse_u32(a);
            } else {
                err = std::format("{}:{}: unknown keyword '{}'", path, n, kw); return false;
            }
        } catch (...) {
            err = std::format("{}:{}: parse error", path, n); return false;
        }
    }
    return true;
}

std::string disasm_name(u32) { return {}; }

} // namespace recomp

static u64 fnv1a(const std::vector<u8>& d) {
    u64 h = 0xcbf29ce484222325ull;
    for (u8 c : d) { h ^= c; h *= 0x100000001b3ull; }
    return h;
}

static bool write_if_changed(const fs::path& p, const std::string& content) {
    std::ifstream in(p, std::ios::binary);
    if (in) {
        std::string old((std::istreambuf_iterator<char>(in)), {});
        if (old == content) return false;
    }
    std::ofstream out(p, std::ios::binary);
    out << content;
    return true;
}

int main(int argc, char** argv) {
    std::string elf_path, out_dir, cfg_path, funcs_path;
    bool verbose = false;
    Program p;
    for (int k = 1; k < argc; k++) {
        std::string a = argv[k];
        if (a == "--elf" && k + 1 < argc) elf_path = argv[++k];
        else if (a == "--out" && k + 1 < argc) out_dir = argv[++k];
        else if (a == "--config" && k + 1 < argc) cfg_path = argv[++k];
        else if (a == "--cia") p.cfg.emit_cia = true;
        else if (a == "--trace-funcs") p.cfg.emit_trace = true;
        else if (a == "-v") verbose = true;
        else if (a == "--write-funcs" && k + 1 < argc) funcs_path = argv[++k];  // "addr toc" per function (Ghidra RfomImportFunctions)
        else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (elf_path.empty() || out_dir.empty()) {
        std::fprintf(stderr, "usage: rfom-recomp --elf <decrypted.elf> --out <dir> [--config <file>] [--cia] [--trace-funcs] [-v]\n");
        return 2;
    }
    {
        std::ifstream in(elf_path, std::ios::binary);
        if (!in) { std::fprintf(stderr, "cannot open %s\n", elf_path.c_str()); return 1; }
        p.img.file.assign(std::istreambuf_iterator<char>(in), {});
    }
    if (auto err = elf::parse(p.img)) { std::fprintf(stderr, "%s: %s\n", elf_path.c_str(), err->c_str()); return 1; }
    if (!cfg_path.empty()) {
        std::string err;
        if (!load_config(cfg_path, p.cfg, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    }
    if (verbose) {
        std::printf("[elf] entry OPD %08llX -> func %08X toc %08X, %zu segments, %zu imports, %zu exports\n",
                    (unsigned long long)p.img.entry, p.img.entry_func, p.img.toc, p.img.segments.size(),
                    p.img.imports.size(), p.img.exports.size());
        for (auto& s : p.img.segments)
            std::printf("  seg type=%08X flags=%X vaddr=%08llX filesz=%08llX memsz=%08llX\n", s.type, s.flags,
                        (unsigned long long)s.vaddr, (unsigned long long)s.filesz, (unsigned long long)s.memsz);
    }

    analyze(p, verbose);

    // config "setjmp_call": the instruction after the call is where a guest longjmp resumes (a label), one per function
    for (u32 a : p.cfg.setjmp_calls) {
        auto it = p.funcs.upper_bound(a);
        if (it == p.funcs.begin() || a >= std::prev(it)->second.end) {
            std::fprintf(stderr, "rfom-recomp: setjmp_call %08X is not inside a function\n", a);
            return 1;
        }
        Function& f = std::prev(it)->second;
        for (u32 b : p.cfg.setjmp_calls)
            if (b != a && b >= f.start && b < f.end) {
                std::fprintf(stderr, "rfom-recomp: two setjmp_call entries in function %08X\n", f.start);
                return 1;
            }
        f.labels.insert(a + 4);
    }

    // --write-funcs <file>: every function with the TOC of its code region (several TOCs in early-SDK
    // executables: Ghidra needs r2 per function, tools/ghidra/RfomImportFunctions.java)
    if (!funcs_path.empty()) {
        std::string out;
        for (auto& [a, f] : p.funcs) out += std::format("{:08X} {:08X}\n", a, p.toc_at(a));
        std::ofstream(funcs_path, std::ios::binary) << out;
        std::printf("rfom-recomp: %zu functions written to %s\n", p.funcs.size(), funcs_path.c_str());
    }

    fs::create_directories(out_dir);
    const u64 hash = fnv1a(p.img.file);

    // Header with declarations.
    std::string hdr;
    hdr += "// Generated by rfom-recomp from the user's own game files. DO NOT DISTRIBUTE.\n#pragma once\n";
    hdr += "#include <rfom/ppu.hpp>\n\n#define PPU_FUNC(name) void name(rfom::PPUContext& ctx, rfom::u8* base)\n\n";
    for (auto& [a, f] : p.funcs) hdr += std::format("PPU_FUNC({});\n", p.fname(a));
    write_if_changed(fs::path(out_dir) / "ppu_recomp.hpp", hdr);

    size_t file_idx = 0, in_file = 0, unsupported = 0, insns = 0;
    std::string body;
    auto flush = [&]() {
        if (body.empty()) return;
        std::string s = "// Generated by rfom-recomp. DO NOT DISTRIBUTE.\n#include \"ppu_recomp.hpp\"\n"
                        "using namespace rfom;\n\n" + body;
        write_if_changed(fs::path(out_dir) / std::format("ppu_funcs_{:03}.cpp", file_idx), s);
        file_idx++; in_file = 0; body.clear();
    };
    for (auto& [a, f] : p.funcs) {
        unsupported += emit_function(p, f, body);
        insns += (f.end - f.start) / 4;
        if (++in_file >= p.cfg.funcs_per_file) flush();
    }
    flush();

    std::string tbl = "// Generated by rfom-recomp. DO NOT DISTRIBUTE.\n#include \"ppu_recomp.hpp\"\n#include <rfom/runtime.hpp>\n\n";
    tbl += "extern const rfom::RecompInfo rfom_recomp_info;\n\nstatic const rfom::FuncEntry rfom_ppu_funcs[] = {\n";
    for (auto& [a, f] : p.funcs) tbl += std::format("    {{0x{:08X}, {}}},\n", a, p.fname(a));
    tbl += "};\n";
    tbl += std::format("const rfom::RecompInfo rfom_recomp_info = {{\n    0x{:016X}ull, // image hash (FNV-1a)\n"
                       "    0x{:08X}, // entry function\n    0x{:08X}, // TOC\n    rfom_ppu_funcs,\n    {},\n}};\n",
                       hash, p.img.entry_func, p.img.toc, p.funcs.size());
    write_if_changed(fs::path(out_dir) / "ppu_table.cpp", tbl);

    // Clean up stale chunk files from earlier runs.
    for (size_t k = file_idx;; k++) {
        fs::path old = fs::path(out_dir) / std::format("ppu_funcs_{:03}.cpp", k);
        if (!fs::exists(old)) break;
        fs::remove(old);
    }

    std::printf("rfom-recomp: %zu functions, %zu instructions, %zu unsupported, %zu source files -> %s\n",
                p.funcs.size(), insns, unsupported, file_idx, out_dir.c_str());
    return 0;
}
