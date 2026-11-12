// cellSail: Sony's media player framework (player, descriptors, sound / graphics adapters, futures).
// Dead Space Extraction (NPEB00347, EngineX) plays its two PAMF movies (DATA_DSE/VG.PAM, OUTRO.PAM)
// through it; 41 imports, the SDK sample player's shape.
//
// By default (and for the sound always) this is a player with no decoders; RFOM_SAIL_PLAY=1 plays the
// picture (see Movie below). Without it every stream is accepted and "plays" as an empty session. The
// player's events arrive in the order the real one sends them, so the game's own state machine runs:
//   Boot        -> CALL_COMPLETED(BOOT, result 0, the caller's future), STATE_CHANGED(CLOSED)
//   OpenStream  -> CALL_COMPLETED(OPEN_STREAM), STREAM_OPENED, STATE_CHANGED(OPENED)
//   Start       -> CALL_COMPLETED(START), STATE_CHANGED(RUNNING), SESSION_FINISHED, STATE_CHANGED(RUNNING)
//   Stop        -> CALL_COMPLETED(STOP), STATE_CHANGED(OPENED)
// and the adapters never have a frame (GetFrame: CELL_OK, no buffer). The game then shows nothing for
// the movie and goes on (docs/BOOT_NPEB00347.md, 2026-11-11: sub_00477440 is its event switch).
// Real playback (PAMF demux, H.264 through media_decode.cpp, the audio stream) replaces the empty
// session later; RFOM_SAIL_LOG=1 logs every call.
//
// Callbacks are made on the calling guest thread, inside the call (the real library calls from its own
// thread). The game's handler only forwards the event to an event port, so the difference is not visible
// to it; a game that takes a lock around player calls and in its handler would need a callback thread.
//
// Structures the library owns (player, adapters, descriptors, futures) are opaque to the game; their
// guest memory is left untouched except for futures: {u32 set, s32 result} at the future's address.
#include "modules.hpp"
#include "media_decode.hpp"
#include <at3_decoders.h>  // third_party/at3_standalone: FFmpeg's ATRAC3plus decoder
#include <rfom/lv2.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 CELL_SAIL_ERROR_INVALID_ARG = 0x80610701, CELL_SAIL_ERROR_INVALID_STATE = 0x80610702,
              CELL_SAIL_ERROR_UNSUPPORTED_STREAM = 0x80610703;
// CellSailEvent {u32 major, u32 minor}, passed in one register
constexpr u32 kEvCallCompleted = 2, kEvStateChanged = 3, kEvStreamOpened = 4, kEvSessionFinished = 8;
constexpr u32 kCallBoot = 1, kCallOpenStream = 2, kCallStart = 10, kCallStop = 11;
constexpr u32 kStateClosed = 2, kStateOpened = 4, kStateRunning = 6;
constexpr u32 CELL_SAIL_STREAM_PAMF = 0;

// Real playback of the picture (RFOM_SAIL_PLAY=1; off by default until the owner has seen it). A worker thread
// reads the PAMF file (an MPEG-2 program stream in 2048-byte packs after the header), splits the video
// stream (PES 0xE0, H.264 with access unit delimiters) into access units and decodes them with
// media::H264Decoder into a short queue of YUV 4:2:0 planar frames. cellSailGraphicsAdapterGetFrame (the game
// calls it once per flip) hands out the frame that is due on the movie's clock, copied into one of the frame
// buffers the game's allocation callback provided (it draws them as three textures: Y, U, V). The clock is
// the host's, started with the first frame and stopped by SetPaused. When the last frame's time has passed,
// the same GetFrame call sends SESSION_FINISHED.
// The sound stream (ATRAC3plus, private stream 1) is decoded on the same thread with FFmpeg's decoder
// (third_party/at3_standalone) and handed to the game through cellSailSoundAdapterGetFrame, following the same clock.
struct Frame {
    s64 pts = 0;  // 90 kHz
    std::vector<u8> yuv;  // width * height Y, then U and V at half size
};
struct Movie {
    std::thread worker;
    std::mutex m;
    std::condition_variable cv;
    std::deque<Frame> queue;
    bool eof = false, stop = false, failed = false;
    u32 width = 0, height = 0;
    // Sound: the whole decoded track, interleaved stereo at 48 kHz (a 41 s movie is 16 MB), appended by the
    // worker; audio_pts is the time of its first sample (-1: none yet / no sound stream).
    std::vector<float> pcm;
    s64 audio_pts = -1;
    // (guest thread only, under g_mutex)
    size_t pcm_read = 0;  // frames handed to the game
    u32 sound_tag = 0, sound_blocks = 0, sound_jumps = 0;
    float sound_peak = 0.0f;
    bool started = false, paused = false, finished = false;
    std::chrono::steady_clock::time_point t0, paused_at;
    s64 first_pts = 0, shown_pts = 0, last_pts = 0;
    u32 buffers[3] = {}, buffer_count = 0, cur = 0, tag = 0, frames_shown = 0, frames_dropped = 0;
    bool have_frame = false;
    ~Movie() {
        { std::lock_guard<std::mutex> lk(m); stop = true; }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }
};
constexpr size_t kQueueMax = 24;  // 0.8 s ahead (33 MB): the sound of a moment sits up to half a second later in the file
constexpr s64 kFrameTicks = 3003;  // one frame at 29.97 Hz, the fallback where a PES packet carries no time

