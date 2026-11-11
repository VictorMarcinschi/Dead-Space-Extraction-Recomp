// sceNp: PlayStation Network. The emulated console is never signed in: the manager
// reports SCE_NP_MANAGER_STATUS_OFFLINE, there is no NP ID or ticket, and NP Basic
// (presence/messages) has no events. Registration calls keep their state so the
// game sees consistent error codes (not initialised / not registered).
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 SCE_NP_ERROR_NOT_INITIALIZED = 0x8002AA01, SCE_NP_ERROR_ALREADY_INITIALIZED = 0x8002AA02,
              SCE_NP_ERROR_INVALID_ARGUMENT = 0x8002AA03, SCE_NP_ERROR_INVALID_STATE = 0x8002AA0A,
              SCE_NP_ERROR_OFFLINE = 0x8002AA0C, SCE_NP_ERROR_INSUFFICIENT_BUFFER = 0x8002AA0F;
constexpr u32 SCE_NP_BASIC_ERROR_NOT_INITIALIZED = 0x8002A662, SCE_NP_BASIC_ERROR_INVALID_ARGUMENT = 0x8002A665,
              SCE_NP_BASIC_ERROR_NO_EVENT = 0x8002A66A, SCE_NP_BASIC_ERROR_EXCEEDS_MAX = 0x8002A66B,
              SCE_NP_BASIC_ERROR_NOT_REGISTERED = 0x8002A66D;
constexpr u32 SCE_NP_AUTH_EINVALID_ARGUMENT = 0x8002A015;
constexpr s32 SCE_NP_MANAGER_STATUS_OFFLINE = -1;
constexpr u32 kMinPoolSize = 128 * 1024, kMaxPresenceSize = 128, kCookieMaxSize = 1024;

std::mutex g_mutex;
bool g_init = false, g_basic_registered = false;
u32 g_manager_cb = 0, g_manager_cb_arg = 0;

// sceNpInit(poolsize, poolptr)
void sceNpInit(PPUContext& ctx, u8*) {
    u32 size = u32(ctx.r[3]), pool = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_init) { ctx.r[3] = SCE_NP_ERROR_ALREADY_INITIALIZED; return; }
    if (!size || !pool) { ctx.r[3] = SCE_NP_ERROR_INVALID_ARGUMENT; return; }
    if (size < kMinPoolSize) { ctx.r[3] = SCE_NP_ERROR_INSUFFICIENT_BUFFER; return; }
    g_init = true;
    log(Log::Info, "sceNpInit: pool %08X+0x%X (console is offline: no PSN sign-in)", pool, size);
    ctx.r[3] = CELL_OK;
}
void sceNpTerm(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    g_init = g_basic_registered = false;
    g_manager_cb = g_manager_cb_arg = 0;
    ctx.r[3] = CELL_OK;
}

// --- Manager -----------------------------------------------------------------------------
// sceNpManagerRegisterCallback(callback(event, result, arg), arg): stored; never called,
// as an offline console has no sign-in or ticket events.
void sceNpManagerRegisterCallback(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    if (!ctx.r[3]) { ctx.r[3] = SCE_NP_ERROR_INVALID_ARGUMENT; return; }
    g_manager_cb = u32(ctx.r[3]);
    g_manager_cb_arg = u32(ctx.r[4]);
    ctx.r[3] = CELL_OK;
}
void sceNpManagerUnregisterCallback(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    g_manager_cb = 0;
    ctx.r[3] = CELL_OK;
}
// sceNpManagerGetStatus(s32* status)
void sceNpManagerGetStatus(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    if (!out) { ctx.r[3] = SCE_NP_ERROR_INVALID_ARGUMENT; return; }
    st32(base, out, u32(SCE_NP_MANAGER_STATUS_OFFLINE));
    ctx.r[3] = CELL_OK;
}
// sceNpManagerGetNpId(SceNpId*)
void sceNpManagerGetNpId(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    if (!ctx.r[3]) { ctx.r[3] = SCE_NP_ERROR_INVALID_ARGUMENT; return; }
    ctx.r[3] = SCE_NP_ERROR_OFFLINE;
}
// sceNpManagerRequestTicket(npId, serviceId, cookie, cookieSize, entitlementId, consumedCount)
void sceNpManagerRequestTicket(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    if (!ctx.r[3] || !ctx.r[4] || u32(ctx.r[6]) > kCookieMaxSize) { ctx.r[3] = SCE_NP_AUTH_EINVALID_ARGUMENT; return; }
    ctx.r[3] = SCE_NP_ERROR_OFFLINE;
}
// sceNpManagerGetTicket(buffer, size_t* bufferSize): there is no ticket (size 0)
void sceNpManagerGetTicket(PPUContext& ctx, u8* base) {
    u32 size = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    if (!size) { ctx.r[3] = SCE_NP_ERROR_INVALID_ARGUMENT; return; }
    st32(base, size, 0);
    ctx.r[3] = CELL_OK;
}
// sceNpManagerGetTicketParam(paramId, param*)
void sceNpManagerGetTicketParam(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_ERROR_NOT_INITIALIZED; return; }
    if (!ctx.r[4]) { ctx.r[3] = SCE_NP_ERROR_INVALID_ARGUMENT; return; }
    ctx.r[3] = SCE_NP_ERROR_INVALID_STATE;  // no ticket
}

