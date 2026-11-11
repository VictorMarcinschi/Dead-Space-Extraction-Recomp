// PPU instruction -> C++ translation.
#include "recomp.hpp"
#include <rfom/ppu.hpp>
#include <format>

namespace recomp {

namespace {

struct Ctx {
    const Program& p;
    const Function& f;
    std::string& out;
    size_t unsupported = 0;
    u32 addr = 0;
    u32 i = 0;

    template <class... A>
    void line(std::format_string<A...> fmt, A&&... a) {
        out += "    ";
        out += std::format(fmt, std::forward<A>(a)...);
        out += '\n';
    }
    // fields
    u32 op() const { return i >> 26; }
    u32 rd() const { return (i >> 21) & 31; }
    u32 rs() const { return (i >> 21) & 31; }
    u32 ra() const { return (i >> 16) & 31; }
    u32 rb() const { return (i >> 11) & 31; }
    u32 rc_() const { return (i >> 6) & 31; }
    bool rc() const { return i & 1; }
    bool oe() const { return (i >> 10) & 1; }
    s32 simm() const { return s16(i & 0xFFFF); }
    u32 uimm() const { return i & 0xFFFF; }
    s32 ds() const { return s16(i & 0xFFFC); }
    u32 xo10() const { return (i >> 1) & 0x3FF; }
    u32 xo9() const { return (i >> 1) & 0x1FF; }
    u32 crfd() const { return (i >> 23) & 7; }
    u32 crfs() const { return (i >> 18) & 7; }

    static std::string R(u32 n) { return std::format("ctx.r[{}]", n); }
    static std::string F(u32 n) { return std::format("ctx.f[{}]", n); }
    static std::string V(u32 n) { return std::format("ctx.v[{}]", n); }
    // (rA|0)
    std::string ra0() const { return ra() ? R(ra()) : std::string("0"); }
    std::string ea_d() const { return ra() ? std::format("{} + {}", R(ra()), simm()) : std::format("u64({})", s64(simm())); }
    std::string ea_ds() const { return ra() ? std::format("{} + {}", R(ra()), ds()) : std::format("u64({})", s64(ds())); }
    std::string ea_x() const { return ra() ? std::format("{} + {}", R(ra()), R(rb())) : R(rb()); }
    std::string ea_ud() const { return std::format("{} + {}", R(ra()), simm()); }
    std::string ea_uds() const { return std::format("{} + {}", R(ra()), ds()); }
    std::string ea_ux() const { return std::format("{} + {}", R(ra()), R(rb())); }

    void cr0(const std::string& reg) { line("cr_set_s(ctx.cr[0], s64({}), 0, ctx.xer_so);", reg); }
    void rc0(u32 reg) { if (rc()) cr0(R(reg)); }
    void unsupported_insn() {
        unsupported++;
        line("unimplemented_insn(ctx, base, 0x{:08X}, 0x{:08X});", addr, i);
    }

    bool is_func(u32 a) const { return p.funcs.count(a) != 0; }
    bool local(u32 a) const { return a >= f.start && a < f.end && f.labels.count(a); }

    // Branch emission ------------------------------------------------------
    std::string cond_expr(u32 bo, u32 bi) {
        std::string c;
        if (!(bo & 4)) {
            line("ctx.ctr--;");
            c = (bo & 2) ? "ctx.ctr == 0" : "ctx.ctr != 0";
        }
        if (!(bo & 16)) {
            static const char* bits[4] = {"lt", "gt", "eq", "so"};
            std::string b = std::format("ctx.cr[{}].{}", bi >> 2, bits[bi & 3]);
            std::string t = (bo & 8) ? b : "!" + b;
            c = c.empty() ? t : std::format("({}) && {}", c, t);
        }
        return c;
    }
    void jump(u32 target) {
        if (local(target)) line("goto loc_{:08X};", target);
        else if (is_func(target)) line("{{ {}(ctx, base); return; }}", p.fname(target));
        else line("{{ call_indirect(ctx, base, 0x{:08X}); return; }}", target);
    }
    void call(u32 target) {
        line("ctx.lr = 0x{:08X};", addr + 4);
        if (target == addr + 4) return;  // bcl 20,31,$+4: PC materialisation
        if (is_func(target)) line("{}(ctx, base);", p.fname(target));
        else line("call_indirect(ctx, base, 0x{:08X});", target);
    }
    void indirect_jump_ctr() {
        auto jt = p.jump_tables.find(addr);
        if (jt != p.jump_tables.end()) {
            line("switch (u32(ctx.ctr)) {{");
            std::set<u32> seen;  // tables repeat targets (default case)
            for (u32 t : jt->second) {
                if (local(t) && seen.insert(t).second) line("case 0x{:08X}: goto loc_{:08X};", t, t);
            }
            line("default: break;");
            line("}}");
        }
        line("{{ call_indirect(ctx, base, ctx.ctr); return; }}");
    }

    void emit_b() {
        s32 li = s32(i & 0x03FFFFFC);
        if (li & 0x02000000) li |= ~0x03FFFFFF;
        u32 target = p.resolve_target(((i >> 1) & 1) ? u32(li) : addr + u32(li));
        if (i & 1) call(target);
        else jump(target);
    }
    void emit_bc() {
        u32 bo = rd(), bi = ra();
        s32 bd = s16(i & 0xFFFC);
        u32 target = ((i >> 1) & 1) ? u32(bd) : addr + u32(bd);
        std::string c = cond_expr(bo, bi);
        if (c.empty()) { if (i & 1) call(target); else jump(target); return; }
        line("if ({}) {{", c);
        if (i & 1) call(target); else jump(target);
        line("}}");
    }
    void emit_bclr() {
        u32 bo = rd(), bi = ra();
        std::string c = cond_expr(bo, bi);
        if (i & 1) {
            if (!c.empty()) line("if ({}) {{", c);
            line("{{ u64 t = ctx.lr; ctx.lr = 0x{:08X}; call_indirect(ctx, base, t); }}", addr + 4);
            if (!c.empty()) line("}}");
            return;
        }
        if (c.empty()) line("return;");
        else line("if ({}) return;", c);
    }
    void emit_bcctr() {
        u32 bo = rd(), bi = ra();
        std::string c = cond_expr(bo, bi);
        if (!c.empty()) line("if ({}) {{", c);
        if (i & 1) { line("ctx.lr = 0x{:08X};", addr + 4); line("call_indirect(ctx, base, ctx.ctr);"); }
        else indirect_jump_ctr();
        if (!c.empty()) line("}}");
    }