struct Player {
    u32 handler = 0, arg = 0;  // CellSailPlayerFuncNotified (OPD), its argument
    u32 state = 0;
    u32 descriptors = 0;
    std::string uri;
    u32 graphics = 0;  // the CellSailGraphicsAdapter set with cellSailPlayerSetGraphicsAdapter
    u32 sound = 0;     // the CellSailSoundAdapter set with cellSailPlayerSetSoundAdapter
    std::shared_ptr<Movie> movie;
};
std::map<u32, u32> g_sound;  // CellSailSoundAdapter -> player
u32 g_sound_buffer = 0;      // guest memory for the samples handed to the game (kSoundBufferFrames stereo frames)
constexpr u32 kSoundBufferFrames = 4096;
struct GraphicsAdapter {
    u32 funcs = 0, arg = 0;  // CellSailGraphicsAdapterFuncs {makeup, cleanup, format changed, alloc, free}, its argument
    u32 player = 0;
};
std::mutex g_mutex;
std::map<u32, Player> g_players;  // by the guest CellSailPlayer address
std::map<u32, GraphicsAdapter> g_graphics;  // by the guest CellSailGraphicsAdapter address

bool sail_play() {
    static const bool on = [] { const char* e = std::getenv("RFOM_SAIL_PLAY"); return e && e[0] == '1'; }();
    return on;
}

