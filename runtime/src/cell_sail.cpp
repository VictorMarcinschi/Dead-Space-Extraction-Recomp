// cellSail: Sony's media player framework (player, descriptors, sound / graphics adapters, futures).
// Dead Space Extraction (NPEB00347, EngineX) plays its two PAMF movies (DATA_DSE/VG.PAM, OUTRO.PAM)
// through it; 41 imports, the SDK sample player's shape.
//
// This is a player with no decoders: every stream is accepted and "plays" as an empty session. The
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
#include <rfom/lv2.hpp>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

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

struct Player {
    u32 handler = 0, arg = 0;  // CellSailPlayerFuncNotified (OPD), its argument
    u32 state = 0;
    u32 descriptors = 0;
    std::string uri;
};
std::mutex g_mutex;
std::map<u32, Player> g_players;  // by the guest CellSailPlayer address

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
    log(Log::Info, "cellSailPlayerInitialize(%08X): handler %08X arg %08X (no decoders: movies play as empty sessions)", player,
        u32(ctx.r[6]), u32(ctx.r[7]));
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
    log(Log::Info, "cellSailPlayerCreateDescriptor(%08X): type %u, \"%s\" (not decoded: plays as an empty session)", player,
        u32(ctx.r[4]), uri.c_str());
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
// cellSailPlayerStart(player, CellSailStartCommand*, u64 userParam): the empty session ends at once.
void cellSailPlayerStart(PPUContext& ctx, u8*) {
    const u32 player = u32(ctx.r[3]);
    const u64 user = ctx.r[5];
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_players.find(player);
        if (it != g_players.end()) log(Log::Info, "cellSailPlayerStart(%08X): \"%s\" ends at once (no decoders)", player, it->second.uri.c_str());
    }
    notify(ctx, player, kEvCallCompleted, kCallStart, 0, user);
    notify(ctx, player, kEvStateChanged, 0, kStateRunning, 0);
    notify(ctx, player, kEvSessionFinished, 0, 0, 0);
    notify(ctx, player, kEvStateChanged, 0, kStateRunning, 0);
    ctx.r[3] = CELL_OK;
}
// cellSailPlayerStop(player, u64 userParam)
void cellSailPlayerStop(PPUContext& ctx, u8*) {
    const u32 player = u32(ctx.r[3]);
    const u64 user = ctx.r[4];
    notify(ctx, player, kEvCallCompleted, kCallStop, 0, user);
    notify(ctx, player, kEvStateChanged, 0, kStateOpened, 0);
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
// tag, status, u64 pts}): no frame.
void sound_get_frame(PPUContext& ctx, u8* base) {
    if (u32 info = u32(ctx.r[5])) std::memset(base + info, 0, 24);
    ctx.r[3] = CELL_OK;
}
void graphics_get_frame(PPUContext& ctx, u8* base) {
    if (u32 info = u32(ctx.r[4])) std::memset(base + info, 0, 24);
    ctx.r[3] = CELL_OK;
}
// cellSail*AdapterPtsToTimePosition(adapter, u64 pts, u64* pTimePos)
void pts_to_time(PPUContext& ctx, u8* base) {
    if (u32 out = u32(ctx.r[5])) st64(base, out, 0);
    ctx.r[3] = CELL_OK;
}
// cellSail*AdapterGetFormat(adapter, format*): only called for a frame; nothing to report.
void adapter_invalid_state(PPUContext& ctx, u8*) { ctx.r[3] = CELL_SAIL_ERROR_INVALID_STATE; }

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
    register_import(m, "cellSailSoundAdapterGetFormat", adapter_invalid_state);
    register_import(m, "cellSailGraphicsAdapterGetFormat", adapter_invalid_state);
    register_import(m, "cellSailFutureInitialize", cellSailFutureInitialize);
    register_import(m, "cellSailFutureFinalize", sail_ok);
    register_import(m, "cellSailFutureSet", cellSailFutureSet);
    register_import(m, "cellSailFutureGet", cellSailFutureGet);
    for (const char* n : {"cellSailMemAllocatorInitialize", "cellSailPlayerSetSoundAdapter", "cellSailPlayerSetGraphicsAdapter",
                          "cellSailPlayerSetPaused", "cellSailSoundAdapterInitialize", "cellSailSoundAdapterFinalize",
                          "cellSailSoundAdapterUpdateAvSync", "cellSailGraphicsAdapterInitialize", "cellSailGraphicsAdapterFinalize",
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
