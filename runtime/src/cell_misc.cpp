// Small system libraries Resistance 2 imports: cellRtc (clock), cellUserInfo (the console's one
// user), cellSysCache, and the "not available" stubs for the libraries outside the project's
// scope (sceNpTrophy, sys_net): CLAUDE.md "Scope" — single-player only.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <chrono>
#include <thread>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace rfom::hle {

namespace {

using namespace lv2;

// --- cellRtc ----------------------------------------------------------------------------------
// CellRtcTick: u64 microseconds since 0001-01-01 00:00:00 UTC.
// CellRtcDateTime: u16 year, month, day, hour, minute, second; u32 microsecond (16 bytes).
constexpr u32 CELL_RTC_ERROR_INVALID_POINTER = 0x80010601, CELL_RTC_ERROR_INVALID_VALUE = 0x80010602,
              CELL_RTC_ERROR_INVALID_ARG = 0x80010603;
constexpr s64 kUnixEpochUs = 62135596800ll * 1000000ll;  // 0001-01-01 -> 1970-01-01

s64 days_from_civil(s64 y, u32 m, u32 d) {  // Howard Hinnant's algorithm
    y -= m <= 2;
    const s64 era = (y >= 0 ? y : y - 399) / 400;
    const u32 yoe = u32(y - era * 400);
    const u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + s64(doe) - 719468;
}
void civil_from_days(s64 z, s64& y, u32& m, u32& d) {
    z += 719468;
    const s64 era = (z >= 0 ? z : z - 146096) / 146097;
    const u32 doe = u32(z - era * 146097);
    const u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = s64(yoe) + era * 400;
    const u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const u32 mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
}

u64 now_tick() {
    using namespace std::chrono;
    return u64(duration_cast<microseconds>(system_clock::now().time_since_epoch()).count() + kUnixEpochUs);
}
s64 local_offset_seconds() {
    std::time_t t = std::time(nullptr);
    std::tm lt{}, gt{};
    localtime_s(&lt, &t);
    gmtime_s(&gt, &t);
    return s64(std::mktime(&lt)) - s64(std::mktime(&gt)) + (lt.tm_isdst > 0 ? 3600 : 0) * 0;  // mktime treats both as local
}
void tick_to_datetime(u8* base, u32 dt, u64 tick) {
    s64 days = s64(tick / 86400000000ull) - 62135596800ll / 86400;  // days since 1970
    u64 rem = tick % 86400000000ull;
    s64 y; u32 m, d;
    civil_from_days(days, y, m, d);
    write_be16(base + dt, u16(y));
    write_be16(base + dt + 2, u16(m));
    write_be16(base + dt + 4, u16(d));
    write_be16(base + dt + 6, u16(rem / 3600000000ull));
    write_be16(base + dt + 8, u16(rem / 60000000ull % 60));
    write_be16(base + dt + 10, u16(rem / 1000000ull % 60));
    write_be32(base + dt + 12, u32(rem % 1000000ull));
}

void cellRtcGetCurrentTick(PPUContext& ctx, u8* base) {  // (CellRtcTick* tick)
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    write_be64(base + p, now_tick());
    ctx.r[3] = CELL_OK;
}
void cellRtcGetCurrentClock(PPUContext& ctx, u8* base) {  // (CellRtcDateTime* clock, s32 timezone minutes)
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    tick_to_datetime(base, p, now_tick() + u64(s64(s32(ctx.r[4])) * 60 * 1000000));
    ctx.r[3] = CELL_OK;
}
void cellRtcGetCurrentClockLocalTime(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    tick_to_datetime(base, p, now_tick() + u64(local_offset_seconds() * 1000000));
    ctx.r[3] = CELL_OK;
}
void cellRtcSetTick(PPUContext& ctx, u8* base) {  // (CellRtcDateTime* dt, const CellRtcTick* tick): dt = tick
    u32 dt = u32(ctx.r[3]), tick = u32(ctx.r[4]);
    if (!dt || !tick) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    tick_to_datetime(base, dt, read_be64(base + tick));
    ctx.r[3] = CELL_OK;
}
void cellRtcGetTick(PPUContext& ctx, u8* base) {  // (const CellRtcDateTime* dt, CellRtcTick* tick)
    u32 dt = u32(ctx.r[3]), tick = u32(ctx.r[4]);
    if (!dt || !tick) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    u32 y = read_be16(base + dt), m = read_be16(base + dt + 2), d = read_be16(base + dt + 4);
    if (m < 1 || m > 12 || d < 1 || d > 31) { ctx.r[3] = CELL_RTC_ERROR_INVALID_VALUE; return; }
    s64 days = days_from_civil(y, m, d) + 62135596800ll / 86400;
    u64 t = u64(days) * 86400000000ull + u64(read_be16(base + dt + 6)) * 3600000000ull + u64(read_be16(base + dt + 8)) * 60000000ull +
            u64(read_be16(base + dt + 10)) * 1000000ull + read_be32(base + dt + 12);
    write_be64(base + tick, t);
    ctx.r[3] = CELL_OK;
}
void cellRtcConvertUtcToLocalTime(PPUContext& ctx, u8* base) {  // (const CellRtcTick* utc, CellRtcTick* local)
    u32 utc = u32(ctx.r[3]), local = u32(ctx.r[4]);
    if (!utc || !local) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    write_be64(base + local, read_be64(base + utc) + u64(local_offset_seconds() * 1000000));
    ctx.r[3] = CELL_OK;
}
void cellRtcConvertLocalTimeToUtc(PPUContext& ctx, u8* base) {
    u32 local = u32(ctx.r[3]), utc = u32(ctx.r[4]);
    if (!utc || !local) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    write_be64(base + utc, read_be64(base + local) - u64(local_offset_seconds() * 1000000));
    ctx.r[3] = CELL_OK;
}
void cellRtcGetDosTime(PPUContext& ctx, u8* base) {  // (const CellRtcDateTime* dt, u32* dosTime)
    u32 dt = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!dt || !out) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    u32 y = read_be16(base + dt), m = read_be16(base + dt + 2), d = read_be16(base + dt + 4), h = read_be16(base + dt + 6),
        mi = read_be16(base + dt + 8), s = read_be16(base + dt + 10);
    if (y < 1980) { st32(base, out, 0); ctx.r[3] = CELL_RTC_ERROR_INVALID_VALUE; return; }
    st32(base, out, ((y - 1980) << 25) | (m << 21) | (d << 16) | (h << 11) | (mi << 5) | (s >> 1));
    ctx.r[3] = CELL_OK;
}
void cellRtcGetTime_t(PPUContext& ctx, u8* base) {  // (const CellRtcDateTime* dt, s64* time)
    u32 dt = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!dt || !out) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    u32 y = read_be16(base + dt), m = read_be16(base + dt + 2), d = read_be16(base + dt + 4);
    s64 t = days_from_civil(y, m, d) * 86400 + read_be16(base + dt + 6) * 3600 + read_be16(base + dt + 8) * 60 + read_be16(base + dt + 10);
    write_be64(base + out, u64(t));
    ctx.r[3] = CELL_OK;
}
void cellRtcTickAddTicks(PPUContext& ctx, u8* base) {  // (CellRtcTick* out, const CellRtcTick* in, s64 add)
    u32 out = u32(ctx.r[3]), in = u32(ctx.r[4]);
    if (!out || !in) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    write_be64(base + out, read_be64(base + in) + ctx.r[5]);
    ctx.r[3] = CELL_OK;
}
void cellRtcTickAddSeconds(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]), in = u32(ctx.r[4]);
    if (!out || !in) { ctx.r[3] = CELL_RTC_ERROR_INVALID_POINTER; return; }
    write_be64(base + out, read_be64(base + in) + u64(s64(ctx.r[5]) * 1000000));
    ctx.r[3] = CELL_OK;
}

