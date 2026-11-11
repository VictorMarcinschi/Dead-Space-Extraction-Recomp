// PRX import resolution. Every imported function slot of the executable is
// pointed at an HLE thunk; implemented functions dispatch to their handler,
// everything else is logged on first call and returns CELL_OK so we can see
// what the game needs next.
#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <rfom/lv2.hpp>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace rfom::hle {

namespace {

// --- NID naming ---------------------------------------------------------------
// A NID is the first 4 bytes (little-endian) of SHA-1(name || suffix), where
// the suffix is a fixed public salt of the PS3 SDK (not a key).
struct Sha1 {
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    static u32 rol(u32 x, int n) { return (x << n) | (x >> (32 - n)); }
    void block(const u8* p) {
        u32 w[80];
        for (int i = 0; i < 16; i++) w[i] = read_be32(p + 4 * i);
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            u32 f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            u32 t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    // Returns the first digest word, which is all a NID needs.
    static u32 first_word(const std::vector<u8>& msg) {
        Sha1 s;
        std::vector<u8> m = msg;
        u64 bits = u64(msg.size()) * 8;
        m.push_back(0x80);
        while (m.size() % 64 != 56) m.push_back(0);
        for (int i = 7; i >= 0; i--) m.push_back(u8(bits >> (8 * i)));
        for (size_t o = 0; o < m.size(); o += 64) s.block(m.data() + o);
        return s.h[0];
    }
};

u32 compute_nid(const char* name) {
    static const u8 kSuffix[16] = {0x67, 0x59, 0x65, 0x99, 0x04, 0x25, 0x04, 0x90,
                                   0x56, 0x64, 0x27, 0x49, 0x94, 0x89, 0x74, 0x1A};
    std::vector<u8> msg(name, name + std::strlen(name));
    msg.insert(msg.end(), kSuffix, kSuffix + 16);
    u32 w = Sha1::first_word(msg);
    // digest bytes 0..3 read little-endian
    return ((w & 0xFF) << 24) | ((w & 0xFF00) << 8) | ((w >> 8) & 0xFF00) | (w >> 24);
}

// SDK function names we may meet; only used to make logs readable.
const char* const kKnownNames[] = {
    // sysPrxForUser
    "sys_initialize_tls", "sys_lwmutex_create", "sys_lwmutex_destroy", "sys_lwmutex_lock", "sys_lwmutex_unlock",
    "sys_lwmutex_trylock", "sys_lwcond_create", "sys_lwcond_destroy", "sys_lwcond_signal", "sys_lwcond_signal_all",
    "sys_lwcond_signal_to", "sys_lwcond_wait", "sys_ppu_thread_create", "sys_ppu_thread_exit", "sys_ppu_thread_get_id",
    "sys_ppu_thread_once", "sys_process_exit", "_sys_process_atexitspawn", "_sys_process_at_Exitspawn",
    "sys_time_get_system_time", "sys_prx_load_module", "sys_prx_start_module", "sys_prx_stop_module",
    "sys_prx_unload_module", "sys_prx_register_library", "sys_prx_exitspawn_with_level", "sys_prx_get_module_list",
    "sys_mmapper_allocate_memory", "sys_spu_image_import", "sys_spu_image_close", "sys_spu_elf_get_information",
    "sys_spu_elf_get_segments", "sys_raw_spu_load", "sys_raw_spu_image_load", "sys_game_process_exitspawn",
    "sys_game_process_exitspawn2", "_sys_malloc", "_sys_free", "_sys_memalign", "_sys_memset", "_sys_memcpy",
    "_sys_memcmp", "_sys_memchr", "_sys_memmove", "_sys_strlen", "_sys_strcmp", "_sys_strncmp", "_sys_strcpy",
    "_sys_strncpy", "_sys_strcat", "_sys_strncat", "_sys_strchr", "_sys_strrchr", "_sys_strncasecmp", "_sys_tolower",
    "_sys_toupper", "_sys_printf", "_sys_sprintf", "_sys_snprintf", "_sys_vprintf", "_sys_vsprintf", "_sys_vsnprintf",
    "_sys_heap_create_heap", "_sys_heap_delete_heap", "_sys_heap_malloc", "_sys_heap_memalign", "_sys_heap_free",
    "_sys_heap_stats", "_sys_heap_get_total_free_size", "_sys_heap_get_mallinfo", "sys_process_is_stack",
    "sys_process_get_paramsfo", "console_getc", "console_putc", "console_write", "sys_get_random_number",
    "sys_interrupt_thread_disestablish", "sys_spinlock_initialize", "sys_spinlock_lock", "sys_spinlock_trylock",
    "sys_spinlock_unlock", "sys_event_flag_set_bit", "sys_event_flag_set_bit_impatient", "sys_lwmutex_lock_spin",
    // cellSysmodule
    "cellSysmoduleInitialize", "cellSysmoduleFinalize", "cellSysmoduleLoadModule", "cellSysmoduleUnloadModule",
    "cellSysmoduleIsLoaded", "cellSysmoduleSetMemcontainer",
    // cellSysutil
    "cellSysutilRegisterCallback", "cellSysutilUnregisterCallback", "cellSysutilCheckCallback",
    "cellSysutilGetSystemParamInt", "cellSysutilGetSystemParamString", "cellSysutilGetLicenseArea",
    "cellSysutilEnableBgmPlayback", "cellSysutilDisableBgmPlayback", "cellSysutilGetBgmPlaybackStatus",
    "cellVideoOutGetState", "cellVideoOutGetResolution", "cellVideoOutConfigure", "cellVideoOutGetConfiguration",
    "cellVideoOutGetDeviceInfo", "cellVideoOutGetNumberOfDevice", "cellVideoOutGetResolutionAvailability",
    "cellAudioOutGetState", "cellAudioOutConfigure", "cellAudioOutGetSoundAvailability",
    "cellAudioOutGetSoundAvailability2", "cellAudioOutGetDeviceInfo", "cellAudioOutGetNumberOfDevice",
    "cellAudioOutGetConfiguration", "cellMsgDialogOpen", "cellMsgDialogOpen2", "cellMsgDialogOpenErrorCode",
    "cellMsgDialogClose", "cellMsgDialogAbort", "cellMsgDialogProgressBarSetMsg", "cellMsgDialogProgressBarInc",
    "cellMsgDialogProgressBarReset", "cellSaveDataAutoSave", "cellSaveDataAutoLoad", "cellSaveDataAutoSave2",
    "cellSaveDataAutoLoad2", "cellSaveDataListSave2", "cellSaveDataListLoad2", "cellSaveDataFixedSave2",
    "cellSaveDataFixedLoad2", "cellSaveDataDelete2", "cellSaveDataListAutoSave", "cellSaveDataListAutoLoad",
    "cellOskDialogLoadAsync", "cellOskDialogUnloadAsync", "cellOskDialogGetSize", "cellOskDialogAbort",
    "cellSysCacheMount", "cellSysCacheClear", "cellHddGameCheck", "cellScreenShotSetParameter",
    "cellScreenShotEnable", "cellScreenShotDisable",
    // cellGame
    "cellGameBootCheck", "cellGameDataCheck", "cellGameContentPermit", "cellGameGetParamInt", "cellGameGetParamString",
    "cellGameGetSizeKB", "cellGameGetDiscContentInfoUpdatePath", "cellGameCreateGameData", "cellGameDeleteGameData",
    "cellGamePatchCheck", "cellGameGetLocalWebContentPath", "cellGameSetExitParam", "cellGameDataCheckCreate",
    "cellGameDataCheckCreate2", "cellGameGetParamSize",
    // cellGcmSys
    "cellGcmInit", "cellGcmInitBody", "_cellGcmInitBody", "cellGcmGetConfiguration", "cellGcmAddressToOffset",
    "cellGcmMapMainMemory", "cellGcmSetFlipMode", "cellGcmGetFlipStatus", "cellGcmResetFlipStatus",
    "cellGcmSetFlipHandler", "cellGcmSetVBlankHandler", "cellGcmSetDisplayBuffer", "cellGcmGetControlRegister",
    "cellGcmGetLabelAddress", "cellGcmGetReportDataAddress", "cellGcmGetReportDataAddressLocation",
    "cellGcmGetTiledPitchSize", "cellGcmSetTileInfo", "cellGcmBindTile", "cellGcmUnbindTile", "cellGcmBindZcull",
    "cellGcmUnbindZcull", "cellGcmSetZcull", "cellGcmGetDefaultCommandWordSize", "cellGcmGetDefaultSegmentWordSize",
    "cellGcmInitDefaultFifoMode", "cellGcmSetDefaultFifoSize", "cellGcmSetFlip", "cellGcmSetFlipCommand",
    "_cellGcmSetFlipCommand", "_cellGcmSetFlipCommand2", "cellGcmSetWaitFlip", "cellGcmSetPrepareFlip",
    "cellGcmGetCurrentField", "cellGcmSetSecondVFrequency", "cellGcmGetTimeStamp", "cellGcmIoOffsetToAddress",
    "cellGcmMapEaIoAddress", "cellGcmMapEaIoAddressWithFlags", "cellGcmUnmapEaIoAddress", "cellGcmUnmapIoAddress",
    "cellGcmMapLocalMemory", "cellGcmGetLastFlipTime", "cellGcmSetUserHandler", "cellGcmSetGraphicsHandler",
    "cellGcmSetQueueHandler", "cellGcmSetDebugOutputLevel", "cellGcmGetDisplayInfo",
    "cellGcmGetCurrentDisplayBufferId", "cellGcmSetInvalidateTile", "cellGcmGetZcullInfo", "cellGcmGetTileInfo",
    "cellGcmSetTile", "cellGcmSetDefaultCommandBuffer", "cellGcmCallback", "cellGcmSetCurrentField",
    "cellGcmGetNotifyDataAddress", "cellGcmSetFlipStatus", "cellGcmGetVBlankCount", "cellGcmSetVBlankFrequency",
    "cellGcmSortRemapEaIoAddress", "cellGcmGetMaxIoMapSize", "cellGcmGetOffsetTable", "cellGcmReserveIoMapSize",
    "cellGcmUnreserveIoMapSize", "cellGcmSetCursorEnable", "cellGcmSetCursorDisable", "cellGcmSetCursorImageOffset",
    "cellGcmSetCursorPosition", "cellGcmUpdateCursor", "cellGcmInitCursor", "cellGcmDumpGraphicsError",
    "cellGcmSetFlipImmediate", "cellGcmSetDefaultCommandBufferAndSegmentWordSize", "cellGcmInitSystemMode",
    "cellGcmGetLastSecondVTime", "cellGcmSetVBlankFrequency",
    // cellFs
    "cellFsOpen", "cellFsClose", "cellFsRead", "cellFsWrite", "cellFsLseek", "cellFsStat", "cellFsFstat",
    "cellFsOpendir", "cellFsReaddir", "cellFsClosedir", "cellFsMkdir", "cellFsRename", "cellFsUnlink", "cellFsRmdir",
    "cellFsGetFreeSize", "cellFsTruncate", "cellFsFtruncate", "cellFsChmod", "cellFsFsync", "cellFsUtime",
    "cellFsAioInit", "cellFsAioFinish", "cellFsAioRead", "cellFsAioWrite", "cellFsAioCancel", "cellFsGetBlockSize",
    "cellFsFGetBlockSize", "cellFsSdataOpen", "cellFsStReadInit", "cellFsStReadFinish", "cellFsStReadStart",
    "cellFsStReadStop", "cellFsStRead", "cellFsStReadGetRingBuf", "cellFsStReadGetStatus", "cellFsStReadGetRegid",
    "cellFsStReadGetCurrentAddr", "cellFsStReadPutCurrentAddr", "cellFsStReadWait", "cellFsStReadWaitCallback",
    "cellFsSetIoBufferFromDefaultContainer", "cellFsReadWithOffset", "cellFsWriteWithOffset",
    "cellFsGetDirectoryEntries", "cellFsAllocateFileAreaWithoutZeroFill", "cellFsSetDefaultContainer",
    "cellFsSetIoBuffer", "cellFsGetPath", "cellFsFGetBlockSize2", "cellFsGetBlockSize2",
    // cellPad / cellKb / cellMouse
    "cellPadInit", "cellPadEnd", "cellPadClearBuf", "cellPadGetData", "cellPadGetDataExtra", "cellPadGetInfo",
    "cellPadGetInfo2", "cellPadSetActDirect", "cellPadSetPressMode", "cellPadSetSensorMode", "cellPadInfoPressMode",
    "cellPadInfoSensorMode", "cellPadGetCapabilityInfo", "cellPadSetPortSetting", "cellPadLddRegisterController",
    "cellPadPeriphGetInfo", "cellPadGetRawData", "cellKbInit", "cellKbEnd", "cellKbRead", "cellKbGetInfo",
    "cellKbSetCodeType", "cellKbSetReadMode", "cellKbCnvRawCode", "cellKbClearBuf", "cellMouseInit", "cellMouseEnd",
    "cellMouseGetData", "cellMouseGetInfo", "cellMouseClearBuf",
    // cellAudio
    "cellAudioInit", "cellAudioQuit", "cellAudioPortOpen", "cellAudioPortClose", "cellAudioPortStart",
    "cellAudioPortStop", "cellAudioGetPortConfig", "cellAudioGetPortTimestamp", "cellAudioGetPortBlockTag",
    "cellAudioSetPortLevel", "cellAudioCreateNotifyEventQueue", "cellAudioSetNotifyEventQueue",
    "cellAudioRemoveNotifyEventQueue", "cellAudioAdd2chData", "cellAudioAddData", "cellAudioAdd6chData",
    "cellAudioMiscSetAccessoryVolume", "cellAudioSetPersonalDevice", "cellAudioUnsetPersonalDevice",
    // cellSpurs
    "cellSpursInitialize", "cellSpursInitializeWithAttribute", "cellSpursInitializeWithAttribute2",
    "cellSpursFinalize", "_cellSpursAttributeInitialize", "cellSpursAttributeInitialize",
    "cellSpursAttributeSetNamePrefix", "cellSpursAttributeSetMemoryContainerForSpuThread",
    "cellSpursAttributeSetSpuThreadGroupType", "cellSpursAttributeEnableSpuPrintfIfAvailable",
    "cellSpursAttributeEnableSystemWorkload", "cellSpursGetInfo", "cellSpursGetNumSpuThread",
    "cellSpursGetSpuThreadId", "cellSpursGetSpuThreadGroupId", "cellSpursSetMaxContention", "cellSpursSetPriorities",
    "cellSpursSetPreemptionVictimHints", "cellSpursAttachLv2EventQueue", "cellSpursDetachLv2EventQueue",
    "cellSpursAddWorkload", "cellSpursAddWorkloadWithAttribute", "_cellSpursWorkloadAttributeInitialize",
    "cellSpursWakeUp", "cellSpursReadyCountStore", "cellSpursShutdownWorkload", "cellSpursWaitForWorkloadShutdown",
    "cellSpursRemoveWorkload", "cellSpursCreateTaskset", "cellSpursCreateTasksetWithAttribute",
    "_cellSpursTasksetAttributeInitialize", "cellSpursTasksetAttributeSetName", "cellSpursShutdownTaskset",
    "cellSpursJoinTaskset", "cellSpursCreateTask", "cellSpursCreateTaskWithAttribute", "cellSpursSendSignal",
    "_cellSpursTaskAttributeInitialize", "_cellSpursEventFlagInitialize", "cellSpursEventFlagAttachLv2EventQueue",
    "cellSpursEventFlagDetachLv2EventQueue", "cellSpursEventFlagWait", "cellSpursEventFlagSet",
    "cellSpursEventFlagClear", "cellSpursEventFlagTryWait", "cellSpursQueueInitialize", "_cellSpursQueueInitialize",
    "cellSpursQueuePush", "cellSpursQueuePop", "cellSpursQueueAttachLv2EventQueue", "_cellSpursLFQueueInitialize",
    "_cellSpursLFQueuePushBody", "_cellSpursLFQueuePopBody", "cellSpursLFQueueAttachLv2EventQueue",
    "_cellSpursJobChainAttributeInitialize", "cellSpursCreateJobChain", "cellSpursCreateJobChainWithAttribute",
    "cellSpursRunJobChain", "cellSpursJoinJobChain", "cellSpursShutdownJobChain", "cellSpursKickJobChain",
    "cellSpursGetJobChainInfo", "cellSpursSemaphoreInitialize", "cellSpursBarrierInitialize",
    "cellSpursTaskExitCodeGet", "cellSpursTaskGetLoadableSegmentPattern", "cellSpursTasksetAttributeSetTasksetSize",
    "cellSpursCreateTask2", "_cellSpursTaskAttribute2Initialize", "cellSpursCreateTaskset2",
    "_cellSpursTasksetAttribute2Initialize", "cellSpursTaskGenerateLsPattern", "cellSpursTaskGetContextSaveAreaSize",
    // cellSync
    "cellSyncMutexInitialize", "cellSyncMutexLock", "cellSyncMutexTryLock", "cellSyncMutexUnlock",
    "cellSyncBarrierInitialize", "cellSyncBarrierNotify", "cellSyncBarrierWait", "cellSyncBarrierTryNotify",
    "cellSyncBarrierTryWait", "cellSyncRwmInitialize", "cellSyncRwmRead", "cellSyncRwmWrite",
    "cellSyncQueueInitialize", "cellSyncQueuePush", "cellSyncQueuePop", "cellSyncQueueTryPush",
    "cellSyncQueueTryPop", "cellSyncQueueSize", "cellSyncQueueClear", "cellSyncQueuePeek",
    "cellSyncLFQueueInitialize", "cellSyncLFQueueGetEntrySize", "cellSyncLFQueueSize", "cellSyncLFQueueClear",
    "_cellSyncLFQueuePushBody", "_cellSyncLFQueuePopBody",
    // cellResc / net / NP
    "cellRescInit", "cellRescExit", "cellRescSetDisplayMode", "cellRescSetConvertAndFlip", "cellRescSetSrc",
    "cellRescGetBufferSize", "cellRescSetBufferAddress", "cellRescVideoOutResolutionId2RescBufferMode",
    "cellNetCtlInit", "cellNetCtlTerm", "cellNetCtlGetState", "cellNetCtlGetInfo",
    "cellNetCtlNetStartDialogLoadAsync", "cellNetCtlNetStartDialogUnloadAsync", "cellNetCtlGetNatInfo",
    "cellNetCtlAddHandler", "cellNetCtlDelHandler", "sceNpInit", "sceNpTerm", "sceNpManagerGetStatus",
    "sceNpManagerGetNpId", "sceNpManagerGetOnlineId", "sceNpManagerRegisterCallback",
    "sceNpManagerUnregisterCallback", "sceNpManagerGetTicket", "sceNpManagerRequestTicket", "sceNpDrmIsAvailable",
    "sceNpDrmIsAvailable2", "sceNpBasicRegisterHandler", "sceNpBasicUnregisterHandler",
    "sceNpManagerGetAccountRegion", "sceNpManagerGetContentRatingFlag", "sceNpManagerGetNetworkTime",
    "sceNpScoreInit", "sceNpScoreTerm", "sceNpLookupInit", "sceNpLookupTerm", "sceNpMatching2Init",
    "sceNpMatching2Term", "sceNpManagerGetOnlineName", "sceNpManagerGetAvatarUrl",
    "sys_net_initialize_network_ex", "sys_net_finalize_network", "socket", "bind", "connect", "listen", "accept",
    "send", "sendto", "recv", "recvfrom", "socketclose", "shutdown", "setsockopt", "getsockopt", "socketselect",
    "socketpoll", "inet_addr", "inet_ntoa", "inet_aton", "gethostbyname", "_sys_net_errno_loc",
    "sys_net_free_thread_context", "sys_net_get_sockinfo", "sys_net_abort_socket", "cellHttpInit", "cellHttpEnd",
    "cellSslInit", "cellSslEnd",
    // time / user / l10n / codecs
    "cellRtcGetCurrentTick", "cellRtcGetCurrentClock", "cellRtcGetCurrentClockLocalTime", "cellRtcTickAddSeconds",
    "cellRtcGetTick", "cellRtcSetTick", "cellRtcConvertUtcToLocalTime", "cellRtcFormatRfc3339",
    "cellUserInfoGetStat", "cellUserInfoGetList", "cellL10nConvertStr", "UTF16toUTF8", "UTF8toUTF16", "UCS2toUTF8",
    "UTF8toUCS2", "l10n_convert_str", "cellVdecOpen", "cellVdecClose", "cellVdecStartSeq", "cellVdecEndSeq",
    "cellVdecDecodeAu", "cellVdecGetPicture", "cellVdecGetPicItem", "cellVdecQueryAttr", "cellAdecOpen",
    "cellAdecClose", "cellAdecStartSeq", "cellAdecEndSeq", "cellAdecDecodeAu", "cellAdecGetPcm", "cellAdecGetPcmItem",
    "cellAdecQueryAttr", "cellDmuxOpen", "cellDmuxClose", "cellDmuxQueryAttr", "cellDmuxSetStream",
    "cellDmuxResetStream", "cellDmuxEnableEs", "cellDmuxDisableEs", "cellDmuxGetAu", "cellDmuxPeekAu",
    "cellDmuxReleaseAu", "cellDmuxQueryEsAttr", "cellPamfReaderInitialize", "cellPamfGetHeaderSize", "cellPamfVerify",
    "cellMicInit", "cellMicEnd", "cellMicOpen", "cellMicClose", "cellMicStart", "cellMicStop", "cellMicRead",
    "cellMicGetDeviceAttr", "cellMicSetDeviceAttr", "cellMicGetType", "cellMicIsAttached", "cellMicIsOpen",
    "cellMicGetStatus", "cellMicSetNotifyEventQueue", "cellMicRemoveNotifyEventQueue", "cellMicGetSignalState",
    // libc / C++ runtime
    "printf", "sprintf", "snprintf", "vsnprintf", "vsprintf", "sscanf", "memcpy", "memset", "memmove", "memcmp",
    "memchr", "strlen", "strcpy", "strncpy", "strcmp", "strncmp", "strcat", "strncat", "strchr", "strrchr", "strstr",
    "strtok", "strcasecmp", "strncasecmp", "malloc", "free", "calloc", "realloc", "memalign", "atoi", "atof",
    "strtol", "strtoul", "strtod", "strtof", "qsort", "rand", "srand", "abort", "exit", "fopen", "fclose", "fread",
    "fwrite", "fseek", "ftell", "fflush", "fprintf", "puts", "putchar", "sqrt", "sqrtf", "sin", "sinf", "cos", "cosf",
    "tan", "tanf", "atan2", "atan2f", "pow", "powf", "exp", "expf", "log", "logf", "log10", "log10f", "floor",
    "floorf", "ceil", "ceilf", "fmod", "fmodf", "asin", "asinf", "acos", "acosf", "atan", "atanf", "time",
    "localtime", "gmtime", "mktime", "toupper", "tolower", "isdigit", "isspace", "isalpha", "wcslen", "mbstowcs",
    "wcstombs", "_Assert", "setjmp", "longjmp", "getenv", "raise", "signal", "clock", "__cxa_atexit",
    "__cxa_pure_virtual", "_Znwj", "_Znaj", "_ZdlPv", "_ZdaPv", "_ZnwjRKSt9nothrow_t", "_Getpctype", "_Getptolower",
    "_Getptoupper", "_FDtest", "_Dtest", "_Stoul", "_Stod", "_Stof", "_Errno", "_Fltrounds", "__raw_spu_printf",
    "spu_printf_initialize", "spu_printf_finalize", "spu_printf_attach_group", "spu_printf_detach_group",
    "spu_printf_attach_thread", "spu_printf_detach_thread",
    // identified from this game's import table
    "cellDiscGameGetBootDiscInfo", "cellDiscGameRegisterDiscChangeCallback",
    "cellDiscGameUnregisterDiscChangeCallback", "_cellGcmFunc15", "cellSpursRequestIdleSpu",
    "cellSpursSetExceptionEventHandler", "sys_mmapper_free_memory", "sys_mmapper_map_memory",
    "sys_mmapper_unmap_memory", "getsockname", "sceNpBasicGetEvent", "sceNpBasicSetPresence",
    "sceNpManagerGetTicketParam",
    // Killzone 2 (2026-11-10, tools/discovery/NidNames.java): imports with no implementation yet
    "cellSpursJobChainGetError", "cellSpursJobChainAttributeSetName", "cellSpursJobChainAttributeSetHaltOnError",
    "cellSpursTaskExitCodeInitialize", "cellOskDialogSetDeviceMask", "cellOskDialogSetKeyLayoutOption",
    "cellOskDialogAddSupportLanguage", "cellWebBrowserConfig2", "cellWebBrowserCreate2", "cellWebBrowserShutdown",
    "cellWebBrowserEstimate2", "cellWebBrowserInitialize", "cellWebBrowserDestroy2", "cellWebBrowserConfigSetFullScreen2",
    "cellWebBrowserConfigSetHeapSize2", "cellWebBrowserConfigSetTabCount2", "cellWebBrowserConfigSetUnknownMIMETypeHook2",
    "cellWebBrowserConfigSetFunction2", "cellVdecQueryAttrEx", "cellVdecOpenEx", "cellVdecSetFrameRate", "cellAdecOpenEx",
    "cellRtcFormatRfc2822LocalTime", "cellRtcGetWin32FileTime", "cellRtcGetDayOfWeek", "cellSyncLFQueueGetDirection",
    "cellVideoOutSetGamma", "cellFontEndLibrary", "cellFontEnd", "cellFontCloseFont",
};

std::once_flag g_names_once;
std::unordered_map<u32, const char*> g_names;

struct Implementation { const char* name; HLEFunc fn; };
std::map<std::pair<std::string, u32>, Implementation>& implementations() {
    static std::map<std::pair<std::string, u32>, Implementation> m;
    return m;
}

struct ImportState {
    std::string module;
    u32 nid = 0;
    const char* name = nullptr;
    HLEFunc impl = nullptr;
    u32 slot = 0;
    u64 calls = 0;
};
std::vector<ImportState> g_imports;
std::unordered_map<u32, size_t> g_by_code;  // HLE code address -> import index
std::mutex g_mutex;
bool g_trace = false;
u32 g_first_hit_seq = 0;

void import_thunk(PPUContext& ctx, u8* base) {
    ImportState* im;
    u64 calls;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_by_code.find(hle_current_code());
        if (it == g_by_code.end()) fatal("import thunk without import (code %08X)", hle_current_code());
        im = &g_imports[it->second];
        calls = ++im->calls;
    }
    // The label is only needed for traces and the first-hit warning: formatting it on every call
    // cost a core when R2's HttpRecvThread spun on an unimplemented import (profile 2026-10-26).
    char label[160];
    auto make_label = [&] {
        if (im->name) std::snprintf(label, sizeof(label), "%s::%s", im->module.c_str(), im->name);
        else std::snprintf(label, sizeof(label), "%s::0x%08X", im->module.c_str(), im->nid);
    };
    if (trace_ring_enabled()) {
        make_label();
        trace_note("import %s from %08llX r3=%llX r4=%llX r5=%llX", label, (unsigned long long)ctx.lr,
                   (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4], (unsigned long long)ctx.r[5]);
    }
    if (im->impl) {
        if (g_trace) { make_label(); log(Log::Trace, "%s from %08llX", label, (unsigned long long)ctx.lr); }
        set_current_call(im->name);
        strace::ev('I', im->name, u32(ctx.r[3]), u32(ctx.lr));
        im->impl(ctx, base);
        strace::ev('i', im->name, u32(ctx.r[3]), 0);
        set_current_call(nullptr);
        return;
    }
    if (calls == 1 || g_trace) {
        make_label();
        u32 seq;
        { std::lock_guard<std::mutex> lk(g_mutex); seq = calls == 1 ? ++g_first_hit_seq : 0; }
        if (calls == 1)
            log(Log::Warn, "#%u unimplemented import %s (from %08llX, r3=%llX r4=%llX r5=%llX r6=%llX)", seq, label,
                (unsigned long long)ctx.lr, (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4],
                (unsigned long long)ctx.r[5], (unsigned long long)ctx.r[6]);
        else
            log(Log::Trace, "unimplemented import %s (call %llu)", label, (unsigned long long)calls);
    }
    ctx.r[3] = lv2::CELL_OK;
}

} // namespace