    // ----------------------------------------------------------------------
    void emit() {
        switch (op()) {
        case 2: line("if (trap_cond({}, s64({}), {})) trap(ctx, base, 0x{:08X});", rd(), R(ra()), simm(), addr); return;
        case 3: line("if (trap_cond({}, s64(s32({})), {})) trap(ctx, base, 0x{:08X});", rd(), R(ra()), simm(), addr); return;
        case 4: emit_vmx(); return;
        case 7: line("{} = u64(s64({}) * {});", R(rd()), R(ra()), simm()); return;
        case 8: line("{{ u64 a = {}; {} = u64(s64({})) - a; ctx.xer_ca = a <= u64(s64({})); }}", R(ra()), R(rd()), simm(), simm()); return;
        case 10: {
            if ((i >> 21) & 1) line("cr_set_u(ctx.cr[{}], {}, {}u, ctx.xer_so);", crfd(), R(ra()), uimm());
            else line("cr_set_u(ctx.cr[{}], u32({}), {}u, ctx.xer_so);", crfd(), R(ra()), uimm());
            return;
        }
        case 11: {
            if ((i >> 21) & 1) line("cr_set_s(ctx.cr[{}], s64({}), {}, ctx.xer_so);", crfd(), R(ra()), simm());
            else line("cr_set_s(ctx.cr[{}], s32({}), {}, ctx.xer_so);", crfd(), R(ra()), simm());
            return;
        }
        case 12: line("{} = add_ca({}, u64(s64({})), ctx.xer_ca);", R(rd()), R(ra()), simm()); return;
        case 13: line("{} = add_ca({}, u64(s64({})), ctx.xer_ca);", R(rd()), R(ra()), simm()); cr0(R(rd())); return;
        case 14: line("{} = {};", R(rd()), ra() ? std::format("{} + {}", R(ra()), simm()) : std::format("u64({})", s64(simm()))); return;
        case 15: line("{} = {};", R(rd()), ra() ? std::format("{} + u64({})", R(ra()), s64(simm()) << 16) : std::format("u64({})", s64(simm()) << 16)); return;
        case 16: emit_bc(); return;
        case 17: line("ctx.cia = 0x{:08X};", addr); line("syscall(ctx, base);"); return;
        case 18: emit_b(); return;
        case 19: emit_op19(); return;
        case 20: { // rlwimi
            u32 sh = rb(), mb = rc_(), me = (i >> 1) & 31;
            u64 m = mask64(mb + 32, me + 32);
            line("{} = (rotl32d({}, {}) & 0x{:X}ull) | ({} & 0x{:X}ull);", R(ra()), R(rs()), sh, m, R(ra()), ~m);
            rc0(ra()); return;
        }
        case 21: { // rlwinm
            u32 sh = rb(), mb = rc_(), me = (i >> 1) & 31;
            u64 m = mask64(mb + 32, me + 32);
            if (sh == 0) line("{} = {} & 0x{:X}ull;", R(ra()), R(rs()), m);
            else line("{} = rotl32d({}, {}) & 0x{:X}ull;", R(ra()), R(rs()), sh, m);
            rc0(ra()); return;
        }
        case 23: { // rlwnm
            u32 mb = rc_(), me = (i >> 1) & 31;
            u64 m = mask64(mb + 32, me + 32);
            line("{} = rotl32d({}, u32({}) & 31) & 0x{:X}ull;", R(ra()), R(rs()), R(rb()), m);
            rc0(ra()); return;
        }
        case 24: line("{} = {} | 0x{:X}ull;", R(ra()), R(rs()), uimm()); return;
        case 25: line("{} = {} | 0x{:X}ull;", R(ra()), R(rs()), u64(uimm()) << 16); return;
        case 26: line("{} = {} ^ 0x{:X}ull;", R(ra()), R(rs()), uimm()); return;
        case 27: line("{} = {} ^ 0x{:X}ull;", R(ra()), R(rs()), u64(uimm()) << 16); return;
        case 28: line("{} = {} & 0x{:X}ull;", R(ra()), R(rs()), uimm()); cr0(R(ra())); return;
        case 29: line("{} = {} & 0x{:X}ull;", R(ra()), R(rs()), u64(uimm()) << 16); cr0(R(ra())); return;
        case 30: emit_op30(); return;
        case 31: emit_op31(); return;
        case 32: line("{} = ld32(base, {});", R(rd()), ea_d()); return;
        case 33: line("{{ u64 ea = {}; {} = ld32(base, ea); {} = ea; }}", ea_ud(), R(rd()), R(ra())); return;
        case 34: line("{} = ld8(base, {});", R(rd()), ea_d()); return;
        case 35: line("{{ u64 ea = {}; {} = ld8(base, ea); {} = ea; }}", ea_ud(), R(rd()), R(ra())); return;
        case 36: line("st32(base, {}, u32({}));", ea_d(), R(rs())); return;
        case 37: line("{{ u64 ea = {}; st32(base, ea, u32({})); {} = ea; }}", ea_ud(), R(rs()), R(ra())); return;
        case 38: line("st8(base, {}, u8({}));", ea_d(), R(rs())); return;
        case 39: line("{{ u64 ea = {}; st8(base, ea, u8({})); {} = ea; }}", ea_ud(), R(rs()), R(ra())); return;
        case 40: line("{} = ld16(base, {});", R(rd()), ea_d()); return;
        case 41: line("{{ u64 ea = {}; {} = ld16(base, ea); {} = ea; }}", ea_ud(), R(rd()), R(ra())); return;
        case 42: line("{} = u64(s64(s16(ld16(base, {}))));", R(rd()), ea_d()); return;
        case 43: line("{{ u64 ea = {}; {} = u64(s64(s16(ld16(base, ea)))); {} = ea; }}", ea_ud(), R(rd()), R(ra())); return;
        case 44: line("st16(base, {}, u16({}));", ea_d(), R(rs())); return;
        case 45: line("{{ u64 ea = {}; st16(base, ea, u16({})); {} = ea; }}", ea_ud(), R(rs()), R(ra())); return;
        case 46: line("{{ u64 ea = {}; for (u32 k = {}; k < 32; k++, ea += 4) ctx.r[k] = ld32(base, ea); }}", ea_d(), rd()); return;
        case 47: line("{{ u64 ea = {}; for (u32 k = {}; k < 32; k++, ea += 4) st32(base, ea, u32(ctx.r[k])); }}", ea_d(), rs()); return;
        case 48: line("{} = ldfs(base, {});", F(rd()), ea_d()); return;
        case 49: line("{{ u64 ea = {}; {} = ldfs(base, ea); {} = ea; }}", ea_ud(), F(rd()), R(ra())); return;
        case 50: line("{} = ldfd(base, {});", F(rd()), ea_d()); return;
        case 51: line("{{ u64 ea = {}; {} = ldfd(base, ea); {} = ea; }}", ea_ud(), F(rd()), R(ra())); return;
        case 52: line("stfs(base, {}, {});", ea_d(), F(rs())); return;
        case 53: line("{{ u64 ea = {}; stfs(base, ea, {}); {} = ea; }}", ea_ud(), F(rs()), R(ra())); return;
        case 54: line("stfd(base, {}, {});", ea_d(), F(rs())); return;
        case 55: line("{{ u64 ea = {}; stfd(base, ea, {}); {} = ea; }}", ea_ud(), F(rs()), R(ra())); return;
        case 58:
            switch (i & 3) {
            case 0: line("{} = ld64(base, {});", R(rd()), ea_ds()); return;
            case 1: line("{{ u64 ea = {}; {} = ld64(base, ea); {} = ea; }}", ea_uds(), R(rd()), R(ra())); return;
            case 2: line("{} = u64(s64(s32(ld32(base, {}))));", R(rd()), ea_ds()); return;
            }
            break;
        case 59: emit_fp(true); return;
        case 62:
            switch (i & 3) {
            case 0: line("st64(base, {}, {});", ea_ds(), R(rs())); return;
            case 1: line("{{ u64 ea = {}; st64(base, ea, {}); {} = ea; }}", ea_uds(), R(rs()), R(ra())); return;
            }
            break;
        case 63: emit_fp(false); return;
        default: break;
        }
        unsupported_insn();
    }