// --- cellUserInfo -----------------------------------------------------------------------------
// One user, id 1, named after the Windows account (ASCII only) or "Player".
constexpr u32 CELL_USERINFO_ERROR_PARAM = 0x8002C302, CELL_USERINFO_ERROR_NOUSER = 0x8002C303, CELL_USERINFO_ERROR_BUSY = 0x8002C304;
constexpr u32 kUserId = 1;
std::string user_name() {
    const char* u = std::getenv("USERNAME");
    std::string s = u ? u : "";
    for (char& c : s) if (c < 0x20 || c > 0x7E) c = '_';
    if (s.empty() || s.size() > 16) s = "Player";
    return s;
}
void cellUserInfoGetStat(PPUContext& ctx, u8* base) {  // (userId (0 = current), CellUserInfoUserStat* {u32 id; char name[64]})
    u32 id = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!out) { ctx.r[3] = CELL_USERINFO_ERROR_PARAM; return; }
    if (id != 0 && id != kUserId) { ctx.r[3] = CELL_USERINFO_ERROR_NOUSER; return; }
    std::memset(base + out, 0, 68);
    st32(base, out, kUserId);
    std::string n = user_name();
    std::memcpy(base + out + 4, n.c_str(), n.size());
    log(Log::Info, "cellUserInfoGetStat(%u): user %u \"%s\"", id, kUserId, n.c_str());
    ctx.r[3] = CELL_OK;
}
void cellUserInfoGetList(PPUContext& ctx, u8* base) {  // (u32* listNum, CellUserInfoUserList* {u32 userId[16]}, u32* currentUserId)
    u32 num = u32(ctx.r[3]), list = u32(ctx.r[4]), cur = u32(ctx.r[5]);
    if (num) st32(base, num, 1);
    if (list) { std::memset(base + list, 0, 64); st32(base, list, kUserId); }
    if (cur) st32(base, cur, kUserId);
    ctx.r[3] = CELL_OK;
}
// cellUserInfoSelectUser_SetList / _ListType: a user-selection dialog; the one user is chosen at once
// (callback(result, selected user id, userdata)).
void cellUserInfoSelectUser_SetList(PPUContext& ctx, u8* base) {  // (setList, funcSelect, container, userdata)
    u32 func = u32(ctx.r[4]), userdata = u32(ctx.r[6]);
    if (!func) { ctx.r[3] = CELL_USERINFO_ERROR_PARAM; return; }
    log(Log::Info, "cellUserInfoSelectUser_SetList: selecting user %u without a dialog", kUserId);
    ctx.r[3] = CELL_OK;
    call_guest_callback(ctx, func, {0 /* CELL_USERINFO_RET_OK */, kUserId, userdata});
    (void)base;
}

