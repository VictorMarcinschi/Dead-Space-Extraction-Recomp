// Function discovery for PPU code.
//
// Strategy:
//  1. Strong seeds: entry point, exported functions, every OPD (function
//     descriptor {code, toc}) found in data whose TOC matches the module TOC,
//     and functions forced by the config file.
//  2. For each known function start, follow intra-procedural control flow up
//     to the next known start. Calls (bl) and branches leaving the range add
//     new seeds (tail calls). Repeat until nothing changes.
//  3. Remaining uncovered code gaps that look like code become seeds too.
#include "recomp.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <format>
#include <optional>

namespace recomp {

std::string Program::fname(u32 a) const {
    auto it = cfg.names.find(a);
    if (it != cfg.names.end()) return it->second;
    return std::format("sub_{:08X}", a);
}

enum class Flow { Normal, Branch, CondBranch, Call, CondCall, Return, CondReturn, IndJump, CondIndJump, IndCall, End };

struct BranchInfo {
    Flow flow = Flow::Normal;
    u32 target = 0;
};

static BranchInfo branch_info(const Program& p, u32 addr, u32 i) {
    BranchInfo b;
    u32 op = i >> 26;
    if (op == 18) {
        s32 li = s32(i & 0x03FFFFFC);
        if (li & 0x02000000) li |= ~0x03FFFFFF;
        b.target = ((i >> 1) & 1) ? u32(li) : addr + u32(li);
        b.target = p.resolve_target(b.target);
        b.flow = (i & 1) ? Flow::Call : Flow::Branch;
    } else if (op == 16) {
        u32 bo = (i >> 21) & 31;
        s32 bd = s16(i & 0xFFFC);
        b.target = ((i >> 1) & 1) ? u32(bd) : addr + u32(bd);
        bool always = (bo & 0x14) == 0x14;
        if (i & 1) b.flow = always ? Flow::Call : Flow::CondCall;
        else b.flow = always ? Flow::Branch : Flow::CondBranch;
    } else if (op == 19) {
        u32 xo = (i >> 1) & 0x3FF;
        u32 bo = (i >> 21) & 31;
        bool always = (bo & 0x14) == 0x14;
        if (xo == 16) {
            if (i & 1) b.flow = Flow::IndCall;
            else b.flow = always ? Flow::Return : Flow::CondReturn;
        } else if (xo == 528) {
            if (i & 1) b.flow = Flow::IndCall;
            else b.flow = always ? Flow::IndJump : Flow::CondIndJump;
        }
    } else if (op == 31 && ((i >> 1) & 0x3FF) == 4 && ((i >> 21) & 31) == 31) {
        b.flow = Flow::End; // unconditional trap (tw 31,...)
    } else if (i == 0) {
        b.flow = Flow::End; // zero word: padding / data
    }
    return b;
}

static bool plausible_code(u32 i) {
    if (i == 0 || i == 0x60000000) return false;
    u32 op = i >> 26;
    switch (op) {
    case 0: case 1: case 5: case 6: case 9: case 22: case 56: case 57: case 60: case 61:
        return false;
    default:
        return true;
    }
}

// Jump-table detection for the switch idiom of the PS3 toolchain:
//
//   cmplwi crN, rX, n-1 ; bgt crN, default        bound (usually just before)
//   lwz    rB, d(r2 | r30)                         &table
//   rldic  rI, rX, 2, 30 | rlwinm rI, rX, 2, ...   index * 4
//   lwzx   rO, rI, rB    | lwax rO, rI, rB         offset = table[index]
//   [extsw rO, rO | extsh rE, rO | extsw rE, rO]   (R2: 16-bit offsets, extended into another register)
//   add    rT, rE, rB                              target = table + offset
//   mtctr  rT
//   bctr
//   .long  case_k - table, ...                     table follows the bctr
//
// R2 (BCES00226) loads the table address through the module pointer table instead of the TOC:
//   lwz rP, d1(r2) ; ... ; lwz rB, d2(rP)   (rP is usually r30). Resolved two-level when possible.
struct DetectedTable {
    u32 table = 0;
    std::vector<u32> targets;
    bool bounded = false;  // entry count taken from the cmplwi
    u32 short_by = 0;      // bounded, but the table ended this many entries early (index remapped first)
};

static std::string g_jt_fail;  // why the last detect_jump_table gave up (verbose diagnostics)
#define JT_FAIL(...) do { g_jt_fail = std::format(__VA_ARGS__); return std::nullopt; } while (0)

static std::optional<DetectedTable> detect_jump_table(const Program& p, u32 bctr) {
    constexpr int kWindow = 24;   // instructions searched back for the idiom (R2 interleaves other work)
    constexpr int kCmpWindow = 24; // ... and for the bound compare
    // mtctr rT, usually right before the bctr; the scheduler may slip a few instructions in between
    u32 mtctr = bctr - 4, i = p.insn(mtctr);
    for (int n = 0; n < 4 && (i & 0xFC1FFFFF) != 0x7C0903A6; n++) { mtctr -= 4; i = p.insn(mtctr); }
    if ((i & 0xFC1FFFFF) != 0x7C0903A6) JT_FAIL("no mtctr before the bctr");
    u32 rT = (i >> 21) & 31;

    // Second R2 form: the entry is addressed instead of indexed, and the table is reloaded:
    //   lwz rB, d(r2) ; add rP, rI, rB ; lwz rO, 0(rP) ; lwz rB, d(r2) ; extsh rO, rO ; add rT, rO, rB
    enum { WantAdd, WantLoad, WantPtrAdd, WantBase, WantBase2, Done } st = WantAdd;
    u32 rX = 0, rY = 0, rOff = 0, rBase = 0, rIdx = 0, rSrc = 32, baseReg = 32, rPtr = 32, cand0 = 32, cand1 = 32;
    s32 baseDisp = 0;
    bool ext16 = false;  // offsets pass through extsh: 16-bit table entries
    u32 scaleInsn = 0;   // the rlwinm / rld* that scales the index (0: none seen)
    u32 a = mtctr - 4;
    for (int n = 0; n < kWindow && st != Done && p.in_code(a); n++, a -= 4) {
        i = p.insn(a);
        u32 op = i >> 26, d = (i >> 21) & 31, ra = (i >> 16) & 31, rb = (i >> 11) & 31;
        u32 xo = (i >> 1) & 0x3FF;
        const bool is_add = (i & 0xFC0007FE) == 0x7C000214;
        if (st == WantAdd && is_add && d == rT) {
            rX = ra; rY = rb; st = WantLoad;
        } else if (st == WantLoad && op == 31 && (xo == 922 || xo == 986) && (ra == rX || ra == rY)) {
            // extsh / extsw rA, rS (X-form: RS in the "d" field) between the load and the add:
            // the add's operand is the extended value, the load wrote rS.
            if (xo == 922) ext16 = true;
            if (d != ra) (ra == rX ? rX : rY) = d;
        } else if (st == WantLoad && ((i & 0xFC0007FE) == 0x7C00002E || (i & 0xFC0007FE) == 0x7C0002AA) &&
                   (d == rX || d == rY)) {
            rOff = d; rBase = (d == rX) ? rY : rX;
            if (ra == rBase) rIdx = rb;
            else if (rb == rBase) rIdx = ra;
            else JT_FAIL("indexed load at {:08X} does not use the add's other operand", a);
            st = WantBase;
        } else if (st == WantLoad && op == 32 && ra == 2 && (d == rX || d == rY)) {
            baseReg = 2; baseDisp = s16(i & 0xFFFF);  // table reloaded from the TOC (second form)
        } else if (st == WantLoad && op == 32 && (i & 0xFFFF) == 0 && (d == rX || d == rY) && ra != d) {
            rOff = d; rPtr = ra; st = WantPtrAdd;      // lwz rO, 0(rP): entry address in rP
        } else if (st == WantPtrAdd && is_add && d == rPtr) {
            cand0 = ra; cand1 = rb; st = WantBase2;
        } else if (st == WantBase2) {
            if (op == 32 && ra == 2 && (d == cand0 || d == cand1)) {
                baseReg = 2; baseDisp = s16(i & 0xFFFF); rIdx = (d == cand0) ? cand1 : cand0; st = Done;
            } else if ((op == 30 || op == 21) && (ra == cand0 || ra == cand1)) {
                rIdx = ra; rSrc = d; scaleInsn = i;  // index scaling: the other candidate is the base
                if (baseReg == 2) { st = Done; }
            }
        } else if (st == WantBase) {
            // Base reloaded from a stack slot (lwz / ld rB, d(r1); Heavenly Sword): address unknown
            // here, the table is the one after the bctr (checked against the bound below).
            if ((op == 32 || (op == 58 && (i & 3) == 0)) && d == rBase && ra == 1) { baseReg = 32; st = Done; }
            else if (op == 32 && d == rBase) { baseReg = ra; baseDisp = s16(i & 0xFFFF); st = Done; }
            else if ((op == 30 || op == 21) && ra == rIdx) { rSrc = d; scaleInsn = i; }  // index scaling
        }
    }
    // Killzone 2 (2026-11-10, 8 switches in 0x0092..0x0093): the table base was loaded long before the
    // window (a loop-invariant register, r17 there) and never reloaded. Like the stack-slot case, the
    // table is the one after the bctr; accepted only with a cmplwi bound (checked below: every promised
    // entry must land in code).
    const bool base_hoisted = st == WantBase;
    if (base_hoisted) { baseReg = 32; st = Done; }
    if (st != Done) JT_FAIL("idiom incomplete (state {}) within {} instructions", int(st), kWindow);
    (void)rOff;

    // Bound: cmplwi on the unscaled index within the straight-line code before.
    u32 count = 0;
    u32 cmpReg = rSrc < 32 ? rSrc : rIdx;
    // (hoisted base: the idiom search ran the whole window without finding the base load and may have
    // passed the compare already; search for the bound from the mtctr instead)
    if (base_hoisted) a = mtctr - 4;
    const int cmp_window = base_hoisted ? 2 * kCmpWindow : kCmpWindow;  // (0x00939F14: compare 29 instructions up)
    for (int n = 0; n < cmp_window && p.in_code(a); n++, a -= 4) {
        i = p.insn(a);
        if (i == 0x4E800020 || (i >> 26) == 18) break;  // blr / b: start of this block
        if ((i >> 26) == 10 && !((i >> 21) & 1) && ((i >> 16) & 31) == cmpReg) { count = (i & 0xFFFF) + 1; break; }
        // Dead Space Extraction (2026-11-11, bctr 0x003FC77C): the compare tests a zero-extended copy of the
        // index, the table is indexed through the index itself:
        //   clrlwi r0,r9,24 ; cmplwi cr7,r0,15 ; bgt ; rlwinm r9,r9,2,22,29 ; lwzx r0,r9,r29
        // The bound holds when the clrlwi (rlwinm rC,cmpReg,0,MBc,31, no write to cmpReg between it and the
        // compare) keeps at least the bits the scaling rlwinm (SH, MB, ME = 31 - SH) keeps of the index: the
        // scaling uses source bits MB + SH .. 31, the compare sees bits MBc .. 31, so MBc <= MB + SH.
        if ((i >> 26) == 10 && !((i >> 21) & 1) && (scaleInsn >> 26) == 21) {
            const u32 rC = (i >> 16) & 31;
            const u32 sh = (scaleInsn >> 11) & 31, mb = (scaleInsn >> 6) & 31, me = (scaleInsn >> 1) & 31;
            for (u32 q = a - 4, k = 0; k < 4 && p.in_code(q); k++, q -= 4) {
                const u32 j = p.insn(q);
                const u32 jd = (j >> 21) & 31, ja = (j >> 16) & 31;
                if ((j >> 26) == 21 && ja == rC && jd == cmpReg && ((j >> 11) & 31) == 0 && ((j >> 1) & 31) == 31 &&
                    !(j & 1) && me == 31 - sh && mb + sh <= 31 && ((j >> 6) & 31) <= mb + sh) {
                    count = (i & 0xFFFF) + 1;
                    break;
                }
                if (ja == rC || jd == cmpReg || j == 0x4E800020 || (j >> 26) == 18) break;  // rC / index written, or block start
            }
            if (count) break;
        }
        if ((i >> 26) == 21 || (i >> 26) == 30) {      // scaling may precede the base load
            if (((i >> 16) & 31) == rIdx && rSrc == 32) { rSrc = (i >> 21) & 31; cmpReg = rSrc; scaleInsn = i; }
        }
    }

    if (base_hoisted && !count) JT_FAIL("table base set before the window and no cmplwi bound");
    DetectedTable t;
    t.table = bctr + 4;
    const u32 toc = p.toc_at(bctr);  // (the TOC of the code around the bctr: several in early-SDK binaries)
    if (baseReg == 2 && toc) {
        if (auto v = p.img.r32(u32(s64(toc) + baseDisp))) t.table = *v;
    } else if (baseReg < 32 && toc) {
        // Base loaded from a pointer table: lwz baseReg, d1(r2) earlier in the block, then
        // lwz rB, d2(baseReg). Keep the default (table after the bctr) unless both loads resolve
        // to an address inside the code.
        for (u32 q = bctr - 8, n = 0; n < 64 && p.in_code(q); n++, q -= 4) {
            u32 j = p.insn(q);
            if (j == 0x4E800020 || (j >> 26) == 18) break;
            if ((j >> 26) == 32 && ((j >> 21) & 31) == baseReg && ((j >> 16) & 31) == 2) {
                if (auto ptr = p.img.r32(u32(s64(toc) + s16(j & 0xFFFF))))
                    if (auto v = p.img.r32(u32(s64(*ptr) + baseDisp)))
                        if (!(*v & 3) && p.in_code(*v)) t.table = *v;
                break;
            }
        }
    }
    t.bounded = count != 0;

    // Without a bound the table ends where the nearest following case begins.
    u32 lowest_after = UINT32_MAX;
    const u32 max_entries = count ? count : 4096;
    for (u32 k = 0; k < max_entries; k++) {
        u32 e = t.table + 4 * k;
        if (!count && e >= lowest_after) break;
        auto w = p.img.r32(e);
        if (!w) JT_FAIL("table {:08X} entry {} outside the image", t.table, k);
        // extsh form: the add sees the sign-extended low half; the word must hold nothing else
        if (ext16 && s32(*w) != s32(s16(*w & 0xFFFF))) {
            if (count) JT_FAIL("table {:08X} entry {} = {:08X} is not a 16-bit offset ({} promised)", t.table, k, *w, count);
            break;
        }
        u32 target = t.table + u32(s32(*w));
        bool ok = !(target & 3) && p.in_code(target) && !(target >= t.table && target <= e);
        if (!ok) {
            // Heavenly Sword: some switches remap the index through a byte table first, so the cmplwi
            // bound covers more cases than the jump table holds; the table then ends where code
            // starts. Accept the shorter table when the word is an instruction rather than an
            // offset (an out-of-range index still reaches the dispatcher and fails loudly there).
            const bool looks_like_code = std::abs(s32(*w)) > 0x01000000 && plausible_code(*w);
            if (count && k >= 2 && looks_like_code) { t.short_by = count - k; break; }
            if (count) JT_FAIL("table {:08X} entry {} -> {:08X} is not code ({} promised)", t.table, k, target, count);
            break;
        }
        t.targets.push_back(target);
        if (target > e) lowest_after = std::min(lowest_after, target);
    }
    if (t.targets.empty()) JT_FAIL("table {:08X} has no valid entry", t.table);
    return t;
}

// Computed jump into the code right after the bctr (Duff's-device style
// memset/memcpy tails): ctr = (lis/addi constant) + small offset. Every
// instruction from the constant up to the sled's terminating branch is a target.
static std::optional<std::vector<u32>> detect_computed_jump(const Program& p, u32 bctr) {
    constexpr int kWindow = 24;
    constexpr u32 kMaxSled = 0x400;
    u32 i = p.insn(bctr - 4);
    u32 a = bctr - 4;
    // mtctr may be separated from the bctr by the sled setup.
    for (int n = 0; n < kWindow && (i & 0xFC1FFFFF) != 0x7C0903A6; n++) { a -= 4; i = p.insn(a); }
    if ((i & 0xFC1FFFFF) != 0x7C0903A6) return std::nullopt;
    u32 rT = (i >> 21) & 31;
    u32 rA = 32, rB = 32;
    for (int n = 0; n < kWindow && rA == 32; n++) {
        a -= 4; i = p.insn(a);
        if ((i & 0xFC0007FE) == 0x7C000214 && ((i >> 21) & 31) == rT) { rA = (i >> 16) & 31; rB = (i >> 11) & 31; }
    }
    if (rA == 32) return std::nullopt;
    for (u32 r : {rA, rB}) {
        u32 hi = 0;
        bool have_hi = false;
        for (int n = 0; n < kWindow; n++) {
            u32 j = p.insn(a - 4 * n);
            u32 op = j >> 26, d = (j >> 21) & 31, ra = (j >> 16) & 31;
            if (d != r || (op != 14 && op != 15)) continue;
            if (op == 15 && ra == r) { hi += (j & 0xFFFF) << 16; have_hi = true; continue; }  // addis r, r, hi
            if (op == 14 && ra == 0) {                                                       // li r, lo
                u32 c = hi + u32(s32(s16(j & 0xFFFF)));
                if (!have_hi || c <= bctr || c - bctr > kMaxSled || !p.in_code(c)) break;
                std::vector<u32> targets;
                for (u32 t = c; t - c <= kMaxSled && p.in_code(t); t += 4) {
                    targets.push_back(t);
                    u32 k = p.insn(t);
                    if (k == 0x4E800020 || k == 0x4E800420 || (k >> 26) == 18) break;  // blr / bctr / b
                }
                return targets;
            }
            break;
        }
    }
    return std::nullopt;
}

// PRX import stub: li r12,0 ; oris r12,r12,hi ; lwz r12,lo(r12) ; ... ; mtctr r0 ; bctr
static bool is_import_stub(const Program& p, u32 bctr, const std::set<u32>& slots) {
    u32 i0 = p.insn(bctr - 28), i1 = p.insn(bctr - 24), i2 = p.insn(bctr - 20);
    if ((i0 & 0xFFFF0000) != 0x39800000 || (i1 & 0xFFFF0000) != 0x658C0000 || (i2 & 0xFFFF0000) != 0x818C0000) return false;
    u32 slot = ((i1 & 0xFFFF) << 16) + u32(s32(s16(i0 & 0xFFFF))) + u32(s32(s16(i2 & 0xFFFF)));
    return slots.count(slot) != 0;
}

void analyze(Program& p, bool verbose) {
    auto& img = p.img;
    p.code_ranges.clear();
    // Prefer executable sections: the PS3 linker places the ELF header and
    // read-only data in the same R+X segment as .text.
    constexpr u64 SHF_EXECINSTR = 4;
    for (auto& s : img.sections)
        if ((s.flags & SHF_EXECINSTR) && s.addr && s.size && img.executable(s.addr))
            p.code_ranges.push_back({u32(s.addr), u32(s.addr + s.size)});
    if (p.code_ranges.empty())
        for (auto& s : img.segments)
            if (s.type == elf::PT_LOAD && (s.flags & elf::PF_X) && s.filesz)
                p.code_ranges.push_back({u32(s.vaddr), u32(s.vaddr + s.filesz)});

    for (auto& [a, t] : p.cfg.jump_tables) p.jump_tables[a] = t;
    std::set<u32> jt_tried, import_slots;
    for (auto& im : img.imports) if (!im.is_variable) import_slots.insert(im.stub_slot);
    size_t jt_found = 0, jt_bounded = 0, jt_short = 0, jt_computed = 0, jt_stubs = 0;
    std::vector<std::pair<u32, u32>> jt_short_at;
    std::vector<std::pair<u32, std::string>> jt_failed;
    size_t gap_rejected = 0;  // gap seeds refused as data (an untranslatable word before their first terminator)

    std::set<u32> starts;
    auto add_seed = [&](u32 a) {
        if ((a & 3) || !p.in_code(a) || p.cfg.no_functions.count(a)) return false;
        if (p.insn(a) == 0) return false;  // (an illegal word, never executed: padding, see the walk below)
        return starts.insert(a).second;
    };

    add_seed(img.entry_func);
    for (auto& e : img.exports)
        if (auto f = img.r32(e.addr)) add_seed(*f);
    for (u32 a : p.cfg.extra_functions) add_seed(a);

    // Function descriptors (OPDs): {func, toc}. Besides the entry's TOC, accept any TOC value that
    // many descriptors share and that lies in a data segment (several TOCs in early-SDK binaries);
    // a lone word pair that merely looks like a descriptor does not make a TOC. A secondary TOC must lie
    // in the file-backed part of a data segment (a TOC holds initialised constants) and be shared by at
    // least kMinTocUses *different* functions: Dead Space Extraction (2026-11-11) has data tables of
    // {0x000n1C6C, 0x0080000C}-like pairs (values in .bss, or 214 pairs naming one function) that
    // otherwise seeded false function starts every 0x8000 bytes inside real code.
    size_t opd_count = 0;
    p.func_toc.clear();
    if (img.toc) {
        std::vector<std::pair<u32, u32>> cands;  // (func, toc)
        std::map<u32, u32> toc_uses;
        std::map<u32, std::set<u32>> toc_funcs;
        auto in_data = [&](u32 a) {
            for (auto& s : img.segments)
                if (s.type == elf::PT_LOAD && !(s.flags & elf::PF_X) && a >= s.vaddr && a < s.vaddr + s.filesz) return true;
            return false;
        };
        for (auto& s : img.segments) {
            if (s.type != elf::PT_LOAD || (s.flags & elf::PF_X)) continue;
            for (u64 o = 0; o + 16 <= s.filesz; o += 4) {
                const u8* q = img.file.data() + s.offset + o;
                u32 fn, toc;
                if (img.opd64) {
                    if (read_be32(q) != 0 || read_be32(q + 8) != 0) continue;
                    fn = read_be32(q + 4); toc = read_be32(q + 12);
                } else {
                    fn = read_be32(q); toc = read_be32(q + 4);
                }
                if ((fn & 3) || !p.in_code(fn) || !plausible_code(p.insn(fn))) continue;
                if (toc != img.toc && ((toc & 3) || !in_data(toc))) continue;
                cands.emplace_back(fn, toc);
                toc_uses[toc]++;
                toc_funcs[toc].insert(fn);
            }
        }
        constexpr u32 kMinTocUses = 16;
        for (auto [fn, toc] : cands) {
            if (toc != img.toc && toc_funcs[toc].size() < kMinTocUses) continue;
            p.func_toc.emplace(fn, toc);
            if (add_seed(fn)) opd_count++;
        }
        if (verbose) {
            for (auto [toc, n] : toc_uses)
                if (toc == img.toc || toc_funcs[toc].size() >= kMinTocUses)
                    std::printf("[analyze] toc %08X: %u descriptors, %zu functions%s\n", toc, n, toc_funcs[toc].size(),
                                toc == img.toc ? " (entry)" : "");
        }
    }
    if (verbose) std::printf("[analyze] seeds: entry=%08X toc=%08X opd=%zu total=%zu\n", img.entry_func, img.toc, opd_count, starts.size());

    auto range_end = [&](u32 a) -> u32 {
        for (auto& r : p.code_ranges) if (a >= r.first && a < r.second) return r.second;
        return a;
    };

    for (int pass = 0;; pass++) {
        size_t before = starts.size();
        p.funcs.clear();
        std::vector<u32> sorted(starts.begin(), starts.end());
        for (size_t k = 0; k < sorted.size(); k++) {
            u32 start = sorted[k];
            u32 limit = range_end(start);
            if (k + 1 < sorted.size() && sorted[k + 1] < limit) limit = sorted[k + 1];

            Function f;
            f.start = start;
            std::set<u32> visited;
            std::deque<u32> work{start};
            u32 maxa = start;
            while (!work.empty()) {
                u32 a = work.front(); work.pop_front();
                if (a < start || a >= limit || visited.count(a) || p.data_end(a)) continue;
                // 0x00000000 is an illegal instruction on the PPU: the padding after a call that never
                // returns (Killzone 2: `bl; nop; .long 0` at 0x00072054) or the start of a constant pool.
                // It ends the walk; the function body stops before it (2026-11-10, six such words).
                if (p.insn(a) == 0) continue;
                visited.insert(a);
                if (a > maxa) maxa = a;
                u32 i = p.insn(a);
                BranchInfo b = branch_info(p, a, i);
                auto local = [&](u32 t) { return t >= start && t < limit; };
                switch (b.flow) {
                case Flow::Normal: work.push_back(a + 4); break;
                case Flow::End: break;
                case Flow::Call: case Flow::CondCall:
                    if (b.target != a + 4) add_seed(b.target);
                    work.push_back(a + 4);
                    break;
                case Flow::Branch:
                    if (local(b.target)) { f.labels.insert(b.target); work.push_back(b.target); }
                    else add_seed(b.target);
                    break;
                case Flow::CondBranch:
                    if (local(b.target)) { f.labels.insert(b.target); work.push_back(b.target); }
                    else add_seed(b.target);
                    work.push_back(a + 4);
                    break;
                case Flow::Return: break;
                case Flow::CondReturn: work.push_back(a + 4); break;
                case Flow::IndCall: work.push_back(a + 4); break;
                case Flow::IndJump: case Flow::CondIndJump: {
                    auto jt = p.jump_tables.find(a);
                    if (jt == p.jump_tables.end() && b.flow == Flow::IndJump && jt_tried.insert(a).second) {
                        if (auto t = detect_jump_table(p, a)) {
                            jt_found++;
                            if (t->bounded) jt_bounded++;
                            if (t->short_by) { jt_short++; jt_short_at.emplace_back(a, t->short_by); }
                            if (p.in_code(t->table)) p.data_in_code[t->table] = t->table + 4 * u32(t->targets.size());
                            jt = p.jump_tables.emplace(a, std::move(t->targets)).first;
                        } else if (auto c = detect_computed_jump(p, a)) {
                            jt_computed++;
                            jt = p.jump_tables.emplace(a, std::move(*c)).first;
                        } else if (is_import_stub(p, a, import_slots)) {
                            jt_stubs++;  // genuine indirect tail call through the import table
                        } else {
                            jt_failed.emplace_back(a, g_jt_fail);
                        }
                    }
                    if (jt != p.jump_tables.end()) {
                        for (u32 t : jt->second) {
                            if (local(t)) { f.labels.insert(t); work.push_back(t); }
                            else add_seed(t);
                        }
                    }
                    if (b.flow == Flow::CondIndJump) work.push_back(a + 4);
                    break;
                }
                }
            }
            f.end = maxa + 4;
            if (f.end == limit && limit < range_end(start)) {
                BranchInfo b = branch_info(p, maxa, p.insn(maxa));
                f.falls_through = !(b.flow == Flow::Branch || b.flow == Flow::Return || b.flow == Flow::IndJump || b.flow == Flow::End);
                if (f.falls_through) add_seed(limit);
            }
            p.funcs[start] = std::move(f);
        }

        if (starts.size() == before) {
            // Gap scan: code not covered by any function that looks like code.
            size_t added = 0;
            for (auto& r : p.code_ranges) {
                u32 a = r.first;
                auto it = p.funcs.lower_bound(a);
                while (a < r.second) {
                    auto f = p.funcs.upper_bound(a);
                    if (f != p.funcs.begin()) {
                        auto prev = std::prev(f);
                        if (a >= prev->second.start && a < prev->second.end) { a = prev->second.end; continue; }
                    }
                    if (u32 e = p.data_end(a)) { a = e; continue; }
                    u32 next = (f == p.funcs.end()) ? r.second : std::min(f->first, r.second);
                    // skip padding
                    while (a < next && !plausible_code(p.insn(a))) a += 4;
                    if (a >= next) continue;
                    // Killzone 2 (2026-11-10): a float constant such as 0x41EFC28F (bcla) followed by a zero
                    // word made a two-word "function" in data (5,679 unsupported words over ~4,600 such
                    // seeds). A gap seed must translate up to its first terminator (or the next function);
                    // otherwise it is data, and the scan goes on after its first word.
                    bool code_run = true;
                    for (u32 q = a; q < next && !p.data_end(q); q += 4) {
                        if (!insn_translatable(p, q)) { code_run = false; break; }
                        const Flow fl = branch_info(p, q, p.insn(q)).flow;
                        if (fl == Flow::Return || fl == Flow::Branch || fl == Flow::IndJump || fl == Flow::End) break;
                    }
                    if (!code_run) { gap_rejected++; a += 4; continue; }
                    if (add_seed(a)) added++;
                    a = next;
                }
                (void)it;
            }
            if (verbose) std::printf("[analyze] pass %d: %zu functions, gap seeds %zu\n", pass, starts.size(), added);
            if (!added) break;
        }
    }
    if (verbose) {
        std::printf("[analyze] bctr: %zu jump tables (%zu bounded by cmplwi, %zu shorter than the bound), %zu computed jumps, "
                    "%zu import stubs, %zu from config, %zu unresolved\n",
                    jt_found, jt_bounded, jt_short, jt_computed, jt_stubs, p.cfg.jump_tables.size(), jt_failed.size());
        for (auto& [a, n] : jt_short_at) std::printf("  short table at bctr %08X: %u entries fewer than the bound\n", a, n);
        for (auto& [a, why] : jt_failed) std::printf("  unresolved bctr at %08X: %s\n", a, why.c_str());
        std::printf("[analyze] gap seeds refused as data: %zu (counted over all passes)\n", gap_rejected);
    }
}

} // namespace recomp