// The worker: demux + decode. Blocks while the queue is full.
void movie_worker(std::shared_ptr<Movie> mv, std::filesystem::path path, std::string name) {
    auto fail = [&](const char* why) {
        log(Log::Warn, "sail: \"%s\": %s; the movie is skipped", name.c_str(), why);
        std::lock_guard<std::mutex> lk(mv->m);
        mv->failed = mv->eof = true;
    };
    std::ifstream in(path, std::ios::binary);
    u8 head[16];
    if (!in.read(reinterpret_cast<char*>(head), 16) || std::memcmp(head, "PAMF", 4) != 0) return fail("not a PAMF file");
    const u64 data_at = u64(read_be32(head + 8)) * 2048, data_size = u64(read_be32(head + 12)) * 2048;
    auto dec = media::H264Decoder::create();
    if (!dec) return fail("Windows has no H.264 decoder");
    in.seekg(std::streamoff(data_at));
    std::vector<u8> es;                       // video elementary stream not yet split
    std::vector<std::pair<size_t, s64>> marks;  // es offset -> PTS of the access unit starting there
    s64 next_pts = 0;
    u32 aus = 0, pictures = 0;
    std::multiset<s64> times;  // times of the access units decoded so far whose pictures have not come out
    auto push =[&](std::vector<media::Picture>& pics) -> bool {
        for (auto& p : pics) {
            if (!p.width || !p.height || p.nv12.size() < size_t(p.stride) * p.height * 3 / 2) continue;
            // Pictures come out in display order, so the next one has the earliest time not yet handed out (the
            // times the decoder attaches follow the order the access units went in: wrong for B pictures, which
            // made a quarter of the frames arrive "late" and get dropped).
            Frame f;
            f.pts = p.time;
            if (!times.empty()) { f.pts = *times.begin(); times.erase(times.begin()); }
            const u32 w = p.width, h = p.height;
            f.yuv.resize(size_t(w) * h * 3 / 2);
            for (u32 y = 0; y < h; y++) std::memcpy(&f.yuv[size_t(y) * w], &p.nv12[size_t(y) * p.stride], w);
            u8* u = &f.yuv[size_t(w) * h];
            u8* v = u + size_t(w / 2) * (h / 2);
            for (u32 y = 0; y < h / 2; y++) {
                const u8* uv = &p.nv12[size_t(p.stride) * h + size_t(y) * p.stride];
                for (u32 x = 0; x < w / 2; x++) { u[size_t(y) * (w / 2) + x] = uv[2 * x]; v[size_t(y) * (w / 2) + x] = uv[2 * x + 1]; }
            }
            std::unique_lock<std::mutex> lk(mv->m);
            mv->cv.wait(lk, [&] { return mv->stop || mv->queue.size() < kQueueMax; });
            if (mv->stop) return false;
            mv->width = w; mv->height = h;
            mv->queue.push_back(std::move(f));
            pictures++;
        }
        pics.clear();
        return true;
    };
    // One access unit = from an access unit delimiter (NAL type 9) to the next.
    auto aud_at = [&](size_t from) -> size_t {
        for (size_t i = from; i + 4 < es.size(); i++)
            if (es[i] == 0 && es[i + 1] == 0 && es[i + 2] == 1 && (es[i + 3] & 0x1F) == 9) return i > 0 && es[i - 1] == 0 ? i - 1 : i;
        return std::string::npos;
    };
    std::vector<media::Picture> pics;
    auto emit = [&](bool flush) -> bool {
        for (;;) {
            const size_t a = aud_at(0);
            if (a == std::string::npos) return true;
            size_t b = aud_at(a + 4);
            if (b == std::string::npos) { if (!flush) return true; b = es.size(); }
            s64 pts = next_pts;
            for (auto& mk : marks) if (mk.first <= a + 1 && mk.first + 1 >= a) pts = mk.second;
            next_pts = pts + kFrameTicks;
            times.insert(pts);
            dec->decode(es.data() + a, u32(b - a), pts, pics);
            aus++;
            es.erase(es.begin(), es.begin() + b);
            for (auto& mk : marks) mk.first = mk.first >= b ? mk.first - b : std::string::npos;
            marks.erase(std::remove_if(marks.begin(), marks.end(), [](auto& mk) { return mk.first == std::string::npos; }), marks.end());
            if (!push(pics)) return false;
            if (flush && es.size() < 5) return true;
        }
    };
    // Sound: private stream 1. Each PES payload starts with a 4-byte sub-stream header; the rest is a run of
    // ATRAC3plus frames, each behind an 8-byte header (0F D0, then 3 bits rate, 3 bits channel configuration and
    // 10 bits (frame bytes / 8 - 1), then 4 bytes). Frames cross packet borders. One frame is 2048 samples.
    std::vector<u8> aes;
    ATRAC3PContext* at3 = nullptr;
    bool audio_off = false;
    u32 audio_frames = 0;
    std::vector<float> ch0(2048), ch1(2048), inter(4096);
    auto audio = [&] {
        size_t pos = 0;
        while (aes.size() - pos >= 8) {
            if (aes[pos] != 0x0F || aes[pos + 1] != 0xD0) { pos++; continue; }
            const u32 cfg = (aes[pos + 2] >> 2) & 7, size = ((u32(aes[pos + 2] & 3) << 8 | aes[pos + 3]) + 1) * 8;
            if (aes.size() - pos < 8 + size_t(size)) break;
            if (!at3 && !audio_off) {
                int align = int(size);
                if (cfg != 1 && cfg != 2) { audio_off = true; log(Log::Warn, "sail: \"%s\": sound has channel configuration %u (only mono and stereo are decoded): silent", name.c_str(), cfg); }
                else if (!(at3 = atrac3p_alloc(int(cfg), &align))) { audio_off = true; log(Log::Warn, "sail: \"%s\": the ATRAC3plus decoder did not start: silent", name.c_str()); }
                else log(Log::Info, "sail: \"%s\": ATRAC3plus sound, %u channel(s), %u-byte frames", name.c_str(), cfg, size);
            }
            if (at3) {
                float* out[2] = {ch0.data(), ch1.data()};
                int n = 0;
                const int r = atrac3p_decode_frame(at3, out, &n, &aes[pos + 8], int(size));
                if (r < 0 || n != 2048) std::fill(inter.begin(), inter.end(), 0.0f);  // a bad frame is 2048 samples of silence
                else for (int k = 0; k < 2048; k++) { inter[2 * k] = ch0[k]; inter[2 * k + 1] = cfg == 1 ? ch0[k] : ch1[k]; }
                std::lock_guard<std::mutex> lk(mv->m);
                mv->pcm.insert(mv->pcm.end(), inter.begin(), inter.end());
                audio_frames++;
            }
            pos += 8 + size;
        }
        aes.erase(aes.begin(), aes.begin() + pos);
    };
    struct At3Free { ATRAC3PContext*& c; ~At3Free() { if (c) atrac3p_free(c); } } at3_free{at3};
    std::vector<u8> pack(2048);
    for (u64 at = 0; at < data_size; at += 2048) {
        { std::lock_guard<std::mutex> lk(mv->m); if (mv->stop) return; }
        if (!in.read(reinterpret_cast<char*>(pack.data()), 2048)) break;
        if (read_be32(pack.data()) != 0x000001BAu) continue;
        size_t q = 14 + (pack[13] & 7);
        while (q + 9 <= 2048 && pack[q] == 0 && pack[q + 1] == 0 && pack[q + 2] == 1) {
            const u32 id = pack[q + 3], len = (u32(pack[q + 4]) << 8) | pack[q + 5];
            if (q + 6 + len > 2048) break;
            if (id == 0xE0 && len >= 3) {
                const u32 hl = pack[q + 8];
                if ((pack[q + 7] & 0x80) && hl >= 5) {
                    const u8* p = &pack[q + 9];
                    const s64 pts = (s64(p[0] & 0x0E) << 29) | (s64(p[1]) << 22) | (s64(p[2] & 0xFE) << 14) | (s64(p[3]) << 7) | (p[4] >> 1);
                    marks.emplace_back(es.size(), pts);
                }
                if (3 + hl <= len) es.insert(es.end(), &pack[q + 9 + hl], &pack[q + 6 + len]);
            } else if (id == 0xBD && len >= 3 && !audio_off) {
                const u32 hl = pack[q + 8];
                if (3 + hl + 4 <= len && (pack[q + 9 + hl] & 0xF0) == 0x00) {
                    if ((pack[q + 7] & 0x80) && hl >= 5) {
                        const u8* p = &pack[q + 9];
                        const s64 pts = (s64(p[0] & 0x0E) << 29) | (s64(p[1]) << 22) | (s64(p[2] & 0xFE) << 14) | (s64(p[3]) << 7) | (p[4] >> 1);
                        std::lock_guard<std::mutex> lk(mv->m);
                        if (mv->audio_pts < 0) mv->audio_pts = pts;
                    }
                    aes.insert(aes.end(), &pack[q + 9 + hl + 4], &pack[q + 6 + len]);
                    audio();
                }
            }
            q += 6 + len;
        }
        if (!emit(false)) return;
    }
    if (!emit(true)) return;
    dec->drain(pics);
    if (!push(pics)) return;
    log(Log::Info, "sail: \"%s\": %u access units, %u pictures, %u sound frames decoded", name.c_str(), aus, pictures, audio_frames);
    std::lock_guard<std::mutex> lk(mv->m);
    mv->eof = true;
}