    void emit_op19() {
        static const char* bits[4] = {"lt", "gt", "eq", "so"};
        auto crb = [&](u32 b) { return std::format("ctx.cr[{}].{}", b >> 2, bits[b & 3]); };
        u32 d = rd(), a = ra(), b = rb();
        switch (xo10()) {
        case 0: line("ctx.cr[{}] = ctx.cr[{}];", crfd(), crfs()); return;
        case 16: emit_bclr(); return;
        case 528: emit_bcctr(); return;
        case 150: line("std::atomic_signal_fence(std::memory_order_seq_cst);"); return; // isync: keep polled loads in order
        case 33: line("{} = !({} | {});", crb(d), crb(a), crb(b)); return;
        case 129: line("{} = {} & !{};", crb(d), crb(a), crb(b)); return;
        case 193: line("{} = {} ^ {};", crb(d), crb(a), crb(b)); return;
        case 225: line("{} = !({} & {});", crb(d), crb(a), crb(b)); return;
        case 257: line("{} = {} & {};", crb(d), crb(a), crb(b)); return;
        case 289: line("{} = !({} ^ {});", crb(d), crb(a), crb(b)); return;
        case 417: line("{} = {} | !{};", crb(d), crb(a), crb(b)); return;
        case 449: line("{} = {} | {};", crb(d), crb(a), crb(b)); return;
        }
        unsupported_insn();
    }

    void emit_op30() {
        u32 sh = rb() | (((i >> 1) & 1) << 5);
        u32 mbf = (i >> 5) & 0x3F;
        u32 mb = ((mbf & 1) << 5) | (mbf >> 1);
        std::string rot = sh ? std::format("rotl64({}, {})", R(rs()), sh) : R(rs());
        switch ((i >> 2) & 7) {
        case 0: line("{} = {} & 0x{:X}ull;", R(ra()), rot, mask64(mb, 63)); rc0(ra()); return;
        case 1: line("{} = {} & 0x{:X}ull;", R(ra()), rot, mask64(0, mb)); rc0(ra()); return;
        case 2: line("{} = {} & 0x{:X}ull;", R(ra()), rot, mask64(mb, 63 - sh)); rc0(ra()); return;
        case 3: {
            u64 m = mask64(mb, 63 - sh);
            line("{} = ({} & 0x{:X}ull) | ({} & 0x{:X}ull);", R(ra()), rot, m, R(ra()), ~m);
            rc0(ra()); return;
        }
        case 4:
            if (((i >> 1) & 15) == 8) { line("{} = rotl64({}, u32({}) & 63) & 0x{:X}ull;", R(ra()), R(rs()), R(rb()), mask64(mb, 63)); rc0(ra()); return; }
            if (((i >> 1) & 15) == 9) { line("{} = rotl64({}, u32({}) & 63) & 0x{:X}ull;", R(ra()), R(rs()), R(rb()), mask64(0, mb)); rc0(ra()); return; }
            break;
        }
        unsupported_insn();
    }