const char* nid_name(u32 nid) {
    std::call_once(g_names_once, [] {
        for (const char* n : kKnownNames) g_names.emplace(compute_nid(n), n);
    });
    auto it = g_names.find(nid);
    return it == g_names.end() ? nullptr : it->second;
}

void register_import(const char* module, u32 nid, const char* name, HLEFunc fn) {
    implementations()[{module, nid}] = {name, fn};
}
void register_import(const char* module, const char* name, HLEFunc fn) {
    register_import(module, compute_nid(name), name, fn);
}
u32 nid_of(const char* name) { return compute_nid(name); }

static void register_modules() {
    static bool done = false;
    if (done) return;
    done = true;
    register_sys_prx_for_user();
    register_cell_fs();
    register_cell_sysmodule();
    register_cell_sysutil();
    register_cell_gcm_sys();
    register_cell_pad();
    register_game_debug_hooks();
    register_game_patches();
    register_cell_audio();
    register_cell_mic();
    register_cell_codec();
    register_cell_spurs();
    register_cell_game();
    register_cell_gem_camera();
    register_cell_sail();
    register_net_offline();
    register_cell_savedata();
    register_sce_np();
    register_cell_misc();
    register_cell_font();
    lv2::register_spu_image_imports();
}

static u32 g_sdk_version = 0;
u32 game_sdk_version() { return g_sdk_version; }