bool sail_log() {
    static const bool on = std::getenv("RFOM_SAIL_LOG") != nullptr;
    return on;
}
#define SAIL_LOG(...) do { if (sail_log()) log(Log::Info, __VA_ARGS__); } while (0)

std::string gstr(u8* base, u32 p) {
    return p ? std::string(reinterpret_cast<const char*>(base + p), strnlen(reinterpret_cast<const char*>(base + p), 1024)) : "";
}

// handler(arg, event, arg0, arg1) with the player's current handler (read under the lock, called without it:
// the handler may call back in, as Extraction's first one does with cellSailPlayerReplaceEventHandler).
void notify(PPUContext& ctx, u32 player, u32 major, u32 minor, u64 arg0, u64 arg1) {
    u32 handler, arg;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_players.find(player);
        if (it == g_players.end() || !it->second.handler) return;
        handler = it->second.handler; arg = it->second.arg;
        if (major == kEvStateChanged) it->second.state = u32(arg0);
    }
    SAIL_LOG("sail: event %u.%u (%llX, %llX) -> handler %08X", major, minor, (unsigned long long)arg0, (unsigned long long)arg1, handler);
    call_guest_callback(ctx, handler, {arg, (u64(major) << 32) | minor, arg0, arg1});
}

void sail_ok(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

// cellSailPlayerInitialize(player, r4 (6 in Extraction: not identified), allocator, pCallback, callbackArg, ...):
// the argument order seen at the game's call (dse_boot03: r4=6, r5 = the allocator, r6 = the handler's OPD).
void cellSailPlayerInitialize(PPUContext& ctx, u8*) {
    const u32 player = u32(ctx.r[3]);
    if (!player || !ctx.r[6]) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_players[player] = Player{u32(ctx.r[6]), u32(ctx.r[7])};
    }
    log(Log::Info, "cellSailPlayerInitialize(%08X): handler %08X arg %08X (%s)", player, u32(ctx.r[6]), u32(ctx.r[7]),
        sail_play() ? "RFOM_SAIL_PLAY=1: movies play" : "movies are skipped; RFOM_SAIL_PLAY=1 plays them");
    ctx.r[3] = CELL_OK;
}
void cellSailPlayerFinalize(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_players.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerReplaceEventHandler(player, pCallback, callbackArg)
void cellSailPlayerReplaceEventHandler(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    if (it == g_players.end()) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
    it->second.handler = u32(ctx.r[4]);
    it->second.arg = u32(ctx.r[5]);
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerBoot(player, u64 userParam)
void cellSailPlayerBoot(PPUContext& ctx, u8*) {
    const u32 player = u32(ctx.r[3]);
    const u64 user = ctx.r[4];
    notify(ctx, player, kEvCallCompleted, kCallBoot, 0, user);
    notify(ctx, player, kEvStateChanged, 0, kStateClosed, 0);
    ctx.r[3] = CELL_OK;
}
void cellSailPlayerGetDescriptorCount(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    ctx.r[3] = it == g_players.end() ? CELL_SAIL_ERROR_INVALID_ARG : it->second.descriptors;
}
// cellSailPlayerCreateDescriptor(player, streamType, pMediaAdapter, const char* uri, CellSailDescriptor** ppDesc):
// the descriptor is the player's address (one stream per player; opaque to the game).
void cellSailPlayerCreateDescriptor(PPUContext& ctx, u8* base) {
    const u32 player = u32(ctx.r[3]), pp = u32(ctx.r[7]);
    std::string uri = gstr(base, u32(ctx.r[6]));
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_players.find(player);
        if (it == g_players.end() || !pp) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
        it->second.uri = uri;
    }
    st32(base, pp, player);
    log(Log::Info, "cellSailPlayerCreateDescriptor(%08X): type %u, \"%s\"", player, u32(ctx.r[4]), uri.c_str());
    ctx.r[3] = CELL_OK;
}
void cellSailPlayerAddDescriptor(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    if (it == g_players.end()) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
    it->second.descriptors++;
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerDestroyDescriptor(player, pDesc)
void cellSailPlayerDestroyDescriptor(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    if (it != g_players.end() && it->second.descriptors) it->second.descriptors--;
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerOpenStream(player, index, u64 userParam)
void cellSailPlayerOpenStream(PPUContext& ctx, u8*) {
    const u32 player = u32(ctx.r[3]);
    const u64 user = ctx.r[5];
    notify(ctx, player, kEvCallCompleted, kCallOpenStream, 0, user);
    notify(ctx, player, kEvStreamOpened, 0, player, 0);
    notify(ctx, player, kEvStateChanged, 0, kStateOpened, 0);
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerStart(player, CellSailStartCommand*, u64 userParam): without RFOM_SAIL_PLAY the empty session
// ends at once.
void cellSailPlayerStart(PPUContext& ctx, u8* base) {
    const u32 player = u32(ctx.r[3]);
    const u64 user = ctx.r[5];
    std::string uri;
    GraphicsAdapter ga;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_players.find(player);
        if (it != g_players.end()) {
            uri = it->second.uri;
            it->second.movie.reset();
            auto g = g_graphics.find(it->second.graphics);
            if (g != g_graphics.end()) ga = g->second;
        }
    }
    // RFOM_SAIL_PLAY=1: the picture plays. The frame buffers come from the game's allocation callback
    // (funcs + 0xC: alloc(arg, size, count, u8** frames) returns the number of frames it filled in).
    std::shared_ptr<Movie> mv;
    if (sail_play() && ga.funcs) {
        // "x-cell-fs:////dev_hdd0/...": the file system path after the scheme
        std::string file = uri;
        if (size_t s = file.find("://"); s != std::string::npos) file.erase(0, s + 3);
        while (file.size() > 1 && file[0] == '/' && file[1] == '/') file.erase(0, 1);
        auto host = fs_host_path(file);
        const u32 alloc = ld32(base, ga.funcs + 0xC);
        if (!host || !std::filesystem::exists(*host)) log(Log::Warn, "cellSailPlayerStart(%08X): \"%s\" not found; skipped", player, uri.c_str());
        else if (!alloc) log(Log::Warn, "cellSailPlayerStart(%08X): the graphics adapter has no allocation callback; skipped", player);
        else {
            mv = std::make_shared<Movie>();
            {
                GuestStackScratch scratch(ctx);
                const u32 frames = scratch.alloc(16);
                const s32 n = s32(call_guest_callback(ctx, alloc, {ga.arg, 1280u * 720u * 3u / 2u, 3, frames}));
                for (s32 k = 0; k < n && k < 3; k++)
                    if (u32 b = ld32(base, frames + 4 * k)) mv->buffers[mv->buffer_count++] = b;
            }
            if (!mv->buffer_count) { log(Log::Warn, "cellSailPlayerStart(%08X): the game gave no frame buffers; skipped", player); mv.reset(); }
            else mv->worker = std::thread(movie_worker, mv, *host, uri);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_players.find(player);
        if (it != g_players.end()) it->second.movie = mv;
    }
    if (mv) log(Log::Info, "cellSailPlayerStart(%08X): \"%s\" plays, %u frame buffers", player,
                uri.c_str(), mv->buffer_count);
    else log(Log::Info, "cellSailPlayerStart(%08X): \"%s\" ends at once (%s)", player, uri.c_str(), sail_play() ? "see above" : "RFOM_SAIL_PLAY=1 plays the picture");
    notify(ctx, player, kEvCallCompleted, kCallStart, 0, user);
    notify(ctx, player, kEvStateChanged, 0, kStateRunning, 0);
    if (!mv) {
        notify(ctx, player, kEvSessionFinished, 0, 0, 0);
        notify(ctx, player, kEvStateChanged, 0, kStateRunning, 0);
    }
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerStop(player, u64 userParam)
void cellSailPlayerStop(PPUContext& ctx, u8*) {
    const u32 player = u32(ctx.r[3]);
    const u64 user = ctx.r[4];
    std::shared_ptr<Movie> mv;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_players.find(player);
        if (it != g_players.end()) mv.swap(it->second.movie);
    }
    if (mv) log(Log::Info, "cellSailPlayerStop(%08X): %u frames shown, %u dropped", player, mv->frames_shown, mv->frames_dropped);
    mv.reset();  // (joins the worker)
    notify(ctx, player, kEvCallCompleted, kCallStop, 0, user);
    notify(ctx, player, kEvStateChanged, 0, kStateOpened, 0);
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerSetPaused(player, bool paused): stops the movie's clock.
void cellSailPlayerSetPaused(PPUContext& ctx, u8*) {
    const bool paused = (ctx.r[4] & 0xFF) != 0;
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    if (it != g_players.end() && it->second.movie && it->second.movie->paused != paused) {
        Movie& mv = *it->second.movie;
        const auto now = std::chrono::steady_clock::now();
        if (paused) mv.paused_at = now;
        else if (mv.started) mv.t0 += now - mv.paused_at;
        mv.paused = paused;
    }
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerSetGraphicsAdapter(player, index, adapter)
void cellSailPlayerSetGraphicsAdapter(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    if (it != g_players.end()) {
        it->second.graphics = u32(ctx.r[5]);
        g_graphics[u32(ctx.r[5])].player = u32(ctx.r[3]);
    }
    ctx.r[3] = CELL_OK;
}
// cellSailGraphicsAdapterInitialize(adapter, const CellSailGraphicsAdapterFuncs*, void* arg)
void cellSailGraphicsAdapterInitialize(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    GraphicsAdapter& g = g_graphics[u32(ctx.r[3])];
    g.funcs = u32(ctx.r[4]);
    g.arg = u32(ctx.r[5]);
    ctx.r[3] = CELL_OK;
}
void cellSailGraphicsAdapterFinalize(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_graphics.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}

// Descriptors. cellSailDescriptorGetStreamType: PAMF (the only container the title ships).
void cellSailDescriptorGetStreamType(PPUContext& ctx, u8*) { ctx.r[3] = CELL_SAIL_STREAM_PAMF; }
// cellSailDescriptorCreateDatabase(pDesc, void* pDatabase, size, u64 arg): for PAMF a CellPamfReader; the
// game only hands it back to cellPamfReader* and cellSailDescriptorSetEs.
void cellSailDescriptorCreateDatabase(PPUContext& ctx, u8* base) {
    if (u32 db = u32(ctx.r[4])) std::memset(base + db, 0, u32(ctx.r[5]));
    ctx.r[3] = CELL_OK;
}
void sail_unsupported(PPUContext& ctx, u8*) { ctx.r[3] = CELL_SAIL_ERROR_UNSUPPORTED_STREAM; }

// Adapters: cellSail{Sound,Graphics}AdapterGetFrame(adapter, [samples,] Cell...FrameInfo* {pBuffer, sessionId,
// tag, status, u64 pts}). Sound (the game's mixer callback asks for a block of samples at a time): the next
// `samples` stereo frames of the decoded track as big-endian floats, taken from where the movie's clock is.
// The read position follows the clock: more than 0.15 s behind it jumps forward, more than 0.15 s ahead
// it waits (no buffer = the game adds nothing to the mixer for this block).
void sound_get_frame(PPUContext& ctx, u8* base) {
    const u32 adapter = u32(ctx.r[3]), samples = u32(ctx.r[4]), info = u32(ctx.r[5]);
    if (info) std::memset(base + info, 0, 24);
    ctx.r[3] = CELL_OK;
    std::lock_guard<std::mutex> lk(g_mutex);
    auto s = g_sound.find(adapter);
    auto it = s == g_sound.end() ? g_players.end() : g_players.find(s->second);
    if (!info || !samples || samples > kSoundBufferFrames || it == g_players.end() || !it->second.movie) return;
    Movie& mv = *it->second.movie;
    if (!mv.started || mv.paused || mv.finished) return;
    if (!g_sound_buffer) g_sound_buffer = mem::alloc(kSoundBufferFrames * 8, 16);
    const s64 clock = mv.first_pts + std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - mv.t0).count() * 9 / 100;
    std::lock_guard<std::mutex> ql(mv.m);
    if (mv.audio_pts < 0) return;
    const s64 target = (clock - mv.audio_pts) * 48000 / 90000;
    if (target < 0) return;
    const s64 slack = 7200;
    if (s64(mv.pcm_read) + slack < target) { mv.pcm_read = size_t(target); mv.sound_jumps++; }
    else if (s64(mv.pcm_read) > target + slack) return;
    const size_t have = mv.pcm.size() / 2;
    if (mv.pcm_read >= have || (have - mv.pcm_read < samples && !mv.eof)) return;
    const size_t n = std::min<size_t>(samples, have - mv.pcm_read);
    for (size_t k = 0; k < size_t(samples) * 2; k++) {
        u32 bits = 0;
        if (k < n * 2) { std::memcpy(&bits, &mv.pcm[mv.pcm_read * 2 + k], 4); mv.sound_peak = std::max(mv.sound_peak, std::fabs(mv.pcm[mv.pcm_read * 2 + k])); }
        st32(base, g_sound_buffer + u32(k) * 4, bits);
    }
    st32(base, info, g_sound_buffer);
    st32(base, info + 4, 1);  // session
    st32(base, info + 8, ++mv.sound_tag);
    st64(base, info + 16, u64(mv.audio_pts + s64(mv.pcm_read) * 90000 / 48000));
    mv.pcm_read += n;
    mv.sound_blocks++;
}
// cellSailSoundAdapterGetFormat(adapter, CellSailAudioFormat* {s8 coding, chNum, sampleNum; s32 fs, chLayout; ...}):
// float samples, stereo, 48 kHz (the game reads the channel count and the rate).
void sound_get_format(PPUContext& ctx, u8* base) {
    const u32 out = u32(ctx.r[4]);
    if (!out) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
    std::memset(base + out, 0, 12);
    base[out + 1] = 2;
    st32(base, out + 4, 48000);
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerSetSoundAdapter(player, index, adapter)
void cellSailPlayerSetSoundAdapter(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_players.find(u32(ctx.r[3]));
    if (it != g_players.end()) {
        it->second.sound = u32(ctx.r[5]);
        g_sound[u32(ctx.r[5])] = u32(ctx.r[3]);
    }
    ctx.r[3] = CELL_OK;
}
// CellSailGraphicsFrameInfo {u32 pBuffer, u32 sessionId, u32 tag, s32 status, u64 pts}. With a movie playing:
// the frame that is due now (the newest queued frame whose time has come; earlier ones are dropped), in the
// next of the game's frame buffers, or the frame shown last while none is due. The movie's clock starts with
// its first frame. After the last frame's time: SESSION_FINISHED, once.
void graphics_get_frame(PPUContext& ctx, u8* base) {
    const u32 adapter = u32(ctx.r[3]), info = u32(ctx.r[4]);
    if (info) std::memset(base + info, 0, 24);
    ctx.r[3] = CELL_OK;
    u32 player = 0;
    bool finish = false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto g = g_graphics.find(adapter);
        if (g == g_graphics.end()) return;
        player = g->second.player;
        auto it = g_players.find(player);
        if (it == g_players.end() || !it->second.movie) return;
        Movie& mv = *it->second.movie;
        if (mv.finished) return;
        const auto now = std::chrono::steady_clock::now();
        Frame f;
        bool have = false, drained = false;
        {
            std::lock_guard<std::mutex> ql(mv.m);
            if (!mv.started && !mv.queue.empty()) {
                mv.started = true;
                mv.t0 = mv.paused_at = now;
                mv.first_pts = mv.queue.front().pts;
            }
            if (mv.started) {
                const s64 clock = mv.first_pts + std::chrono::duration_cast<std::chrono::microseconds>((mv.paused ? mv.paused_at : now) - mv.t0).count() * 9 / 100;
                while (!mv.queue.empty() && mv.queue.front().pts <= clock) {
                    if (have) mv.frames_dropped++;
                    f = std::move(mv.queue.front());
                    mv.queue.pop_front();
                    have = true;
                }
                drained = mv.eof && mv.queue.empty() && !have && clock >= mv.last_pts + kFrameTicks;
            }
            if ((mv.failed || (mv.eof && !mv.started)) && mv.queue.empty()) drained = true;
        }
        if (have) mv.cv.notify_all();
        if (have && f.yuv.size() <= 0x151800 && mv.width && mv.height) {
            mv.cur = (mv.cur + 1) % mv.buffer_count;
            std::memcpy(base + mv.buffers[mv.cur], f.yuv.data(), f.yuv.size());
            mv.shown_pts = mv.last_pts = f.pts;
            mv.tag++;
            mv.frames_shown++;
            mv.have_frame = true;
        }
        if (mv.have_frame && info) {
            st32(base, info, mv.buffers[mv.cur]);
            st32(base, info + 4, 1);       // session
            st32(base, info + 8, mv.tag);
            st64(base, info + 16, u64(mv.shown_pts));
        }
        if (drained) { mv.finished = finish = true; log(Log::Info, "sail: movie finished: %u frames shown, %u dropped; sound: %u blocks handed to the game (%.1f s), peak %.3f, %u jumps", mv.frames_shown, mv.frames_dropped, mv.sound_blocks, double(mv.pcm_read) / 48000.0, mv.sound_peak, mv.sound_jumps); }
    }
    if (finish) {
        notify(ctx, player, kEvSessionFinished, 0, 0, 0);
        notify(ctx, player, kEvStateChanged, 0, kStateRunning, 0);
        ctx.r[3] = CELL_OK;
    }
}
// cellSailGraphicsAdapterGetFormat(adapter, CellSailVideoFormat* {s8 coding, scan, bitsPerColor, frameRate;
// s16 width, height; s32 pitch, alpha; s8 colorMatrix, aspectRatio, colorRange}): YUV 4:2:0 planar, the
// library's default when the game states no preference (Extraction passes -1 for all three).
void graphics_get_format(PPUContext& ctx, u8* base) {
    const u32 adapter = u32(ctx.r[3]), out = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    auto g = g_graphics.find(adapter);
    auto it = g == g_graphics.end() ? g_players.end() : g_players.find(g->second.player);
    if (!out || it == g_players.end() || !it->second.movie || !it->second.movie->width) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_STATE; return; }
    const Movie& mv = *it->second.movie;
    std::memset(base + out, 0, 0x18);
    base[out + 0] = 16;   // CELL_SAIL_VIDEO_CODING_YUV420_PLANAR (from memory of the SDK header; the game does not read it)
    base[out + 2] = 8;    // bits per colour
    base[out + 3] = 4;    // frame rate code: 29.97
    base[out + 4] = u8(mv.width >> 8); base[out + 5] = u8(mv.width);
    base[out + 6] = u8(mv.height >> 8); base[out + 7] = u8(mv.height);
    st32(base, out + 8, mv.width);  // pitch of the Y plane
    base[out + 0x10] = 0;     // colour matrix: BT.709
    base[out + 0x11] = 0xFF;  // aspect ratio: not stated (the game then works it out from the size)
    ctx.r[3] = CELL_OK;
}
// cellSail*AdapterPtsToTimePosition(adapter, u64 pts, u64* pTimePos)
void pts_to_time(PPUContext& ctx, u8* base) {
    if (u32 out = u32(ctx.r[5])) st64(base, out, 0);
    ctx.r[3] = CELL_OK;
}
// cellSail*AdapterGetFormat(adapter, format*): only called for a frame; nothing to report.

// Futures: {u32 set, s32 result} in the guest's CellSailFuture.
void cellSailFutureInitialize(PPUContext& ctx, u8* base) {
    if (u32 f = u32(ctx.r[3])) { st32(base, f, 0); st32(base, f + 4, 0); }
    ctx.r[3] = CELL_OK;
}
// cellSailFutureSet(future, s32 result)
void cellSailFutureSet(PPUContext& ctx, u8* base) {
    const u32 f = u32(ctx.r[3]);
    if (!f) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
    st32(base, f + 4, u32(ctx.r[4]));
    st32(base, f, 1);
    ctx.r[3] = CELL_OK;
}
// cellSailFutureGet(future, u64 timeout, s32* pResult): results are set inside the call that started them.
void cellSailFutureGet(PPUContext& ctx, u8* base) {
    const u32 f = u32(ctx.r[3]), out = u32(ctx.r[5]);
    if (!f) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_ARG; return; }
    if (!ld32(base, f)) {
        static bool warned = false;
        if (!warned) { warned = true; log(Log::Warn, "cellSailFutureGet(%08X): not set (a call this player does not complete)", f); }
        ctx.r[3] = CELL_SAIL_ERROR_INVALID_STATE;
        return;
    }
    if (out) st32(base, out, ld32(base, f + 4));
    ctx.r[3] = CELL_OK;
}

// cellPamfReaderGetNumberOfSpecificStreams(reader, streamType): one stream of each kind in the empty session.
void cellPamfReaderGetNumberOfSpecificStreams(PPUContext& ctx, u8*) { ctx.r[3] = 1; }

} // namespace

void register_cell_sail() {
    const char* m = "cellSail";
    register_import(m, "cellSailPlayerInitialize", cellSailPlayerInitialize);
    register_import(m, "cellSailPlayerFinalize", cellSailPlayerFinalize);
    register_import(m, "cellSailPlayerReplaceEventHandler", cellSailPlayerReplaceEventHandler);
    register_import(m, "cellSailPlayerBoot", cellSailPlayerBoot);
    register_import(m, "cellSailPlayerGetDescriptorCount", cellSailPlayerGetDescriptorCount);
    register_import(m, "cellSailPlayerCreateDescriptor", cellSailPlayerCreateDescriptor);
    register_import(m, "cellSailPlayerAddDescriptor", cellSailPlayerAddDescriptor);
    register_import(m, "cellSailPlayerDestroyDescriptor", cellSailPlayerDestroyDescriptor);
    register_import(m, "cellSailPlayerOpenStream", cellSailPlayerOpenStream);
    register_import(m, "cellSailPlayerStart", cellSailPlayerStart);
    register_import(m, "cellSailPlayerStop", cellSailPlayerStop);
    register_import(m, "cellSailDescriptorGetStreamType", cellSailDescriptorGetStreamType);
    register_import(m, "cellSailDescriptorCreateDatabase", cellSailDescriptorCreateDatabase);
    register_import(m, "cellSailSoundAdapterGetFrame", sound_get_frame);
    register_import(m, "cellSailGraphicsAdapterGetFrame", graphics_get_frame);
    register_import(m, "cellSailSoundAdapterPtsToTimePosition", pts_to_time);
    register_import(m, "cellSailGraphicsAdapterPtsToTimePosition", pts_to_time);
    register_import(m, "cellSailSoundAdapterGetFormat", sound_get_format);
    register_import(m, "cellSailPlayerSetSoundAdapter", cellSailPlayerSetSoundAdapter);
    register_import(m, "cellSailGraphicsAdapterGetFormat", graphics_get_format);
    register_import(m, "cellSailPlayerSetPaused", cellSailPlayerSetPaused);
    register_import(m, "cellSailPlayerSetGraphicsAdapter", cellSailPlayerSetGraphicsAdapter);
    register_import(m, "cellSailGraphicsAdapterInitialize", cellSailGraphicsAdapterInitialize);
    register_import(m, "cellSailGraphicsAdapterFinalize", cellSailGraphicsAdapterFinalize);
    register_import(m, "cellSailFutureInitialize", cellSailFutureInitialize);
    register_import(m, "cellSailFutureFinalize", sail_ok);
    register_import(m, "cellSailFutureSet", cellSailFutureSet);
    register_import(m, "cellSailFutureGet", cellSailFutureGet);
    for (const char* n : {"cellSailMemAllocatorInitialize",
                          "cellSailSoundAdapterInitialize", "cellSailSoundAdapterFinalize",
                          "cellSailSoundAdapterUpdateAvSync",
                          "cellSailGraphicsAdapterSetPreferredFormat", "cellSailGraphicsAdapterUpdateAvSync",
                          "cellSailDescriptorSetAutoSelection", "cellSailDescriptorOpen", "cellSailDescriptorSetEs",
                          "cellSailDescriptorDestroyDatabase"})
        register_import(m, n, sail_ok);
    // The MP4 / AVI database calls of the game's other two container branches (0x5783A454, 0xC2D90EC9, 0xDDEBD2A5:
    // unnamed) stay unimplemented: the stream type reported is PAMF.

    const char* p = "cellPamf";
    register_import(p, "cellPamfReaderGetNumberOfSpecificStreams", cellPamfReaderGetNumberOfSpecificStreams);
    register_import(p, "cellPamfReaderSetStreamWithTypeAndIndex", sail_ok);
}

} // namespace rfom::hle
