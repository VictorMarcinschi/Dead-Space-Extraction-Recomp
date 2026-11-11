// PlayStation Move (libgem) and PlayStation Eye (cellCamera): out of scope for the rfom ports, so
// both behave like a PS3 with neither device plugged in. The libraries initialise; the camera is
// never found (open fails, reads report "not open") and Move reports 0 connected controllers
// (per-controller calls return CELL_GEM_NOT_CONNECTED). R3 imports both for its Move support; with
// the default stub (CELL_OK, outputs untouched) its Move kit used buffers that were never filled
// and read unmapped memory (boot09, 0x007E51AC).
#include "modules.hpp"
#include <rfom/lv2.hpp>

namespace rfom::hle {

namespace {

using namespace lv2;

// --- cellCamera --------------------------------------------------------------------------------
constexpr u32 CELL_CAMERA_ERROR_ALREADY_INIT = 0x80140801, CELL_CAMERA_ERROR_NOT_INIT = 0x80140803,
              CELL_CAMERA_ERROR_PARAM = 0x80140804, CELL_CAMERA_ERROR_NOT_OPEN = 0x80140806,
              CELL_CAMERA_ERROR_DEVICE_NOT_FOUND = 0x80140807;
constexpr u32 CELL_CAMERA_TYPE_UNKNOWN = 0;
bool g_camera_init = false;

void cellCameraInit(PPUContext& ctx, u8*) {
    if (g_camera_init) { ctx.r[3] = CELL_CAMERA_ERROR_ALREADY_INIT; return; }
    g_camera_init = true;
    log(Log::Info, "cellCameraInit: no camera attached (PlayStation Eye is not supported)");
    ctx.r[3] = CELL_OK;
}
void cellCameraEnd(PPUContext& ctx, u8*) {
    ctx.r[3] = g_camera_init ? CELL_OK : CELL_CAMERA_ERROR_NOT_INIT;
    g_camera_init = false;
}
// cellCameraGetType(dev, CellCameraType* type)
void cellCameraGetType(PPUContext& ctx, u8* base) {
    if (!g_camera_init) { ctx.r[3] = CELL_CAMERA_ERROR_NOT_INIT; return; }
    if (u32 p = u32(ctx.r[4])) st32(base, p, CELL_CAMERA_TYPE_UNKNOWN);
    ctx.r[3] = CELL_CAMERA_ERROR_DEVICE_NOT_FOUND;
}
// cellCameraIsOpen(dev): a boolean
void cellCameraIsOpen(PPUContext& ctx, u8*) { ctx.r[3] = 0; }
// cellCameraOpenEx(dev, CellCameraInfoEx* info)
void cellCameraOpenEx(PPUContext& ctx, u8*) {
    ctx.r[3] = !g_camera_init ? CELL_CAMERA_ERROR_NOT_INIT : !ctx.r[4] ? CELL_CAMERA_ERROR_PARAM : CELL_CAMERA_ERROR_DEVICE_NOT_FOUND;
}
// Everything that needs an open camera.
void camera_not_open(PPUContext& ctx, u8*) {
    ctx.r[3] = g_camera_init ? CELL_CAMERA_ERROR_NOT_OPEN : CELL_CAMERA_ERROR_NOT_INIT;
}
// cellCameraSetNotifyEventQueue2 / RemoveNotifyEventQueue2: accepted; no attach event ever comes.
void camera_queue(PPUContext& ctx, u8*) { ctx.r[3] = g_camera_init ? CELL_OK : CELL_CAMERA_ERROR_NOT_INIT; }

// --- libgem ------------------------------------------------------------------------------------
constexpr u32 CELL_GEM_ERROR_ALREADY_INITIALIZED = 0x80121801, CELL_GEM_ERROR_UNINITIALIZED = 0x80121802,
              CELL_GEM_ERROR_INVALID_PARAMETER = 0x80121804;
constexpr u32 CELL_GEM_NOT_CONNECTED = 1;
constexpr u32 kGemMaxConnect = 4;
bool g_gem_init = false;
u32 g_gem_max_connect = kGemMaxConnect;

// cellGemGetMemorySize(max_connect): bytes for the library's memory container (returned directly)
void cellGemGetMemorySize(PPUContext& ctx, u8*) {
    s32 n = s32(ctx.r[3]);
    ctx.r[3] = n < 1 || n > s32(kGemMaxConnect) ? CELL_GEM_ERROR_INVALID_PARAMETER : 0x100000u;
}
// cellGemInit(const CellGemAttribute* attr): attr->version, max_connect, ...
void cellGemInit(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]);
    if (!attr) { ctx.r[3] = CELL_GEM_ERROR_INVALID_PARAMETER; return; }
    if (g_gem_init) { ctx.r[3] = CELL_GEM_ERROR_ALREADY_INITIALIZED; return; }
    u32 n = ld32(base, attr + 4);
    g_gem_max_connect = n >= 1 && n <= kGemMaxConnect ? n : kGemMaxConnect;
    g_gem_init = true;
    log(Log::Info, "cellGemInit: max %u controllers, none connected (PlayStation Move is not supported)", g_gem_max_connect);
    ctx.r[3] = CELL_OK;
}
void cellGemEnd(PPUContext& ctx, u8*) {
    ctx.r[3] = g_gem_init ? CELL_OK : CELL_GEM_ERROR_UNINITIALIZED;
    g_gem_init = false;
}
// cellGemGetInfo(CellGemInfo* info): {u32 max_connect, now_connect, status[4], port[4]}
void cellGemGetInfo(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!g_gem_init) { ctx.r[3] = CELL_GEM_ERROR_UNINITIALIZED; return; }
    if (!p) { ctx.r[3] = CELL_GEM_ERROR_INVALID_PARAMETER; return; }
    st32(base, p + 0, g_gem_max_connect);
    st32(base, p + 4, 0);
    for (u32 i = 0; i < 4; i++) {
        st32(base, p + 8 + 4 * i, 0);   // CELL_GEM_STATUS_DISCONNECTED
        st32(base, p + 24 + 4 * i, 0);  // no port
    }
    ctx.r[3] = CELL_OK;
}
// cellGemGetStatusFlags(gem_num, u64* flags)
void cellGemGetStatusFlags(PPUContext& ctx, u8* base) {
    if (!g_gem_init) { ctx.r[3] = CELL_GEM_ERROR_UNINITIALIZED; return; }
    u32 p = u32(ctx.r[4]);
    if (!p || u32(ctx.r[3]) >= kGemMaxConnect) { ctx.r[3] = CELL_GEM_ERROR_INVALID_PARAMETER; return; }
    st64(base, p, 0);
    ctx.r[3] = CELL_GEM_NOT_CONNECTED;
}
// Per-controller calls (first argument gem_num): no controller is connected.
void gem_not_connected(PPUContext& ctx, u8*) {
    if (!g_gem_init) { ctx.r[3] = CELL_GEM_ERROR_UNINITIALIZED; return; }
    ctx.r[3] = u32(ctx.r[3]) < kGemMaxConnect ? CELL_GEM_NOT_CONNECTED : CELL_GEM_ERROR_INVALID_PARAMETER;
}
// Frame-level calls (camera update, video conversion, camera preparation): nothing to do.
void gem_ok(PPUContext& ctx, u8*) { ctx.r[3] = g_gem_init ? CELL_OK : CELL_GEM_ERROR_UNINITIALIZED; }
// cellGemTrackHues(const u32 req_hues[4], u32 res_hues[4]): nothing is tracked.
void cellGemTrackHues(PPUContext& ctx, u8* base) {
    if (!g_gem_init) { ctx.r[3] = CELL_GEM_ERROR_UNINITIALIZED; return; }
    if (u32 res = u32(ctx.r[4]))
        for (u32 i = 0; i < 4; i++) st32(base, res + 4 * i, 0xFFFFFFFFu);  // CELL_GEM_DONT_TRACK_HUE
    ctx.r[3] = CELL_OK;
}

} // namespace