// --- Basic (presence, messages) ------------------------------------------------------------
// sceNpBasicRegisterHandler(context, handler, arg)
void sceNpBasicRegisterHandler(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_INITIALIZED; return; }
    if (g_basic_registered) { ctx.r[3] = SCE_NP_BASIC_ERROR_EXCEEDS_MAX; return; }
    if (!ctx.r[3] || !ctx.r[4]) { ctx.r[3] = SCE_NP_BASIC_ERROR_INVALID_ARGUMENT; return; }
    g_basic_registered = true;
    ctx.r[3] = CELL_OK;
}
void sceNpBasicUnregisterHandler(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_INITIALIZED; return; }
    if (!g_basic_registered) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_REGISTERED; return; }
    g_basic_registered = false;
    ctx.r[3] = CELL_OK;
}
// sceNpBasicSetPresence(data, size): accepted and dropped
void sceNpBasicSetPresence(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_INITIALIZED; return; }
    if (!g_basic_registered) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_REGISTERED; return; }
    if (u32(ctx.r[4]) > kMaxPresenceSize || (!ctx.r[3] && ctx.r[4])) { ctx.r[3] = SCE_NP_BASIC_ERROR_INVALID_ARGUMENT; return; }
    ctx.r[3] = CELL_OK;
}
// sceNpBasicGetEvent(event*, from*, data*, size*)
void sceNpBasicGetEvent(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_INITIALIZED; return; }
    if (!g_basic_registered) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_REGISTERED; return; }
    if (!ctx.r[3] || !ctx.r[4] || !ctx.r[5] || !ctx.r[6]) { ctx.r[3] = SCE_NP_BASIC_ERROR_INVALID_ARGUMENT; return; }
    ctx.r[3] = SCE_NP_BASIC_ERROR_NO_EVENT;
}
// sceNpBasicGetMessageEntryCount(type, u32* count), GetFriendListEntryCount(u32* count),
// GetBlockListEntryCount(u32* count): offline lists are empty. `arg` is the count pointer's register.
template <int arg> void np_basic_count(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[arg]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_init) { ctx.r[3] = SCE_NP_BASIC_ERROR_NOT_INITIALIZED; return; }
    if (!out) { ctx.r[3] = SCE_NP_BASIC_ERROR_INVALID_ARGUMENT; return; }
    st32(base, out, 0);
    ctx.r[3] = CELL_OK;
}
// Entry lookups by index on an empty list.
void np_basic_no_entry(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_init ? SCE_NP_BASIC_ERROR_INVALID_ARGUMENT : SCE_NP_BASIC_ERROR_NOT_INITIALIZED;
}
// Anything that needs PSN (sub sign-in, tickets, avatar URLs, messages, friends, players history).
void np_offline(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_init ? SCE_NP_ERROR_OFFLINE : SCE_NP_ERROR_NOT_INITIALIZED;
}
void np_ok(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

// sceNpUtilCmpNpId(const SceNpId* id1, const SceNpId* id2): 0 when the online ids (handle data,
// 16 bytes + terminator) match. Offline the only ids are the game's own empty ones.
constexpr u32 SCE_NP_UTIL_ERROR_INVALID_ARGUMENT = 0x8002AB01, SCE_NP_UTIL_ERROR_NOT_MATCH = 0x8002AB15;
void sceNpUtilCmpNpId(PPUContext& ctx, u8* base) {
    u32 a = u32(ctx.r[3]), b = u32(ctx.r[4]);
    if (!a || !b) { ctx.r[3] = SCE_NP_UTIL_ERROR_INVALID_ARGUMENT; return; }
    ctx.r[3] = std::memcmp(base + a, base + b, 17) == 0 ? CELL_OK : SCE_NP_UTIL_ERROR_NOT_MATCH;
}

// sceNpDrmIsAvailable2(const SceNpDrmKey* k_licensee, const char* path): an NPDRM (EDATA) file is
// usable. There are no NP licenses here: files that exist (the disc's own data) are usable, others
// report "license not found".
constexpr u32 SCE_NP_DRM_ERROR_LICENSE_NOT_FOUND = 0x80029521;
void sceNpDrmIsAvailable2(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[4]);
    std::string path = p ? std::string(reinterpret_cast<const char*>(base + p), strnlen(reinterpret_cast<const char*>(base + p), 1024)) : "";
    auto host = fs_host_path(path);
    std::error_code ec;
    bool exists = host && std::filesystem::exists(*host, ec);
    log(Log::Info, "sceNpDrmIsAvailable2(\"%s\"): %s", path.c_str(), exists ? "available" : "no license (file not found)");
    ctx.r[3] = exists ? CELL_OK : SCE_NP_DRM_ERROR_LICENSE_NOT_FOUND;
}

} // namespace