    void emit_xo_arith(u32 xo) {
        std::string d = R(rd()), a = R(ra()), b = R(rb());
        bool o = oe();
        switch (xo) {
        case 8: // subfc
            line("{{ u64 a = {}, b = {}; u64 r = ~a + b + 1; ctx.xer_ca = b >= a; {}", a, b, o ? "set_ov(ctx, add_ov(~a, b, r)); " : "");
            line("  {} = r; }}", d); break;
        case 10: // addc
            line("{{ u64 a = {}, b = {}; u64 r = add_ca(a, b, ctx.xer_ca); {}{} = r; }}", a, b, o ? "set_ov(ctx, add_ov(a, b, r)); " : "", d); break;
        case 136: // subfe
            line("{{ u64 a = {}, b = {}; u64 r = adde_ca(~a, b, ctx.xer_ca); {}{} = r; }}", a, b, o ? "set_ov(ctx, add_ov(~a, b, r)); " : "", d); break;
        case 138: // adde
            line("{{ u64 a = {}, b = {}; u64 r = adde_ca(a, b, ctx.xer_ca); {}{} = r; }}", a, b, o ? "set_ov(ctx, add_ov(a, b, r)); " : "", d); break;
        case 200: // subfze
            line("{{ u64 a = {}; u64 r = adde_ca(~a, 0, ctx.xer_ca); {}{} = r; }}", a, o ? "set_ov(ctx, add_ov(~a, 0, r)); " : "", d); break;
        case 202: // addze
            line("{{ u64 a = {}; u64 r = adde_ca(a, 0, ctx.xer_ca); {}{} = r; }}", a, o ? "set_ov(ctx, add_ov(a, 0, r)); " : "", d); break;
        case 232: // subfme
            line("{{ u64 a = {}; u64 r = adde_ca(~a, ~0ull, ctx.xer_ca); {}{} = r; }}", a, o ? "set_ov(ctx, add_ov(~a, ~0ull, r)); " : "", d); break;
        case 234: // addme
            line("{{ u64 a = {}; u64 r = adde_ca(a, ~0ull, ctx.xer_ca); {}{} = r; }}", a, o ? "set_ov(ctx, add_ov(a, ~0ull, r)); " : "", d); break;
        case 40: // subf
            if (o) line("{{ u64 a = {}, b = {}; u64 r = b - a; set_ov(ctx, ((a ^ b) & (b ^ r)) >> 63); {} = r; }}", a, b, d);
            else line("{} = {} - {};", d, b, a);
            break;
        case 266: // add
            if (o) line("{{ u64 a = {}, b = {}; u64 r = a + b; set_ov(ctx, add_ov(a, b, r)); {} = r; }}", a, b, d);
            else line("{} = {} + {};", d, a, b);
            break;
        case 104: // neg
            if (o) line("{{ u64 a = {}; set_ov(ctx, a == 0x8000000000000000ull); {} = u64(0) - a; }}", a, d);
            else line("{} = u64(0) - {};", d, a);
            break;
        case 9: line("{} = mulhdu({}, {});", d, a, b); break;
        case 73: line("{} = u64(mulhd(s64({}), s64({})));", d, a, b); break;
        case 11: line("{} = (u64(u32({})) * u32({})) >> 32;", d, a, b); break;
        case 75: line("{} = u64((s64(s32({})) * s32({})) >> 32);", d, a, b); break;
        case 233:
            if (o) line("{{ s64 a = s64({}), b = s64({}); set_ov(ctx, mulhd(a, b) != ((a * b) >> 63)); {} = u64(a) * u64(b); }}", a, b, d);
            else line("{} = {} * {};", d, a, b);
            break;
        case 235:
            if (o) line("{{ s64 r = s64(s32({})) * s32({}); set_ov(ctx, r != s64(s32(r))); {} = u64(r); }}", a, b, d);
            else line("{} = u64(s64(s32({})) * s32({}));", d, a, b);
            break;
        case 457: if (o) line("set_ov(ctx, {} == 0);", b); line("{} = divdu({}, {});", d, a, b); break;
        case 459: if (o) line("set_ov(ctx, u32({}) == 0);", b); line("{} = divwu({}, {});", d, a, b); break;
        case 489: if (o) line("set_ov(ctx, {} == 0 || (s64({}) == INT64_MIN && s64({}) == -1));", b, a, b); line("{} = divd({}, {});", d, a, b); break;
        case 491: if (o) line("set_ov(ctx, u32({}) == 0 || (s32({}) == INT32_MIN && s32({}) == -1));", b, a, b); line("{} = divw({}, {});", d, a, b); break;
        }
        rc0(rd());
    }

    static bool is_xo_arith(u32 xo9) {
        switch (xo9) {
        case 8: case 9: case 10: case 11: case 40: case 73: case 75: case 104: case 136: case 138:
        case 200: case 202: case 232: case 233: case 234: case 235: case 266: case 457: case 459: case 489: case 491:
            return true;
        }
        return false;
    }