void patch_imports(const elf::Image& img, u32 toc, bool trace) {
    g_sdk_version = img.proc_param.present ? img.proc_param.sdk_version : 0;
    register_modules();
    g_trace = trace;
    size_t funcs = 0, implemented = 0, named = 0, vars = 0;
    std::map<std::string, size_t> per_module;
    for (const auto& im : img.imports) {
        if (im.is_variable) { vars++; continue; }
        ImportState st;
        st.module = im.module;
        st.nid = im.nid;
        st.slot = im.stub_slot;
        auto impl = implementations().find({im.module, im.nid});
        if (impl != implementations().end()) { st.impl = impl->second.fn; st.name = impl->second.name; implemented++; }
        if (!st.name) st.name = nid_name(im.nid);
        if (st.name) named++;
        // One OPD per import so the thunk can tell them apart by code address.
        u32 opd = hle_make_opd(import_thunk, "import", toc);
        u32 code = read_be32(mem::base() + opd);
        write_be32(mem::base() + im.stub_slot, opd);
        std::lock_guard<std::mutex> lk(g_mutex);
        g_by_code[code] = g_imports.size();
        g_imports.push_back(std::move(st));
        per_module[im.module]++;
        funcs++;
    }
    log(Log::Info, "imports: %zu functions from %zu modules (%zu implemented, %zu named), %zu variables not patched",
        funcs, per_module.size(), implemented, named, vars);
    for (auto& [m, n] : per_module) log(Log::Info, "  %-20s %zu", m.c_str(), n);
}

void print_imports() {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (const auto& im : g_imports)
        std::printf("%-16s 0x%08X  %-44s slot %08X  %s\n", im.module.c_str(), im.nid, im.name ? im.name : "?", im.slot,
                    im.impl ? "implemented" : "");
}

} // namespace rfom::hle
