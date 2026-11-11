#pragma once
#include <rfom/elf.hpp>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <unordered_map>

namespace recomp {

using namespace rfom;

struct Config {
    std::set<u32> extra_functions;                          // forced function starts
    std::set<u32> no_functions;                             // addresses that must not start a function
    std::map<u32, std::vector<u32>> jump_tables;            // bctr address -> targets
    std::map<u32, std::string> names;                       // optional symbol names
    std::set<u32> hooks;                                    // instructions preceded by rfom::guest_hook
    // Guest setjmp / longjmp (a static recompilation cannot return twice from a call): the `bl` to the
    // guest's setjmp in a function that must be resumable, and each `bl` to its longjmp. After the guest
    // longjmp has restored the registers from the jmp_buf, the call site throws rfom::GuestLongjmp; the
    // function with the setjmp call catches it when the restored r1 is its own frame and resumes after
    // the setjmp call (r3 = the longjmp value), otherwise passes it on.
    std::set<u32> setjmp_calls;
    std::set<u32> longjmp_calls;
    u32 funcs_per_file = 1500;
    bool emit_cia = false;                                  // track guest PC for debugging
    bool emit_trace = false;                                // function-entry trace hooks
};

struct Function {
    u32 start = 0;
    u32 end = 0;                 // exclusive
    std::set<u32> labels;        // internal branch targets
    bool falls_through = false;  // last instruction may fall into the next function
};

struct Program {
    elf::Image img;
    Config cfg;
    std::map<u32, Function> funcs;
    std::vector<std::pair<u32, u32>> code_ranges;           // [start, end) of executable data
    std::unordered_map<u32, std::vector<u32>> jump_tables;  // resolved (config + detected)
    std::map<u32, u32> data_in_code;                        // [start, end) of tables embedded in .text
    // Function -> TOC from the function descriptors. Early SDK (1.80, Heavenly Sword) executables
    // carry several TOCs (one per group of objects); code between two descriptor-backed functions
    // uses the TOC of the preceding one.
    std::map<u32, u32> func_toc;

    u32 toc_at(u32 a) const {
        auto it = func_toc.upper_bound(a);
        if (it == func_toc.begin()) return img.toc;
        return std::prev(it)->second;
    }

    bool in_code(u32 a) const {
        for (auto& r : code_ranges) if (a >= r.first && a < r.second) return true;
        return false;
    }
    // Returns the end of the embedded data range containing `a`, or 0.
    u32 data_end(u32 a) const {
        auto it = data_in_code.upper_bound(a);
        if (it == data_in_code.begin()) return 0;
        --it;
        return a < it->second ? it->second : 0;
    }
    u32 insn(u32 a) const { return img.r32(a).value_or(0); }
    // Direct branch whose target is a function descriptor instead of code
    // (only produced by lld's incomplete ELFv1 support in our test binaries).
    u32 resolve_target(u32 t) const {
        if (in_code(t)) return t;
        if (img.opd64) { if (img.r32(t) == 0u) if (auto f = img.r32(t + 4)) if (in_code(*f)) return *f; }
        else if (auto f = img.r32(t)) if (in_code(*f) && img.r32(t + 4) == img.toc) return *f;
        return t;
    }
    std::string fname(u32 a) const;
};

bool load_config(const std::string& path, Config& cfg, std::string& err);
void analyze(Program& p, bool verbose);
// Emits C++ for one function into `out`. Returns count of unsupported instructions.
size_t emit_function(const Program& p, const Function& f, std::string& out);
// True when the emitter translates the word at `addr` (no unimplemented_insn). Used by the gap scan.
bool insn_translatable(const Program& p, u32 addr);
// Instruction mnemonic for comments (best effort).
std::string disasm_name(u32 insn);

} // namespace recomp