void register_sce_np() {
    const char* m = "sceNp";
    register_import(m, "sceNpInit", sceNpInit);
    register_import(m, "sceNpTerm", sceNpTerm);
    register_import(m, "sceNpManagerRegisterCallback", sceNpManagerRegisterCallback);
    register_import(m, "sceNpManagerUnregisterCallback", sceNpManagerUnregisterCallback);
    register_import(m, "sceNpManagerGetStatus", sceNpManagerGetStatus);
    register_import(m, "sceNpManagerGetNpId", sceNpManagerGetNpId);
    register_import(m, "sceNpManagerRequestTicket", sceNpManagerRequestTicket);
    register_import(m, "sceNpManagerGetTicket", sceNpManagerGetTicket);
    register_import(m, "sceNpManagerGetTicketParam", sceNpManagerGetTicketParam);
    register_import(m, "sceNpBasicRegisterHandler", sceNpBasicRegisterHandler);
    register_import(m, "sceNpBasicUnregisterHandler", sceNpBasicUnregisterHandler);
    register_import(m, "sceNpBasicSetPresence", sceNpBasicSetPresence);
    register_import(m, "sceNpBasicGetEvent", sceNpBasicGetEvent);
    // R3 (2026-10-29)
    register_import(m, "sceNpBasicRegisterContextSensitiveHandler", sceNpBasicRegisterHandler);
    register_import(m, "sceNpBasicGetMessageEntryCount", np_basic_count<4>);
    register_import(m, "sceNpBasicGetFriendListEntryCount", np_basic_count<3>);
    register_import(m, "sceNpBasicGetBlockListEntryCount", np_basic_count<3>);
    register_import(m, "sceNpBasicGetFriendPresenceByIndex", np_basic_no_entry);
    register_import(m, "sceNpBasicGetBlockListEntry", np_basic_no_entry);
    for (const char* n : {"sceNpManagerSubSignin", "sceNpManagerSubSignout", "sceNpManagerRequestTicket2",
                          "sceNpManagerGetAvatarUrl", "sceNpBasicAddFriend", "sceNpBasicAddBlockListEntry",
                          "sceNpBasicSendMessage", "sceNpBasicSendMessageGui", "sceNpBasicAddPlayersHistoryAsync",
                          "sceNpBasicRecvMessageCustom", "sceNpBasicRecvMessageAttachmentLoad"})
        register_import(m, n, np_offline);
    register_import(m, "sceNpBasicAbortGui", np_ok);
    register_import(m, "sceNpLookupInit", np_ok);
    register_import(m, "sceNpLookupTerm", np_ok);
    register_import(m, "sceNpUtilCmpNpId", sceNpUtilCmpNpId);
    register_import(m, "sceNpDrmIsAvailable2", sceNpDrmIsAvailable2);
    register_import(m, "sceNpDrmIsAvailable", sceNpDrmIsAvailable2);  // same arguments (Dead Space Extraction: VALID.EDAT)
}

} // namespace rfom::hle