    void emit_op31() {
        u32 xo = xo10();
        if (((i >> 2) & 0x1FF) == 413) { // sradi
            u32 sh = rb() | (((i >> 1) & 1) << 5);
            line("{} = srad({}, {}, ctx.xer_ca);", R(ra()), R(rs()), sh);
            rc0(ra()); return;
        }
        if (is_xo_arith(xo9())) {
            emit_xo_arith(xo9());
            return;
        }
        std::string d = R(rd()), s = R(rs()), a = R(ra()), b = R(rb());
        switch (xo) {
        case 0: // cmp
            if ((i >> 21) & 1) line("cr_set_s(ctx.cr[{}], s64({}), s64({}), ctx.xer_so);", crfd(), a, b);
            else line("cr_set_s(ctx.cr[{}], s32({}), s32({}), ctx.xer_so);", crfd(), a, b);
            return;
        case 32: // cmpl
            if ((i >> 21) & 1) line("cr_set_u(ctx.cr[{}], {}, {}, ctx.xer_so);", crfd(), a, b);
            else line("cr_set_u(ctx.cr[{}], u32({}), u32({}), ctx.xer_so);", crfd(), a, b);
            return;
        case 4: line("if (trap_cond({}, s64(s32({})), s64(s32({})))) trap(ctx, base, 0x{:08X});", rd(), a, b, addr); return;
        case 68: line("if (trap_cond({}, s64({}), s64({}))) trap(ctx, base, 0x{:08X});", rd(), a, b, addr); return;
        case 19: line("{} = cr_pack(ctx);", d); return;                 // mfcr / mfocrf
        case 144: line("mtcrf(ctx, 0x{:X}, u32({}));", (i >> 12) & 0xFF, s); return; // mtcrf / mtocrf
        case 20: line("{} = lwarx(ctx, base, {});", d, ea_x()); return;
        case 84: line("{} = ldarx(ctx, base, {});", d, ea_x()); return;
        case 150: line("stwcx(ctx, base, {}, {});", ea_x(), s); return;
        case 214: line("stdcx(ctx, base, {}, {});", ea_x(), s); return;
        // loads
        case 21: line("{} = ld64(base, {});", d, ea_x()); return;
        case 53: line("{{ u64 ea = {}; {} = ld64(base, ea); {} = ea; }}", ea_ux(), d, a); return;
        case 23: line("{} = ld32(base, {});", d, ea_x()); return;
        case 55: line("{{ u64 ea = {}; {} = ld32(base, ea); {} = ea; }}", ea_ux(), d, a); return;
        case 87: line("{} = ld8(base, {});", d, ea_x()); return;
        case 119: line("{{ u64 ea = {}; {} = ld8(base, ea); {} = ea; }}", ea_ux(), d, a); return;
        case 279: line("{} = ld16(base, {});", d, ea_x()); return;
        case 311: line("{{ u64 ea = {}; {} = ld16(base, ea); {} = ea; }}", ea_ux(), d, a); return;
        case 343: line("{} = u64(s64(s16(ld16(base, {}))));", d, ea_x()); return;
        case 375: line("{{ u64 ea = {}; {} = u64(s64(s16(ld16(base, ea)))); {} = ea; }}", ea_ux(), d, a); return;
        case 341: line("{} = u64(s64(s32(ld32(base, {}))));", d, ea_x()); return;
        case 373: line("{{ u64 ea = {}; {} = u64(s64(s32(ld32(base, ea)))); {} = ea; }}", ea_ux(), d, a); return;
        case 532: line("{} = ld64r(base, {});", d, ea_x()); return;
        case 534: line("{} = ld32r(base, {});", d, ea_x()); return;
        case 790: line("{} = ld16r(base, {});", d, ea_x()); return;
        // stores
        case 149: line("st64(base, {}, {});", ea_x(), s); return;
        case 181: line("{{ u64 ea = {}; st64(base, ea, {}); {} = ea; }}", ea_ux(), s, a); return;
        case 151: line("st32(base, {}, u32({}));", ea_x(), s); return;
        case 183: line("{{ u64 ea = {}; st32(base, ea, u32({})); {} = ea; }}", ea_ux(), s, a); return;
        case 215: line("st8(base, {}, u8({}));", ea_x(), s); return;
        case 247: line("{{ u64 ea = {}; st8(base, ea, u8({})); {} = ea; }}", ea_ux(), s, a); return;
        case 407: line("st16(base, {}, u16({}));", ea_x(), s); return;
        case 439: line("{{ u64 ea = {}; st16(base, ea, u16({})); {} = ea; }}", ea_ux(), s, a); return;
        case 660: line("st64r(base, {}, {});", ea_x(), s); return;
        case 662: line("st32r(base, {}, u32({}));", ea_x(), s); return;
        case 918: line("st16r(base, {}, u16({}));", ea_x(), s); return;
        // string ops
        case 597: line("lswi(ctx, base, {}, {}, {});", rd(), ra0(), rb()); return;
        case 725: line("stswi(ctx, base, {}, {}, {});", rs(), ra0(), rb()); return;
        case 533: line("if (ctx.xer_bc) lswi(ctx, base, {}, {}, ctx.xer_bc);", rd(), ea_x()); return;
        case 661: line("if (ctx.xer_bc) stswi(ctx, base, {}, {}, ctx.xer_bc);", rs(), ea_x()); return;
        // fp indexed
        case 535: line("{} = ldfs(base, {});", F(rd()), ea_x()); return;
        case 567: line("{{ u64 ea = {}; {} = ldfs(base, ea); {} = ea; }}", ea_ux(), F(rd()), a); return;
        case 599: line("{} = ldfd(base, {});", F(rd()), ea_x()); return;
        case 631: line("{{ u64 ea = {}; {} = ldfd(base, ea); {} = ea; }}", ea_ux(), F(rd()), a); return;
        case 663: line("stfs(base, {}, {});", ea_x(), F(rs())); return;
        case 695: line("{{ u64 ea = {}; stfs(base, ea, {}); {} = ea; }}", ea_ux(), F(rs()), a); return;
        case 727: line("stfd(base, {}, {});", ea_x(), F(rs())); return;
        case 759: line("{{ u64 ea = {}; stfd(base, ea, {}); {} = ea; }}", ea_ux(), F(rs()), a); return;
        case 983: line("st32(base, {}, u32(bit_cast<u64>({})));", ea_x(), F(rs())); return;
        // vector loads/stores
        case 6: line("{} = vmx::lvsl({});", V(rd()), ea_x()); return;
        case 38: line("{} = vmx::lvsr({});", V(rd()), ea_x()); return;
        case 7: case 39: case 71: case 103: case 359: line("{} = vmx::lvx(base, {});", V(rd()), ea_x()); return;
        case 135: line("vmx::stvebx(base, {}, {});", ea_x(), V(rs())); return;
        case 167: line("vmx::stvehx(base, {}, {});", ea_x(), V(rs())); return;
        case 199: line("vmx::stvewx(base, {}, {});", ea_x(), V(rs())); return;
        case 231: case 487: line("vmx::stvx(base, {}, {});", ea_x(), V(rs())); return;
        case 519: case 775: line("{} = vmx::lvlx(base, {});", V(rd()), ea_x()); return;
        case 551: case 807: line("{} = vmx::lvrx(base, {});", V(rd()), ea_x()); return;
        case 647: case 903: line("vmx::stvlx(base, {}, {});", ea_x(), V(rs())); return;
        case 679: case 935: line("vmx::stvrx(base, {}, {});", ea_x(), V(rs())); return;
        // logical
        case 28: line("{} = {} & {};", a, s, b); rc0(ra()); return;
        case 60: line("{} = {} & ~{};", a, s, b); rc0(ra()); return;
        case 124: line("{} = ~({} | {});", a, s, b); rc0(ra()); return;
        case 284: line("{} = ~({} ^ {});", a, s, b); rc0(ra()); return;
        case 316: line("{} = {} ^ {};", a, s, b); rc0(ra()); return;
        case 412: line("{} = {} | ~{};", a, s, b); rc0(ra()); return;
        case 444: if (rs() != ra() || rs() != rb() || rc()) line("{} = {} | {};", a, s, b); rc0(ra()); return;
        case 476: line("{} = ~({} & {});", a, s, b); rc0(ra()); return;
        case 26: line("{} = cntlzw({});", a, s); rc0(ra()); return;
        case 58: line("{} = cntlzd({});", a, s); rc0(ra()); return;
        case 922: line("{} = u64(s64(s16({})));", a, s); rc0(ra()); return;
        case 954: line("{} = u64(s64(s8({})));", a, s); rc0(ra()); return;
        case 986: line("{} = u64(s64(s32({})));", a, s); rc0(ra()); return;
        // shifts
        case 24: line("{} = slw({}, {});", a, s, b); rc0(ra()); return;
        case 27: line("{} = sld({}, {});", a, s, b); rc0(ra()); return;
        case 536: line("{} = srw({}, {});", a, s, b); rc0(ra()); return;
        case 539: line("{} = srd({}, {});", a, s, b); rc0(ra()); return;
        case 792: line("{} = sraw({}, {}, ctx.xer_ca);", a, s, b); rc0(ra()); return;
        case 794: line("{} = srad({}, {}, ctx.xer_ca);", a, s, b); rc0(ra()); return;
        case 824: line("{} = sraw({}, {}, ctx.xer_ca);", a, s, rb()); rc0(ra()); return;
        // spr
        case 339: case 371: {
            u32 spr = ((i >> 16) & 31) | (((i >> 11) & 31) << 5);
            switch (spr) {
            case 1: line("{} = xer_pack(ctx);", d); return;
            case 8: line("{} = ctx.lr;", d); return;
            case 9: line("{} = ctx.ctr;", d); return;
            case 256: line("{} = ctx.vrsave;", d); return;
            case 268: line("{} = get_timebase();", d); return;
            case 269: line("{} = get_timebase() >> 32;", d); return;
            }
            break;
        }
        case 467: {
            u32 spr = ((i >> 16) & 31) | (((i >> 11) & 31) << 5);
            switch (spr) {
            case 1: line("xer_unpack(ctx, {});", s); return;
            case 8: line("ctx.lr = {};", s); return;
            case 9: line("ctx.ctr = {};", s); return;
            case 256: line("ctx.vrsave = u32({});", s); return;
            }
            break;
        }
        // cache / sync: no-ops on the host (dcbz is real work)
        case 54: case 86: case 246: case 278: case 470: case 982: case 342: case 374: case 822: return;
        case 598: line("std::atomic_thread_fence(std::memory_order_seq_cst);"); return;
        case 854: line("std::atomic_thread_fence(std::memory_order_seq_cst);"); return;
        case 1014: line("dcbz(base, {});", ea_x()); return;
        }
        unsupported_insn();
    }

