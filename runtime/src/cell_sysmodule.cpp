// cellSysmodule: loading of system PRX modules. All libraries the game uses
// are provided by the runtime, so loading just records the module as loaded.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <mutex>
#include <set>

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 CELL_SYSMODULE_LOADED = 0;
constexpr u32 CELL_SYSMODULE_ERROR_UNLOADED = 0x80012003;

const char* module_name(u32 id) {
    static const char* const kNames[] = {
        "NET", "HTTP", "HTTP_UTIL", "SSL", "HTTPS", "VDEC", "ADEC", "DMUX", "VPOST", "RTC", "SPURS", "OVIS",
        "SHEAP", "SYNC", "FS", "JPGDEC", "GCM_SYS", "AUDIO", "PAMF", "ATRAC3PLUS", "NETCTL", "SYSUTIL",
        "SYSUTIL_NP", "IO", "PNGDEC", "FONT", "FONTFT", "FREETYPE", "USBD", "SAIL", "L10N", "RESC", "DAISY",
        "KEY2CHAR", "MIC", "CAMERA", "VDEC_MPEG2", "VDEC_AVC", "ADEC_LPCM", "ADEC_AC3", "ADEC_ATX", "ADEC_AT3",
        "DMUX_PAMF",
    };
    return id < sizeof(kNames) / sizeof(kNames[0]) ? kNames[id] : "?";
}

std::mutex g_mutex;
std::set<u32> g_loaded;

void cellSysmoduleInitialize(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
void cellSysmoduleFinalize(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

void cellSysmoduleLoadModule(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]) & 0xFFFF;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_loaded.insert(id);
    }
    log(Log::Info, "cellSysmoduleLoadModule(0x%04X %s)", id, module_name(id));
    ctx.r[3] = CELL_OK;
}

// cellSysmoduleSetMemcontainer(container) (Killzone 2): the memory container later module loads use; modules are part of
// the runtime, so nothing is loaded into it.
void cellSysmoduleSetMemcontainer(PPUContext& ctx, u8*) {
    log(Log::Info, "cellSysmoduleSetMemcontainer(%08X)", u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}

void cellSysmoduleUnloadModule(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]) & 0xFFFF;
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_loaded.erase(id) ? CELL_OK : CELL_SYSMODULE_ERROR_UNLOADED;
}

void cellSysmoduleIsLoaded(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]) & 0xFFFF;
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_loaded.count(id) ? CELL_SYSMODULE_LOADED : CELL_SYSMODULE_ERROR_UNLOADED;
}

} // namespace

void register_cell_sysmodule() {
    const char* m = "cellSysmodule";
    register_import(m, "cellSysmoduleInitialize", cellSysmoduleInitialize);
    register_import(m, "cellSysmoduleFinalize", cellSysmoduleFinalize);
    register_import(m, "cellSysmoduleLoadModule", cellSysmoduleLoadModule);
    register_import(m, "cellSysmoduleSetMemcontainer", cellSysmoduleSetMemcontainer);
    register_import(m, "cellSysmoduleUnloadModule", cellSysmoduleUnloadModule);
    // ...Ex(id, memory container, flags): the container and flags change nothing here
    register_import(m, "cellSysmoduleLoadModuleEx", cellSysmoduleLoadModule);
    register_import(m, "cellSysmoduleUnloadModuleEx", cellSysmoduleUnloadModule);
    register_import(m, "cellSysmoduleIsLoaded", cellSysmoduleIsLoaded);
}

} // namespace rfom::hle
