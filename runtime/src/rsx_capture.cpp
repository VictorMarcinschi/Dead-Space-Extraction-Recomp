// RSX frame capture: one frame's method stream plus the memory it saw, for the
// standalone replay (tools/rsx/rsx_replay.cpp). Format in rsx_core.hpp.
//
// Enabled with --rsx-capture <dir> (guest memory is then reserved with write watching).
// F12 in the window, or --rsx-capture-at <flip>, captures the frame that ends with that
// flip. At the start the core's State and every non-zero page the RSX can address (local
// memory, IO-mapped main memory, control and label pages) are written; during the frame
// each method is recorded, and before every draw end and the flip the pages written since
// the last check (CPU, SPU or the FIFO itself) are added — so replay sees memory as each
// draw saw it, to page granularity.
#include "rsx_core.hpp"
#include "modules.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

namespace rfom::rsx {

namespace {

namespace fs = std::filesystem;
constexpr u32 kWatchPage = 0x1000;

struct Capture {
    bool enabled = false;
    fs::path dir;
    std::vector<u64> at;   // flips to capture
    std::atomic<bool> requested{false};
    std::atomic<u32> pending{0};  // further consecutive frames after the requested one (F12: RFOM_CAPTURE_FRAMES - 1)
    // RFOM_CAPTURE_SEQUENCE=<n>: F12 records n consecutive frames into ONE file (one baseline, then each frame's
    // methods and memory changes; the flips are in the stream): short-lived glitches (Killzone 2's popping
    // polygons, owner 2026-11-10) without n x 300 MB of separate captures. seq_left: flips still to record.
    u32 seq_left = 0, seq_frames = 0;
    std::atomic<bool> shot{false};  // the last frame's flip also as a PNG next to its capture
    std::atomic<bool> active{false};
    std::FILE* f = nullptr;
    fs::path path;
    std::vector<u8> events;
    std::vector<std::pair<u32, u32>> ranges;  // watched (addr, size)
    std::vector<u32> pages;
    u64 first_flip = 0, methods = 0, draws = 0, delta_pages = 0, baseline_bytes = 0;
} cap;

void put32(std::vector<u8>& v, u32 x) { for (int i = 0; i < 4; i++) v.push_back(u8(x >> (8 * i))); }
void write32(std::FILE* f, u32 x) { u8 b[4] = {u8(x), u8(x >> 8), u8(x >> 16), u8(x >> 24)}; std::fwrite(b, 1, 4, f); }
void write64(std::FILE* f, u64 x) { write32(f, u32(x)); write32(f, u32(x >> 32)); }

bool page_nonzero(const u8* p) {
    static const u8 zero[kWatchPage] = {};
    return std::memcmp(p, zero, kWatchPage) != 0;
}

// Written pages arrive through the shared write tracking (the renderer polls too).
void on_writes(const std::vector<u32>& pages) {
    if (cap.active) cap.pages.insert(cap.pages.end(), pages.begin(), pages.end());
}

// Pages written since the last poll go into the event stream (they precede the next method).
void poll() {
    mem::poll_writes();
    std::sort(cap.pages.begin(), cap.pages.end());
    cap.pages.erase(std::unique(cap.pages.begin(), cap.pages.end()), cap.pages.end());
    for (u32 page : cap.pages) {
        if (!mem::is_committed(page)) continue;
        put32(cap.events, kChunkMem);
        put32(cap.events, page);
        put32(cap.events, kWatchPage);
        const u8* p = mem::base() + page;
        cap.events.insert(cap.events.end(), p, p + kWatchPage);
        cap.delta_pages++;
    }
    cap.pages.clear();
}

void start(Core& c) {
    std::error_code ec;
    fs::create_directories(cap.dir, ec);
    cap.first_flip = c.st.flips + 1;
    // <executable>_frame_<flip>.rfc: the front end forwards the options to rfom-game.
    std::string stem = fs::path(launch_options().exe_path).stem().string();
    cap.path = cap.dir / ((stem.empty() ? std::string() : stem + "_") + "frame_" + std::to_string(cap.first_flip) + ".rfc");
    cap.f = std::fopen(cap.path.string().c_str(), "wb");
    if (!cap.f) { log(Log::Error, "rsx capture: cannot write %s", cap.path.string().c_str()); return; }
    cap.ranges = {{kLocalBase, kLocalSize}, {c.cfg.io_address, c.cfg.io_size}, {c.cfg.control & ~(kWatchPage - 1), kWatchPage},
                  {c.cfg.labels & ~(kWatchPage - 1), kWatchPage}};
    for (u32 p = 0; p < 256; p++)  // (IO pages mapped outside the identity window: Killzone 2's movie memory)
        if (c.cfg.io_delta[p]) cap.ranges.push_back({c.cfg.io_delta[p] + (p << 20), 1u << 20});
    // Reset write tracking first: writes made while the baseline is copied show up as deltas.
    for (auto [a, s] : cap.ranges) mem::watch_range(a, s);
    mem::poll_writes();
    cap.pages.clear();
    std::fwrite("RFOMCAP1", 1, 8, cap.f);
    write32(cap.f, kCaptureVersion);
    write32(cap.f, u32(sizeof(State)));
    write32(cap.f, c.cfg.io_address);
    write32(cap.f, c.cfg.io_size);
    write32(cap.f, c.cfg.control);
    write32(cap.f, c.cfg.labels);
    write64(cap.f, cap.first_flip);
    std::fwrite(&c.st, sizeof(State), 1, cap.f);
    if (c.cfg.io_remapped()) {  // (rsx_replay reads it when present)
        u32 n = 0;
        for (u32 d : c.cfg.io_delta) n += d != 0;
        write32(cap.f, kChunkIoMap);
        write32(cap.f, n);
        for (u32 p = 0; p < 256; p++)
            if (c.cfg.io_delta[p]) { write32(cap.f, p); write32(cap.f, c.cfg.io_delta[p]); }
    }
    cap.baseline_bytes = 0;
    for (auto [a, s] : cap.ranges) {
        u64 end = u64(a) + s;
        for (u64 page = a; page < end;) {
            if (!mem::is_committed(u32(page)) || !page_nonzero(mem::base() + page)) { page += kWatchPage; continue; }
            u64 run = page;
            while (run < end && mem::is_committed(u32(run)) && page_nonzero(mem::base() + run)) run += kWatchPage;
            write32(cap.f, kChunkMem);
            write32(cap.f, u32(page));
            write32(cap.f, u32(run - page));
            std::fwrite(mem::base() + page, 1, size_t(run - page), cap.f);
            cap.baseline_bytes += run - page;
            page = run;
        }
    }
    cap.events.clear();
    cap.methods = cap.draws = cap.delta_pages = 0;
    cap.active = true;
    log(Log::Info, "rsx capture: recording frame %llu to %s (baseline %.1f MB)", (unsigned long long)cap.first_flip,
        cap.path.string().c_str(), double(cap.baseline_bytes) / (1 << 20));
}

void finish(Core& c) {
    cap.active = false;
    std::fwrite(cap.events.data(), 1, cap.events.size(), cap.f);
    write32(cap.f, kChunkEnd);
    std::fwrite(&c.st, sizeof(State), 1, cap.f);
    long size = std::ftell(cap.f);
    std::fclose(cap.f);
    cap.f = nullptr;
    log(Log::Info, "rsx capture: frame %llu done: %llu methods, %llu draws, %llu pages written during the frame, %.1f MB -> %s",
        (unsigned long long)cap.first_flip, (unsigned long long)cap.methods, (unsigned long long)cap.draws,
        (unsigned long long)cap.delta_pages, double(size) / (1 << 20), cap.path.string().c_str());
    cap.events = {};
}

// RFOM_CAPTURE_SEQUENCE=<n> (0 or 1: off; at most 600)
u32 sequence_frames() {
    static const u32 v = [] { const char* e = std::getenv("RFOM_CAPTURE_SEQUENCE"); const u32 n = e && *e ? u32(std::strtoul(e, nullptr, 10)) : 0u; return std::min(n, 600u); }();
    return v;
}

} // namespace

void capture_configure(const std::string& dir, const std::vector<u64>& at_flips) {
    if (!mem::write_watch_enabled()) { log(Log::Error, "rsx capture: guest memory has no write watching; captures disabled"); return; }
    cap.enabled = true;
    mem::add_write_listener(on_writes);
    cap.dir = dir;
    cap.at = at_flips;
    std::string list;
    for (u64 f : at_flips) list += (list.empty() ? ", and frames " : ",") + std::to_string(f);
    log(Log::Info, "rsx capture: enabled (F12 captures the next frame%s) into %s", list.c_str(), dir.c_str());
}

void capture_request(u32 frames, bool shot) {
    if (!cap.enabled) { log(Log::Warn, "rsx capture: not enabled (start with --rsx-capture <dir>)"); return; }
    // RFOM_CAPTURE_FRAMES=<n> (default 2): F12 captures that many consecutive frames, so a
    // frame-to-frame alternation (the owner's back-and-forth camera, 2026-10-26) can be diffed.
    static const u32 dflt = [] { const char* e = std::getenv("RFOM_CAPTURE_FRAMES"); const u32 n = e && *e ? u32(std::strtoul(e, nullptr, 10)) : 2u; return std::max(1u, n); }();
    const u32 n = frames ? std::min(frames, 16u) : dflt;
    const u32 seq = sequence_frames();
    if (seq > 1 && !frames) {  // (F12 with RFOM_CAPTURE_SEQUENCE: one file of seq frames)
        cap.pending = 0;
        cap.seq_left = seq - 1;
        cap.shot = shot;
        cap.requested = true;
        log(Log::Info, "rsx capture: next %u frames requested as one sequence", seq);
        return;
    }
    cap.pending = n - 1;
    cap.shot = shot;
    cap.requested = true;
    log(Log::Info, "rsx capture: next %u frame(s) requested%s", n, shot ? ", with a screenshot of the last" : "");
}

// (a live screenshot of the same flip the last captured frame ends with, to compare with its
// replay: live-only faults such as stale surfaces read as textures)
bool capture_shot_path(std::string& path) {
    if (!cap.active || cap.pending > 0 || !cap.shot.exchange(false)) return false;
    path = fs::path(cap.path).replace_extension(".png").string();
    return true;
}

bool capture_active() { return cap.active.load(std::memory_order_relaxed); }

void capture_on_method(Core&, u32 reg, u32 arg) {
    if ((reg == NV4097_SET_BEGIN_END && arg == 0) || reg == kFlipMethod) poll();
    put32(cap.events, kChunkMethod);
    put32(cap.events, reg);
    put32(cap.events, arg);
    cap.methods++;
    if (reg == NV4097_SET_BEGIN_END && arg) cap.draws++;
}

void capture_after_flip(Core& c) {
    if (cap.active && cap.seq_left > 0) {  // a sequence goes on through this flip: the frame's events go to the file
        cap.seq_left--;
        cap.seq_frames++;
        std::fwrite(cap.events.data(), 1, cap.events.size(), cap.f);
        cap.events.clear();
        return;
    }
    if (cap.active) {  // the flip that ends the captured frame (and starts the next one of a run)
        if (cap.seq_frames) log(Log::Info, "rsx capture: sequence of %u frames from flip %llu", cap.seq_frames + 1, (unsigned long long)cap.first_flip);
        cap.seq_frames = 0;
        finish(c);
        // the next frame: the rest of an F12 run, or the next flip in --rsx-capture-at (consecutive
        // flips there were skipped before: "9300,9301" gave only 9300)
        if (cap.pending > 0) { cap.pending--; start(c); }
        else if (std::find(cap.at.begin(), cap.at.end(), c.st.flips + 1) != cap.at.end()) start(c);
        return;
    }
    if (!cap.enabled) return;
    bool at = std::find(cap.at.begin(), cap.at.end(), c.st.flips + 1) != cap.at.end();
    if (cap.requested.exchange(false) || at) {
        if (at && sequence_frames() > 1) cap.seq_left = sequence_frames() - 1;  // (--rsx-capture-at with RFOM_CAPTURE_SEQUENCE: a sequence from there)
        start(c);
    }
}

} // namespace rfom::rsx