// --- cellSysCache ---------------------------------------------------------------------------------
void cellSysCacheClear(PPUContext& ctx, u8*) {
    log(Log::Info, "cellSysCacheClear: nothing to clear (the cache directory stays)");
    ctx.r[3] = CELL_OK;
}

// --- sceNpTrophy: an installed, empty trophy set --------------------------------------------------
// Trophies are out of scope, but the library must *succeed*: R2's InitTrophyThread (sub_0022A3A4)
// records "trophies initialised" / "trophies working" in its save manager (+0x660 / +0x664), and the
// front end's ShouldCreateGameData is `isNewData || (initialised && !working)` — with a failing
// library the game re-runs the whole initial setup on every boot (and a real PS3 would then quit
// through cellGameDataExitBroken). So: contexts and handles are accepted, the status callback
// reports INSTALLED, and every query returns an empty, all-locked trophy set. Nothing is persisted.
constexpr u32 SCE_NP_TROPHY_STATUS_INSTALLED = 2;
constexpr u32 kTrophyContext = 1, kTrophyHandle = 1;

void guest_zero(u8* base, u32 addr, size_t n) { if (addr) std::memset(base + addr, 0, n); }

void sceNpTrophyInit(PPUContext& ctx, u8*) {
    log(Log::Info, "sceNpTrophyInit: trophies report as installed; unlocks are not recorded (single-player scope)");
    ctx.r[3] = CELL_OK;
}
void sceNpTrophyTerm(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
void sceNpTrophyOk(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
// sceNpTrophyCreateContext(u32* context, const SceNpCommunicationId*, const SceNpCommunicationSignature*, u64 options)
void sceNpTrophyCreateContext(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = 0x80022906 /* SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT */; return; }
    st32(base, p, kTrophyContext);
    ctx.r[3] = CELL_OK;
}
void sceNpTrophyCreateHandle(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = 0x80022906; return; }
    st32(base, p, kTrophyHandle);
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyRegisterContext(context, handle, SceNpTrophyStatusCallback, void* arg, u64 options):
// callback(context, status, completed, total, arg)
void sceNpTrophyRegisterContext(PPUContext& ctx, u8*) {
    u32 context = u32(ctx.r[3]), callback = u32(ctx.r[5]), arg = u32(ctx.r[6]);
    if (callback) call_guest_callback(ctx, callback, {context, SCE_NP_TROPHY_STATUS_INSTALLED, 0, 0, arg});
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyGetGameInfo(context, handle, SceNpTrophyGameDetails* (1176 bytes), SceNpTrophyGameData* (20 bytes))
void sceNpTrophyGetGameInfo(PPUContext& ctx, u8* base) {
    guest_zero(base, u32(ctx.r[5]), 1176);
    guest_zero(base, u32(ctx.r[6]), 20);
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyGetTrophyInfo(context, handle, trophyId, SceNpTrophyDetails* (1164 bytes), SceNpTrophyData* (16 bytes))
void sceNpTrophyGetTrophyInfo(PPUContext& ctx, u8* base) {
    u32 details = u32(ctx.r[6]), data = u32(ctx.r[7]);
    guest_zero(base, details, 1164);
    guest_zero(base, data, 16);
    if (details) st32(base, details, u32(ctx.r[5]));
    if (data) st32(base, data + 8, u32(ctx.r[5]));
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyUnlockTrophy(context, handle, trophyId, s32* platinumId)
void sceNpTrophyUnlockTrophy(PPUContext& ctx, u8* base) {
    log(Log::Info, "sceNpTrophyUnlockTrophy: trophy %d (not recorded)", s32(ctx.r[5]));
    if (ctx.r[6]) st32(base, u32(ctx.r[6]), 0xFFFFFFFF);  // SCE_NP_TROPHY_INVALID_TROPHY_ID: no platinum
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyGetRequiredDiskSpace(context, handle, u64* reqspace, u64 options)
void sceNpTrophyGetRequiredDiskSpace(PPUContext& ctx, u8* base) {
    if (ctx.r[5]) st64(base, u32(ctx.r[5]), 0);
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyGetTrophyUnlockState(context, handle, SceNpTrophyFlagArray* (16 bytes), u32* count)
void sceNpTrophyGetTrophyUnlockState(PPUContext& ctx, u8* base) {
    guest_zero(base, u32(ctx.r[5]), 16);
    if (ctx.r[6]) st32(base, u32(ctx.r[6]), 0);
    ctx.r[3] = CELL_OK;
}
// sceNpTrophyGetGameProgress(context, handle, s32* percentage)
void sceNpTrophyGetGameProgress(PPUContext& ctx, u8* base) {
    if (ctx.r[5]) st32(base, u32(ctx.r[5]), 0);
    ctx.r[3] = CELL_OK;
}

// --- sys_net / cellHttp: the network stack is never brought up ----------------------------------
void sys_net_free_thread_context(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
// cellHttpClientPollConnections(client, u64 usec): R2's HttpRecvThread calls it in a loop with an
// infinite timeout; the default "unimplemented" return made the thread spin on a whole core
// (profile 2026-10-26). Waits the requested time (forever = 1 s slices, so the process can still
// exit) and reports nothing to do.
void cellHttpClientPollConnections(PPUContext& ctx, u8*) {
    u64 usec = ctx.r[4];
    std::this_thread::sleep_for(std::chrono::microseconds(std::min<u64>(usec ? usec : 1000000, 1000000)));
    ctx.r[3] = CELL_OK;
}


// --- cellL10n (Dead Space Extraction, 2026-11-11: save-data titles) ------------------------------------
// l10n_get_converter(src code, dst code) -> converter id; l10n_convert_str(cd, src, u32* src_len, dst,
// u32* dst_len); UCS2stoUTF8s(const u16* src, u32* src_len, u8* dst, u32* dst_len). Lengths are in code
// units; *dst_len is the capacity on entry and the units written on return (dst NULL: the units needed).
// Supported: UTF-8, UTF-16 / UCS-2 (big-endian, as in guest memory), ISO-8859-1. Results: 0 ConversionOK,
// 1 SRCIllegal, 2 DSTExhausted, 1045 ConverterUnknown.
constexpr u32 L10N_UTF8 = 0, L10N_UTF16 = 1, L10N_UCS2 = 3, L10N_ISO_8859_1 = 5;
constexpr u32 kL10nOk = 0, kL10nSrcIllegal = 1, kL10nDstExhausted = 2, kL10nConverterUnknown = 1045;
bool l10n_code_ok(u32 c) { return c == L10N_UTF8 || c == L10N_UTF16 || c == L10N_UCS2 || c == L10N_ISO_8859_1; }

u32 l10n_convert(u8* base, u32 src_code, u32 dst_code, u32 src, u32 psrc_len, u32 dst, u32 pdst_len) {
    if (!l10n_code_ok(src_code) || !l10n_code_ok(dst_code)) {
        static bool warned = false;
        if (!warned) { warned = true; log(Log::Warn, "cellL10n: conversion %u -> %u is not implemented", src_code, dst_code); }
        return kL10nConverterUnknown;
    }
    if (!src || !psrc_len || !pdst_len) return kL10nSrcIllegal;
    const u32 n = ld32(base, psrc_len);
    std::vector<u32> cps;
    for (u32 i = 0; i < n;) {
        if (src_code == L10N_UTF8) {
            const u8 b = base[src + i];
            u32 len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
            if (!len || i + len > n) return kL10nSrcIllegal;
            u32 cp = len == 1 ? b : b & (0xFF >> (len + 1));
            for (u32 k = 1; k < len; k++) {
                if ((base[src + i + k] & 0xC0) != 0x80) return kL10nSrcIllegal;
                cp = (cp << 6) | (base[src + i + k] & 0x3F);
            }
            cps.push_back(cp);
            i += len;
        } else if (src_code == L10N_ISO_8859_1) {
            cps.push_back(base[src + i++]);
        } else {
            u32 cp = read_be16(base + src + 2 * i++);
            if (src_code == L10N_UTF16 && cp >= 0xD800 && cp < 0xDC00 && i < n) {
                const u32 lo = read_be16(base + src + 2 * i);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i++; }
            }
            cps.push_back(cp);
        }
    }
    const u32 cap = dst ? ld32(base, pdst_len) : 0xFFFFFFFFu;
    u32 out = 0;
    bool full = false;
    auto put8 = [&](u32 v) { if (out < cap) { if (dst) base[dst + out] = u8(v); out++; } else full = true; };
    auto put16 = [&](u32 v) { if (out < cap) { if (dst) write_be16(base + dst + 2 * out, u16(v)); out++; } else full = true; };
    for (u32 cp : cps) {
        if (dst_code == L10N_UTF8) {
            const u32 need = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
            if (out + need > cap) { full = true; break; }
            if (need == 1) put8(cp);
            else if (need == 2) { put8(0xC0 | (cp >> 6)); put8(0x80 | (cp & 0x3F)); }
            else if (need == 3) { put8(0xE0 | (cp >> 12)); put8(0x80 | ((cp >> 6) & 0x3F)); put8(0x80 | (cp & 0x3F)); }
            else { put8(0xF0 | (cp >> 18)); put8(0x80 | ((cp >> 12) & 0x3F)); put8(0x80 | ((cp >> 6) & 0x3F)); put8(0x80 | (cp & 0x3F)); }
        } else if (dst_code == L10N_ISO_8859_1) {
            put8(cp < 0x100 ? cp : '?');
        } else if (cp >= 0x10000 && dst_code == L10N_UTF16) {
            if (out + 2 > cap) { full = true; break; }
            put16(0xD800 + ((cp - 0x10000) >> 10)); put16(0xDC00 + ((cp - 0x10000) & 0x3FF));
        } else {
            put16(cp < 0x10000 ? cp : '?');
        }
        if (full) break;
    }
    st32(base, pdst_len, out);
    return full ? kL10nDstExhausted : kL10nOk;
}
void l10n_get_converter(PPUContext& ctx, u8*) { ctx.r[3] = ((u32(ctx.r[3]) & 0xFFFF) << 16) | (u32(ctx.r[4]) & 0xFFFF); }
void l10n_convert_str(PPUContext& ctx, u8* base) {
    const u32 cd = u32(ctx.r[3]);
    ctx.r[3] = l10n_convert(base, cd >> 16, cd & 0xFFFF, u32(ctx.r[4]), u32(ctx.r[5]), u32(ctx.r[6]), u32(ctx.r[7]));
}
void UCS2stoUTF8s(PPUContext& ctx, u8* base) {
    ctx.r[3] = l10n_convert(base, L10N_UCS2, L10N_UTF8, u32(ctx.r[3]), u32(ctx.r[4]), u32(ctx.r[5]), u32(ctx.r[6]));
}
} // namespace

void register_cell_misc() {
    const char* m = "cellRtc";
    register_import(m, "cellRtcGetCurrentTick", cellRtcGetCurrentTick);
    register_import(m, "cellRtcGetCurrentClock", cellRtcGetCurrentClock);
    register_import(m, "cellRtcGetCurrentClockLocalTime", cellRtcGetCurrentClockLocalTime);
    register_import(m, "cellRtcSetTick", cellRtcSetTick);
    register_import(m, "cellRtcGetTick", cellRtcGetTick);
    register_import(m, "cellRtcConvertUtcToLocalTime", cellRtcConvertUtcToLocalTime);
    register_import(m, "cellRtcConvertLocalTimeToUtc", cellRtcConvertLocalTimeToUtc);
    register_import(m, "cellRtcGetDosTime", cellRtcGetDosTime);
    register_import(m, "cellRtcGetTime_t", cellRtcGetTime_t);
    register_import(m, "cellRtcTickAddTicks", cellRtcTickAddTicks);
    register_import(m, "cellRtcTickAddSeconds", cellRtcTickAddSeconds);
    m = "cellUserInfo";
    register_import(m, "cellUserInfoGetStat", cellUserInfoGetStat);
    register_import(m, "cellUserInfoGetList", cellUserInfoGetList);
    register_import(m, "cellUserInfoSelectUser_SetList", cellUserInfoSelectUser_SetList);
    register_import("cellSysutil", "cellSysCacheClear", cellSysCacheClear);
    m = "sceNpTrophy";
    register_import(m, "sceNpTrophyInit", sceNpTrophyInit);
    register_import(m, "sceNpTrophyTerm", sceNpTrophyTerm);
    register_import(m, "sceNpTrophyCreateContext", sceNpTrophyCreateContext);
    register_import(m, "sceNpTrophyCreateHandle", sceNpTrophyCreateHandle);
    register_import(m, "sceNpTrophyRegisterContext", sceNpTrophyRegisterContext);
    register_import(m, "sceNpTrophyGetGameInfo", sceNpTrophyGetGameInfo);
    register_import(m, "sceNpTrophyGetTrophyInfo", sceNpTrophyGetTrophyInfo);
    register_import(m, "sceNpTrophyUnlockTrophy", sceNpTrophyUnlockTrophy);
    register_import(m, "sceNpTrophyGetRequiredDiskSpace", sceNpTrophyGetRequiredDiskSpace);
    register_import(m, "sceNpTrophyGetTrophyUnlockState", sceNpTrophyGetTrophyUnlockState);
    register_import(m, "sceNpTrophyGetGameProgress", sceNpTrophyGetGameProgress);
    for (const char* n : {"sceNpTrophyDestroyContext", "sceNpTrophyDestroyHandle", "sceNpTrophyAbortHandle"})
        register_import(m, n, sceNpTrophyOk);
    register_import("cellL10n", "l10n_get_converter", l10n_get_converter);
    register_import("cellL10n", "l10n_convert_str", l10n_convert_str);
    register_import("cellL10n", "UCS2stoUTF8s", UCS2stoUTF8s);
    register_import("sys_net", "sys_net_free_thread_context", sys_net_free_thread_context);
    register_import("cellHttp", "cellHttpClientPollConnections", cellHttpClientPollConnections);
}

} // namespace rfom::hle
