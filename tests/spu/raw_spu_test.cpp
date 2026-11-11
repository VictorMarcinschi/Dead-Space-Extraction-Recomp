// Raw SPU test: drives a raw SPU the way PPU game code does — through 32-bit
// loads/stores (ppu.hpp ld32/st32, i.e. the MMIO range check) to the problem-state
// registers — and checks proxy DMA, mailboxes, run control, status and stop codes.
//   rfom-rawspu-test <raw_spu.elf>
#include <rfom/lv2.hpp>
#include <rfom/spu.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

using namespace rfom;

namespace {

int g_failed = 0;
void check(bool ok, const char* what, u32 got = 0, u32 want = 0) {
    if (!ok) g_failed++;
    std::printf("%s %s", ok ? "ok  " : "FAIL", what);
    if (!ok) std::printf(" (got %08X, want %08X)", got, want);
    std::printf("\n");
}

u32 be32(const std::vector<u8>& f, size_t o) { return u32(f[o]) << 24 | u32(f[o + 1]) << 16 | u32(f[o + 2]) << 8 | f[o + 3]; }
u16 be16(const std::vector<u8>& f, size_t o) { return u16(f[o] << 8 | f[o + 1]); }

constexpr u32 kStage = 0x10000000;  // guest staging area for the program image
constexpr u32 kData = 0x10100000;   // test data

u32 reg(u32 id, u32 off) { return ld32(mem::base(), 0xE0040000u + (id << 20) + off); }
void set_reg(u32 id, u32 off, u32 v) { st32(mem::base(), 0xE0040000u + (id << 20) + off, v); }

// Proxy GET of [ea, ea+size) to LS lsa in 16 KB chunks, as the game's loader does.
void proxy_get(u32 id, u32 lsa, u32 ea, u32 size) {
    for (u32 done = 0; done < size;) {
        u32 n = std::min(size - done, 0x4000u);
        set_reg(id, 0x3004, lsa + done);
        set_reg(id, 0x3008, 0);
        set_reg(id, 0x300C, ea + done);
        set_reg(id, 0x3010, ((n + 15) & ~15u) << 16);  // tag 0
        set_reg(id, 0x3014, 0x40);                    // GET
        while (reg(id, 0x3014) & 3) {}                // command accepted
        done += n;
    }
    set_reg(id, 0x321C, 1);  // Prxy_QueryMask: tag 0
    while (!(reg(id, 0x322C) & 1)) {}
}

template <class F> bool wait_for(F cond, int ms = 2000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!cond()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <raw_spu.elf>\n", argv[0]); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<u8> f((std::istreambuf_iterator<char>(in)), {});
    if (f.size() < 52 || f[0] != 0x7F || f[4] != 1 || f[5] != 2) { std::fprintf(stderr, "not a 32-bit big-endian ELF\n"); return 2; }
    if (!mem::init()) { std::fprintf(stderr, "cannot reserve guest memory\n"); return 2; }
    mem::commit(kStage, 0x40000);
    mem::commit(kData, 0x1000);

    // Stage the PT_LOAD segments in main memory at kStage + vaddr.
    u32 entry = be32(f, 24), phoff = be32(f, 28), image_end = 0;
    u16 phentsize = be16(f, 42), phnum = be16(f, 44);
    for (u32 i = 0; i < phnum; i++) {
        size_t p = phoff + size_t(i) * phentsize;
        if (be32(f, p) != 1) continue;
        u32 off = be32(f, p + 4), va = be32(f, p + 8), fsz = be32(f, p + 16), msz = be32(f, p + 20);
        std::memcpy(mem::base() + kStage + va, f.data() + off, fsz);
        image_end = std::max(image_end, va + msz);
    }

    lv2::set_raw_spu_limit(1);
    u32 id = 99, id2 = 99;
    check(lv2::raw_spu_create(&id) == lv2::CELL_OK && id == 0, "sys_raw_spu_create gives raw SPU 0", id, 0);
    check(lv2::raw_spu_create(&id2) == lv2::CELL_EAGAIN, "a second raw SPU exceeds the limit");
    u32 ls = 0xE0000000u + (id << 20);
    check((reg(id, 0x4014) >> 8 & 0xFF) == 4, "SPU_MBox_Status: 4 free inbound slots", reg(id, 0x4014), 0x400);

    // Load the program with proxy DMA and verify the LS window (plain memory) sees it.
    proxy_get(id, 0, kStage, (image_end + 15) & ~15u);
    check(ld32(mem::base(), ls + entry) == read_be32(mem::base() + kStage + entry), "proxy GET loaded the image into LS",
          ld32(mem::base(), ls + entry), read_be32(mem::base() + kStage + entry));

    // Run command 1: DMA, sum, write back, reply, stop 0x2001.
    u32 sum = 0;
    for (u32 i = 0; i < 16; i++) { st32(mem::base(), kData + 4 * i, i * 3 + 1); sum += i * 3 + 1; }
    set_reg(id, 0x4034, entry);  // SPU_NPC
    set_reg(id, 0x401C, 1);      // SPU_RunCntl: run
    set_reg(id, 0x400C, 1);
    set_reg(id, 0x400C, kData);
    set_reg(id, 0x400C, 16);
    check(wait_for([&] { return (reg(id, 0x4014) & 0xFF) != 0; }), "the SPU replies through SPU_Out_MBox");
    u32 got = reg(id, 0x4004);
    check(got == sum, "the reply is the sum of the DMA'd words", got, sum);
    check(wait_for([&] { return !(reg(id, 0x4024) & 1); }), "the SPU stops by itself");
    u32 st = reg(id, 0x4024);
    check(st == (0x2001u << 16 | 0x2), "SPU_Status: stopped by stop 0x2001", st, 0x2001u << 16 | 0x2);
    check(reg(id, 0x401C) == 0, "SPU_RunCntl reads 0 after the stop", reg(id, 0x401C), 0);
    bool results = true;
    for (u32 i = 0; i < 16; i++) results &= ld32(mem::base(), kData + 256 + 4 * i) == (i * 3 + 1) * 2 + 1;
    check(results, "the SPU's PUT wrote the results to main memory");
    u32 npc = reg(id, 0x4034);
    check(npc > entry && npc < image_end, "SPU_NPC points past the stop instruction", npc, entry);

    // Run command 2 (spins forever) and stop it with SPU_RunCntl = 0.
    set_reg(id, 0x4034, entry);
    set_reg(id, 0x401C, 1);
    set_reg(id, 0x400C, 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    check(reg(id, 0x4024) & 1, "SPU_Status: running while it spins", reg(id, 0x4024), 1);
    set_reg(id, 0x401C, 0);
    check(reg(id, 0x4024) == 0, "SPU_RunCntl = 0 stops a running SPU (status 0)", reg(id, 0x4024), 0);

    // A putllc that fails because the PPU wrote the reserved line leaves the
    // lock-line-reservation-lost event pending (SPU code waits for it before retrying).
    u32 line_ea = kData + 0x400;
    set_reg(id, 0x4034, entry);
    set_reg(id, 0x401C, 1);
    set_reg(id, 0x400C, 3);
    set_reg(id, 0x400C, line_ea);
    check(wait_for([&] { return (reg(id, 0x4014) & 0xFF) != 0; }) && reg(id, 0x4004) == 1, "SPU took the reservation");
    st32(mem::base(), line_ea + 8, 0x12345678);  // plain PPU store into the reserved line
    set_reg(id, 0x400C, 0);                      // go
    bool replied = wait_for([&] { return (reg(id, 0x4014) & 0xFF) != 0; });
    u32 res = replied ? reg(id, 0x4004) : 0xFFFFFFFF;
    check(replied && res == (1u << 16 | 0x400), "failed putllc (status 1) and the reservation-lost event is pending", res,
          1u << 16 | 0x400);
    if (!replied) set_reg(id, 0x401C, 0);
    wait_for([&] { return !(reg(id, 0x4024) & 1); });

    // PPU stores into the LS window are visible to proxy PUT.
    st32(mem::base(), ls + 0x30000, 0xCAFEF00D);
    set_reg(id, 0x3004, 0x30000);
    set_reg(id, 0x300C, kData + 0x800);
    set_reg(id, 0x3010, 16 << 16);
    set_reg(id, 0x3014, 0x20);  // PUT
    check(ld32(mem::base(), kData + 0x800) == 0xCAFEF00D, "proxy PUT copies LS (written by the PPU) to main memory",
          ld32(mem::base(), kData + 0x800), 0xCAFEF00D);

    check(lv2::raw_spu_destroy(id) == lv2::CELL_OK, "sys_raw_spu_destroy");
    std::printf(g_failed ? "%d raw SPU check(s) failed\n" : "all raw SPU checks passed\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