void register_cell_gem_camera() {
    const char* c = "cellCamera";
    register_import(c, "cellCameraInit", cellCameraInit);
    register_import(c, "cellCameraEnd", cellCameraEnd);
    register_import(c, "cellCameraGetType", cellCameraGetType);
    register_import(c, "cellCameraIsOpen", cellCameraIsOpen);
    register_import(c, "cellCameraOpenEx", cellCameraOpenEx);
    for (const char* n : {"cellCameraClose", "cellCameraStart", "cellCameraStop", "cellCameraReset", "cellCameraRead",
                          "cellCameraReadEx", "cellCameraGetBufferSize", "cellCameraGetBufferInfoEx", "cellCameraSetAttribute"})
        register_import(c, n, camera_not_open);
    register_import(c, "cellCameraSetNotifyEventQueue2", camera_queue);
    register_import(c, "cellCameraRemoveNotifyEventQueue2", camera_queue);

    const char* g = "libgem";
    register_import(g, "cellGemGetMemorySize", cellGemGetMemorySize);
    register_import(g, "cellGemInit", cellGemInit);
    register_import(g, "cellGemEnd", cellGemEnd);
    register_import(g, "cellGemGetInfo", cellGemGetInfo);
    register_import(g, "cellGemGetStatusFlags", cellGemGetStatusFlags);
    register_import(g, "cellGemTrackHues", cellGemTrackHues);
    for (const char* n : {"cellGemGetState", "cellGemGetImageState", "cellGemSetRumble", "cellGemSetYaw", "cellGemCalibrate",
                          "cellGemInvalidateCalibration", "cellGemReset", "cellGemClearStatusFlags", "cellGemEnableMagnetometer",
                          "cellGemReadExternalPortDeviceInfo"})
        register_import(g, n, gem_not_connected);
    for (const char* n : {"cellGemUpdateStart", "cellGemUpdateFinish", "cellGemConvertVideoStart", "cellGemConvertVideoFinish",
                          "cellGemPrepareCamera"})
        register_import(g, n, gem_ok);
}

} // namespace rfom::hle
