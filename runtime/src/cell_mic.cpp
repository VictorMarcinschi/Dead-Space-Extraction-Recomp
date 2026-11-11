// cellMic: microphone input. The emulated console has no microphone attached;
// device operations fail the way they do on a console without one.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <mutex>

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 CELL_MIC_ERROR_ALREADY_INIT = 0x80140101, CELL_MIC_ERROR_NOT_INIT = 0x80140103,
              CELL_MIC_ERROR_NOT_OPEN = 0x80140107, CELL_MIC_ERROR_DEVICE_NOT_FOUND = 0x8014010E;

std::mutex g_mutex;
bool g_initialised = false;

void cellMicInit(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_MIC_ERROR_ALREADY_INIT : CELL_OK;
    g_initialised = true;
}
void cellMicEnd(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_OK : CELL_MIC_ERROR_NOT_INIT;
    g_initialised = false;
}
void cellMicIsAttached(PPUContext& ctx, u8*) { ctx.r[3] = 0; }  // no device
void cellMicIsOpen(PPUContext& ctx, u8*) { ctx.r[3] = 0; }
void cellMicOpen(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_MIC_ERROR_DEVICE_NOT_FOUND : CELL_MIC_ERROR_NOT_INIT;
}
// Device-bound operations: no device can be open.
void cellMicNotOpen(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_MIC_ERROR_NOT_OPEN : CELL_MIC_ERROR_NOT_INIT;
}
// Event queues for attach/detach notifications: accepted, never signalled.
void cellMicNotifyQueue(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_OK : CELL_MIC_ERROR_NOT_INIT;
}

} // namespace

void register_cell_mic() {
    const char* m = "cellMic";
    register_import(m, "cellMicInit", cellMicInit);
    register_import(m, "cellMicEnd", cellMicEnd);
    register_import(m, "cellMicIsAttached", cellMicIsAttached);
    register_import(m, "cellMicIsOpen", cellMicIsOpen);
    register_import(m, "cellMicOpen", cellMicOpen);
    register_import(m, "cellMicClose", cellMicNotOpen);
    register_import(m, "cellMicStart", cellMicNotOpen);
    register_import(m, "cellMicStop", cellMicNotOpen);
    register_import(m, "cellMicRead", cellMicNotOpen);
    register_import(m, "cellMicGetType", cellMicNotOpen);
    register_import(m, "cellMicGetSignalState", cellMicNotOpen);
    register_import(m, "cellMicSetNotifyEventQueue", cellMicNotifyQueue);
    register_import(m, "cellMicRemoveNotifyEventQueue", cellMicNotifyQueue);
}

} // namespace rfom::hle
