// rfom-spurecomp: SPU code -> C++ (docs/SPU_PLAN.md §7).
#pragma once
#include <rfom/types.hpp>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace rfom::spurecomp {

// SPU code as it sits in LS: `bytes` occupy LS [ls, ls + bytes.size()).
struct Image {
    std::string elf;   // source file name (for the image list)
    std::string note;  // free text (who loads it)
    u32 ea = 0;        // address in the PPU executable (0 for SPU ELF segments)
    u32 ls = 0;
    std::vector<u8> bytes;
    std::vector<u32> seeds;  // known entry points (LS addresses)
    // Job code the game loads at many LS addresses ("reloc" in the image list): compiled once at
    // `ls`, position-independently; the dispatcher finds it at any 16-byte offset by its words.
    bool reloc = false;

    bool contains(u32 a) const { return a >= ls && a + 4 <= ls + u32(bytes.size()); }
    u32 word(u32 a) const { return read_be32(&bytes[a - ls]); }
};

struct Function {
    u32 start = 0;
    std::set<u32> body;    // instruction addresses
    std::set<u32> labels;  // block starts; every label is also an entry point
    std::set<u32> calls;   // direct call targets (brsl/brasl) inside the image
    const Image* image = nullptr;
    std::string name;
    u32 id = 0;
};

u32 fnv1a(const u8* p, size_t n, u32 h = 2166136261u);

// Discovers the functions of one image from its seeds (ascending) plus every call target.
// `kept_roots` receives the seeds that started a function (the rest were already covered).
std::vector<Function> discover(const Image& img, std::vector<u32>* kept_roots = nullptr);

// Verification mask of an instruction word whose immediate the game patches (0: exact match).
u32 masked_mask(u32 insn);

// --natives <file>: compiled function name -> native kernel (runtime, namespace rfom::spu::native) called instead of the
// compiled body once every block of the function verified (lines "<function name> <native name>", # comments)
extern std::map<std::string, std::string> g_natives;

// Writes spu_decls.hpp, spu_funcs_NNN.cpp and spu_table.cpp to `out`. Returns false on error.
bool emit(const std::vector<Function>& fns, const std::string& out, const std::string& description);

} // namespace rfom::spurecomp