    void emit_fp(bool single) {
        std::string d = F(rd()), a = F(ra()), b = F(rb()), c = F(rc_());
        auto res = [&](const std::string& e) {
            if (single) line("{} = to_single({});", d, e);
            else line("{} = {};", d, e);
            if (rc()) line("ctx.cr[1] = CRField{{0, 0, 0, 0}};");
        };
        u32 xo5 = (i >> 1) & 31;
        switch (xo5) {
        case 18: res(std::format("{} / {}", a, b)); return;
        case 20: res(std::format("{} - {}", a, b)); return;
        case 21: res(std::format("{} + {}", a, b)); return;
        case 22: res(std::format("std::sqrt({})", b)); return;
        case 23: if (!single) { res(std::format("fsel({}, {}, {})", a, b, c)); return; } break;
        case 24: res(std::format("fres({})", b)); return;
        case 25: res(std::format("{} * {}", a, c)); return;
        case 26: res(std::format("frsqrte({})", b)); return;
        case 28: res(std::format("std::fma({}, {}, -{})", a, c, b)); return;
        case 29: res(std::format("std::fma({}, {}, {})", a, c, b)); return;
        case 30: res(std::format("-std::fma({}, {}, -{})", a, c, b)); return;
        case 31: res(std::format("-std::fma({}, {}, {})", a, c, b)); return;
        }
        if (single) { unsupported_insn(); return; }
        switch (xo10()) {
        case 0: case 32: line("cr_set_f(ctx.cr[{}], {}, {});", crfd(), a, b); return;
        case 12: res(std::format("to_single({})", b)); return;
        case 14: res(std::format("fctiw({})", b)); return;
        case 15: res(std::format("fctiwz({})", b)); return;
        case 814: res(std::format("fctid({})", b)); return;
        case 815: res(std::format("fctidz({})", b)); return;
        case 846: res(std::format("fcfid({})", b)); return;
        case 40: res(std::format("fneg_({})", b)); return;
        case 72: res(b); return;
        case 136: res(std::format("fnabs_({})", b)); return;
        case 264: res(std::format("fabs_({})", b)); return;
        case 38: line("mtfsb(ctx, {}, true);", rd()); return;
        case 70: line("mtfsb(ctx, {}, false);", rd()); return;
        case 64: line("{{ u32 n = (ctx.fpscr >> {}) & 15; cr_unpack_field(ctx, {}, n << {}); }}", 28 - 4 * crfs(), crfd(), 28 - 4 * crfd()); return;
        case 134: line("mtfsfi(ctx, {}, {});", crfd(), (i >> 12) & 15); return;
        case 583: line("{} = bit_cast<f64>(u64(ctx.fpscr));", d); return;
        case 711: line("mtfsf(ctx, 0x{:X}, {});", (i >> 17) & 0xFF, b); return;
        }
        unsupported_insn();
    }

    void emit_vmx() {
        std::string d = V(rd()), a = V(ra()), b = V(rb()), c = V(rc_());
        u32 va = i & 0x3F;
        if (va >= 32) {
            switch (va) {
            case 32: line("{} = vmx::vmhaddshs({}, {}, {}, ctx.vscr_sat);", d, a, b, c); return;
            case 33: line("{} = vmx::vmhraddshs({}, {}, {}, ctx.vscr_sat);", d, a, b, c); return;
            case 34: line("{} = vmx::vmladduhm({}, {}, {});", d, a, b, c); return;
            case 36: line("{} = vmx::vmsumubm({}, {}, {});", d, a, b, c); return;
            case 37: line("{} = vmx::vmsummbm({}, {}, {});", d, a, b, c); return;
            case 38: line("{} = vmx::vmsumuhm({}, {}, {});", d, a, b, c); return;
            case 39: line("{} = vmx::vmsumuhs({}, {}, {}, ctx.vscr_sat);", d, a, b, c); return;
            case 40: line("{} = vmx::vmsumshm({}, {}, {});", d, a, b, c); return;
            case 41: line("{} = vmx::vmsumshs({}, {}, {}, ctx.vscr_sat);", d, a, b, c); return;
            case 42: line("{} = vmx::vsel({}, {}, {});", d, a, b, c); return;
            case 43: line("{} = vmx::vperm({}, {}, {});", d, a, b, c); return;
            case 44: line("{} = vmx::vsldoi({}, {}, {});", d, a, b, (i >> 6) & 15); return;
            case 46: line("{} = vmx::vmaddfp({}, {}, {});", d, a, c, b); return;
            case 47: line("{} = vmx::vnmsubfp({}, {}, {});", d, a, c, b); return;
            }
            unsupported_insn(); return;
        }
        // VC-form compares
        {
            u32 xo = i & 0x3FF;
            const char* n = nullptr;
            bool bounds = false;
            switch (xo) {
            case 6: n = "vcmpequb"; break; case 70: n = "vcmpequh"; break; case 134: n = "vcmpequw"; break;
            case 198: n = "vcmpeqfp"; break; case 454: n = "vcmpgefp"; break; case 710: n = "vcmpgtfp"; break;
            case 518: n = "vcmpgtub"; break; case 582: n = "vcmpgtuh"; break; case 646: n = "vcmpgtuw"; break;
            case 774: n = "vcmpgtsb"; break; case 838: n = "vcmpgtsh"; break; case 902: n = "vcmpgtsw"; break;
            case 966: n = "vcmpbfp"; bounds = true; break;
            }
            if (n) {
                line("{} = vmx::{}({}, {});", d, n, a, b);
                if ((i >> 10) & 1) line("vmx::{}(ctx, {});", bounds ? "cr6_update_bounds" : "cr6_update", d);
                return;
            }
        }
        u32 xo = i & 0x7FF;
        u32 uimm = ra();
        s32 simm = s32(ra() << 27) >> 27;
        const char* bin = nullptr;   // binary op (a, b)
        const char* sat = nullptr;   // binary op with saturation
        const char* un = nullptr;    // unary op (b)
        switch (xo) {
        case 0: bin = "vaddubm"; break; case 64: bin = "vadduhm"; break; case 128: bin = "vadduwm"; break;
        case 1024: bin = "vsububm"; break; case 1088: bin = "vsubuhm"; break; case 1152: bin = "vsubuwm"; break;
        case 384: bin = "vaddcuw"; break; case 1408: bin = "vsubcuw"; break;
        case 512: sat = "vaddubs"; break; case 576: sat = "vadduhs"; break; case 640: sat = "vadduws"; break;
        case 768: sat = "vaddsbs"; break; case 832: sat = "vaddshs"; break; case 896: sat = "vaddsws"; break;
        case 1536: sat = "vsububs"; break; case 1600: sat = "vsubuhs"; break; case 1664: sat = "vsubuws"; break;
        case 1792: sat = "vsubsbs"; break; case 1856: sat = "vsubshs"; break; case 1920: sat = "vsubsws"; break;
        case 2: bin = "vmaxub"; break; case 66: bin = "vmaxuh"; break; case 130: bin = "vmaxuw"; break;
        case 258: bin = "vmaxsb"; break; case 322: bin = "vmaxsh"; break; case 386: bin = "vmaxsw"; break;
        case 514: bin = "vminub"; break; case 578: bin = "vminuh"; break; case 642: bin = "vminuw"; break;
        case 770: bin = "vminsb"; break; case 834: bin = "vminsh"; break; case 898: bin = "vminsw"; break;
        case 1026: bin = "vavgub"; break; case 1090: bin = "vavguh"; break; case 1154: bin = "vavguw"; break;
        case 1282: bin = "vavgsb"; break; case 1346: bin = "vavgsh"; break; case 1410: bin = "vavgsw"; break;
        case 4: bin = "vrlb"; break; case 68: bin = "vrlh"; break; case 132: bin = "vrlw"; break;
        case 260: bin = "vslb"; break; case 324: bin = "vslh"; break; case 388: bin = "vslw"; break;
        case 516: bin = "vsrb"; break; case 580: bin = "vsrh"; break; case 644: bin = "vsrw"; break;
        case 772: bin = "vsrab"; break; case 836: bin = "vsrah"; break; case 900: bin = "vsraw"; break;
        case 452: bin = "vsl"; break; case 708: bin = "vsr"; break; case 1036: bin = "vslo"; break; case 1100: bin = "vsro"; break;
        case 1028: bin = "vand"; break; case 1092: bin = "vandc"; break; case 1156: bin = "vor"; break;
        case 1220: bin = "vxor"; break; case 1284: bin = "vnor"; break;
        case 12: bin = "vmrghb"; break; case 76: bin = "vmrghh"; break; case 140: bin = "vmrghw"; break;
        case 268: bin = "vmrglb"; break; case 332: bin = "vmrglh"; break; case 396: bin = "vmrglw"; break;
        case 8: bin = "vmuloub"; break; case 72: bin = "vmulouh"; break; case 264: bin = "vmulosb"; break; case 328: bin = "vmulosh"; break;
        case 520: bin = "vmuleub"; break; case 584: bin = "vmuleuh"; break; case 776: bin = "vmulesb"; break; case 840: bin = "vmulesh"; break;
        case 14: bin = "vpkuhum"; break; case 78: bin = "vpkuwum"; break; case 782: bin = "vpkpx"; break;
        case 142: sat = "vpkuhus"; break; case 206: sat = "vpkuwus"; break; case 270: sat = "vpkshus"; break;
        case 334: sat = "vpkswus"; break; case 398: sat = "vpkshss"; break; case 462: sat = "vpkswss"; break;
        case 1544: sat = "vsum4ubs"; break; case 1800: sat = "vsum4sbs"; break; case 1608: sat = "vsum4shs"; break;
        case 1672: sat = "vsum2sws"; break; case 1928: sat = "vsumsws"; break;
        case 10: bin = "vaddfp"; break; case 74: bin = "vsubfp"; break; case 1034: bin = "vmaxfp"; break; case 1098: bin = "vminfp"; break;
        case 266: un = "vrefp"; break; case 330: un = "vrsqrtefp"; break; case 394: un = "vexptefp"; break; case 458: un = "vlogefp"; break;
        case 522: un = "vrfin"; break; case 586: un = "vrfiz"; break; case 650: un = "vrfip"; break; case 714: un = "vrfim"; break;
        case 526: un = "vupkhsb"; break; case 590: un = "vupkhsh"; break; case 654: un = "vupklsb"; break; case 718: un = "vupklsh"; break;
        case 846: un = "vupkhpx"; break; case 974: un = "vupklpx"; break;
        case 524: line("{} = vmx::vspltb({}, {});", d, b, uimm); return;
        case 588: line("{} = vmx::vsplth({}, {});", d, b, uimm); return;
        case 652: line("{} = vmx::vspltw({}, {});", d, b, uimm); return;
        case 780: line("{} = vmx::vspltisb({});", d, simm); return;
        case 844: line("{} = vmx::vspltish({});", d, simm); return;
        case 908: line("{} = vmx::vspltisw({});", d, simm); return;
        case 778: line("{} = vmx::vcfux({}, {});", d, b, uimm); return;
        case 842: line("{} = vmx::vcfsx({}, {});", d, b, uimm); return;
        case 906: line("{} = vmx::vctuxs({}, {}, ctx.vscr_sat);", d, b, uimm); return;
        case 970: line("{} = vmx::vctsxs({}, {}, ctx.vscr_sat);", d, b, uimm); return;
        case 1540: line("{} = vmx::mfvscr(ctx);", d); return;
        case 1604: line("vmx::mtvscr(ctx, {});", b); return;
        }
        if (bin) { line("{} = vmx::{}({}, {});", d, bin, a, b); return; }
        if (sat) { line("{} = vmx::{}({}, {}, ctx.vscr_sat);", d, sat, a, b); return; }
        if (un) { line("{} = vmx::{}({});", d, un, b); return; }
        unsupported_insn();
    }
};

} // namespace

size_t emit_function(const Program& p, const Function& f, std::string& out) {
    Ctx c{p, f, out};
    out += std::format("PPU_FUNC({}) {{\n", p.fname(f.start));
    // config "setjmp_call" inside this function: the body runs in a loop around a try block, and a guest longjmp
    // to this frame (rfom::GuestLongjmp with the restored r1 = r1 at the setjmp call) resumes after the call.
    u32 setjmp_at = 0;
    for (u32 a : p.cfg.setjmp_calls)
        if (a >= f.start && a < f.end) setjmp_at = a;
    if (setjmp_at) {
        c.line("rfom::u64 rfom_setjmp_r1 = 0;  // r1 at the setjmp call {:08X}", setjmp_at);
        c.line("bool rfom_setjmp_resume = false;");
        out += "    for (;;) { try {\n";
        c.line("if (rfom_setjmp_resume) goto loc_{:08X};", setjmp_at + 4);
    }
    if (p.cfg.emit_trace) c.line("trace_enter(ctx, 0x{:08X});", f.start);
    for (u32 a = f.start; a < f.end; a += 4) {
        if (u32 e = p.data_end(a)) {
            out += std::format("    // {:08X}..{:08X}: jump table\n", a, e);
            a = e - 4;
            continue;
        }
        if (f.labels.count(a)) out += std::format("loc_{:08X}:\n", a);
        c.addr = a;
        c.i = p.insn(a);
        if (p.cfg.emit_cia) c.line("ctx.cia = 0x{:08X};", a);
        // config "hook <addr>": the runtime's handler for that address runs before the instruction
        if (p.cfg.hooks.count(a)) c.line("rfom::guest_hook(ctx, base, 0x{:08X});", a);
        out += std::format("    // {:08X}: {:08X}\n", a, c.i);
        c.emit();
        if (a == setjmp_at) c.line("rfom_setjmp_r1 = ctx.r[1];");
        // config "longjmp_call": the guest longjmp restored the registers and returned here; unwind to the setjmp frame
        if (p.cfg.longjmp_calls.count(a)) c.line("throw rfom::GuestLongjmp();");
    }
    if (f.falls_through) c.line("{}(ctx, base);", p.fname(f.end));
    if (setjmp_at) {
        c.line("return;");
        out += "    } catch (const rfom::GuestLongjmp&) {\n";
        c.line("if (!rfom_setjmp_r1 || ctx.r[1] != rfom_setjmp_r1) throw;");
        c.line("rfom_setjmp_resume = true;");
        out += "    } }\n";
    }
    out += "}\n\n";
    return c.unsupported;
}

bool insn_translatable(const Program& p, u32 addr) {
    Function f;
    f.start = addr;
    f.end = addr + 4;
    std::string scratch;
    Ctx c{p, f, scratch};
    c.addr = addr;
    c.i = p.insn(addr);
    c.emit();
    return c.unsupported == 0;
}

} // namespace recomp
