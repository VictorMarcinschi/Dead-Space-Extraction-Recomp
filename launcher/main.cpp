// Launcher: entry point of the recompiled game executable.
#include <rfom/runtime.hpp>
#include <rfom/settings.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>
#include <rfom/spu.hpp>  // (bench_main; also needed when no SPU set is compiled in)
#ifdef RFOM_HAVE_SPU_COMPILED
#include <rfom/spu_recomp.hpp>
extern const rfom::spu::CompiledSet rfom_spu_compiled;
#endif

extern const rfom::RecompInfo rfom_recomp_info;
namespace rfom::hle {  // (rsx_present_d3d12.cpp: the startup precompile screen to a PNG)
bool precompile_screen_preview(const std::string& png, u32 w, u32 h, u32 done, u32 total, double eta_s, const std::string& user_root,
                               const std::string& game_root, const std::string& elf_path);
}

namespace {

// --start-level <id> [--start-checkpoint <n>] (BCES00001): before booting, set where the
// profile continues ("Continue" in the front end, and game.self's hand-over). PROFILE.SAV
// (13192 bytes, "IGSD"): a 16-byte header with a checksum at +0x0C = the raw CRC-32 register
// (initial ~0, no final inversion) over bytes 16..end; player 0's profile starts at 0xCA0
// (game.self sub_002B233C: buffer + 3216); continue level at +0x4F8 (getContinueLevel_new ->
// sub_00273FD0), checkpoint at +0x4FC (getHighestCheckpointReached -> sub_002741FC).
// The previous file is kept as PROFILE.SAV.<time>.bak.
constexpr int kCampaignLevels[] = {20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62,
                                   70, 71, 72, 80, 81, 82, 90, 91, 100, 101, 110, 111, 112, 120, 121};

constexpr size_t kProfileBytes = 13192;

rfom::u32 profile_crc(const std::vector<unsigned char>& b) {
    rfom::u32 c = 0xFFFFFFFFu;
    for (size_t i = 16; i < kProfileBytes; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c;  // stored without the final inversion
}

// One profile file: the save (13192 bytes) or game.self's cached copy in the system cache
// (/dev_hdd1/caches/BCES00001/PROFILE.SAV: the same 13192 bytes, checksummed alike, then more data).
bool patch_profile(const std::filesystem::path& p, int level, int checkpoint, bool required) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(p, ec)) {
        if (required) std::fprintf(stderr, "--start-level: no profile save at %s (play to the first save point first)\n", p.string().c_str());
        return !required;
    }
    std::vector<unsigned char> b(size_t(fs::file_size(p, ec)));
    if (FILE* f = std::fopen(p.string().c_str(), "rb")) {
        b.resize(std::fread(b.data(), 1, b.size(), f));
        std::fclose(f);
    } else b.clear();
    auto be32 = [&](size_t o) { return rfom::u32(b[o]) << 24 | rfom::u32(b[o + 1]) << 16 | rfom::u32(b[o + 2]) << 8 | b[o + 3]; };
    auto put32 = [&](size_t o, rfom::u32 v) { for (int k = 0; k < 4; k++) b[o + k] = (unsigned char)(v >> (24 - 8 * k)); };
    if (b.size() < kProfileBytes || std::memcmp(b.data(), "IGSD", 4) != 0 || be32(12) != profile_crc(b)) {
        std::fprintf(stderr, "--start-level: %s is not an intact profile save\n", p.string().c_str());
        return false;
    }
    constexpr size_t kProfile = 0xCA0;
    std::fprintf(stderr, "[info] profile %s: continue level %u checkpoint %u -> level %d checkpoint %d\n", p.string().c_str(),
                 be32(kProfile + 0x4F8), be32(kProfile + 0x4FC), level, checkpoint);
    put32(kProfile + 0x4F8, rfom::u32(level));
    put32(kProfile + 0x4FC, rfom::u32(checkpoint));
    put32(12, profile_crc(b));
    fs::path bak = p;
    bak += "." + std::to_string(std::time(nullptr)) + ".bak";
    fs::copy_file(p, bak, fs::copy_options::overwrite_existing, ec);
    if (ec) { std::fprintf(stderr, "--start-level: cannot back up the profile (%s)\n", ec.message().c_str()); return false; }
    fs::path tmp = p;
    tmp += ".tmp";
    FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (!f || std::fwrite(b.data(), 1, b.size(), f) != b.size()) { if (f) std::fclose(f); std::fprintf(stderr, "--start-level: write failed\n"); return false; }
    std::fclose(f);
    fs::rename(tmp, p, ec);
    if (ec) { std::fprintf(stderr, "--start-level: %s\n", ec.message().c_str()); return false; }
    return true;
}

bool set_continue_point(const std::string& user_root, int level, int checkpoint) {
    namespace fs = std::filesystem;
    bool known = false;
    for (int l : kCampaignLevels) known = known || l == level;
    if (!known) {
        std::fprintf(stderr, "--start-level %d: not a campaign level (20-22, 30-32, ..., 110-112, 120, 121)\n", level);
        return false;
    }
    if (checkpoint < 0 || checkpoint > 99) { std::fprintf(stderr, "--start-checkpoint %d: out of range\n", checkpoint); return false; }
    fs::path root = user_root.empty() ? "userdata" : user_root;
    // FoM's profile layout only: other titles (R2, R3) have no BCES00001 profile and are left alone
    std::error_code ec;
    if (!fs::exists(root / "dev_hdd0/home/00000001/savedata/BCES00001_PROFILE", ec)) {
        std::fprintf(stderr, "--start-level: FoM (BCES00001) only; no FoM profile in %s\n", root.string().c_str());
        return false;
    }
    return patch_profile(root / "dev_hdd0/home/00000001/savedata/BCES00001_PROFILE/PROFILE.SAV", level, checkpoint, true) &&
           patch_profile(root / "dev_hdd1/caches/BCES00001/PROFILE.SAV", level, checkpoint, false);
}

}  // namespace

int main(int argc, char** argv) {
    if (!rfom::check_host_cpu()) return 1;
#ifdef RFOM_HAVE_SPU_COMPILED
    // The default since the lockstep verification passed (SPU plan F3, 2026-10-25: 25 M level 1
    // calls, 0 mismatches); RFOM_SPU_INTERP=1 (or RFOM_SPU_RECOMPILED=0) runs the interpreter.
    rfom::spu::register_compiled(&rfom_spu_compiled, true);
#endif
    if (argc > 1 && std::string(argv[1]) == "--spu-bench") return rfom::spu::bench_main(argc - 2, argv + 2);
    rfom::LaunchOptions opts;
    opts.exe_path = argv[0];
    auto forward = [&](int from, int n) { for (int k = from; k < from + n; k++) opts.forward_args.push_back(argv[k]); };
    int start_level = -1, start_checkpoint = 0;
    std::string settings_preview, settings_preview_bg, launcher_preview;
    bool launcher = false;
    std::string preview, preview_size = "1280x720";
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--elf" && i + 1 < argc) opts.elf_path = argv[++i];
        // --precompile-preview <png> [--preview-size WxH]: the startup shader screen (with the disc's art from
        // --user / --game / --elf) drawn at 48 % with a time left, written to the PNG; nothing else runs (from R2)
        else if (a == "--precompile-preview" && i + 1 < argc) preview = argv[++i];
        else if (a == "--preview-size" && i + 1 < argc) preview_size = argv[++i];
        else if (a == "--game" && i + 1 < argc) opts.game_root = argv[++i];
        else if (a == "--user" && i + 1 < argc) opts.user_root = argv[++i];
        else if (a == "--trace") opts.trace_calls = true;
        else if (a == "--list-imports") opts.list_imports = true;
        else if (a == "--trace-ring") { opts.trace_ring = true; forward(i, 1); }
        else if (a == "--trace-ring-funcs") { opts.trace_ring_funcs = true; forward(i, 1); }
        else if (a == "--trace-funcs" && i + 1 < argc) opts.trace_file = argv[++i];
        else if (a == "--trace-syscalls" && i + 1 < argc) { opts.trace_file = argv[++i]; opts.trace_syscalls_only = true; }
        else if (a == "--dump-after" && i + 1 < argc) { forward(i, 2); opts.dump_after_s = rfom::u32(std::stoul(argv[++i])); }
        else if (a == "--quiet") { forward(i, 1); rfom::set_log_level(rfom::Log::Warn); }
        else if (a == "--headless") { forward(i, 1); opts.headless = true; }
        else if (a == "--rsx-capture" && i + 1 < argc) { forward(i, 2); opts.rsx_capture_dir = argv[++i]; }
        else if (a == "--rsx-capture-at" && i + 1 < argc) {  // flip numbers, comma-separated
            forward(i, 2);
            std::string list = argv[++i];
            for (size_t p = 0; p < list.size();) {
                size_t e = list.find(',', p);
                opts.rsx_capture_at.push_back(std::stoull(list.substr(p, e - p)));
                p = e == std::string::npos ? list.size() : e + 1;
            }
        }
        // Set by an exitspawning parent process: the guest's argv (argv[0] first), envp and data block.
        else if (a == "--arg" && i + 1 < argc) opts.guest_argv.push_back(argv[++i]);
        else if (a == "--env" && i + 1 < argc) opts.guest_envp.push_back(argv[++i]);
        else if (a == "--spawn-data" && i + 1 < argc) opts.spawn_data = argv[++i];
        else if (a == "--start-level" && i + 1 < argc) start_level = std::atoi(argv[++i]);
        else if (a == "--start-checkpoint" && i + 1 < argc) start_checkpoint = std::atoi(argv[++i]);
        else if (a == "--settings-preview" && i + 1 < argc) settings_preview = argv[++i];  // the F10 overlay as PNGs (settings.hpp)
        else if (a == "--settings-preview-bg" && i + 1 < argc) settings_preview_bg = argv[++i];
        else if (a == "--launcher") launcher = true;  // the start window first (settings, controls, play)
        else if (a == "--launcher-preview" && i + 1 < argc) launcher_preview = argv[++i];  // its pages as PNGs
        else { std::fprintf(stderr, "unknown argument: %s\n", argv[i]); return 2; }
    }
    if (!preview.empty()) {
        unsigned w = 1280, h = 720;
        if (std::sscanf(preview_size.c_str(), "%ux%u", &w, &h) != 2 || w < 320 || h < 180 || w > 7680 || h > 4320) w = 1280, h = 720;
        return rfom::hle::precompile_screen_preview(preview, w, h, 1236, 2575, 135.0, opts.user_root, opts.game_root, opts.elf_path) ? 0 : 1;
    }
    if (!launcher_preview.empty()) {
        rfom::prepare_launcher(opts);
        rfom::settings::render_launcher_preview(launcher_preview);
        return 0;
    }
    if (launcher && (!opts.headless || std::getenv("RFOM_LAUNCHER_HIDDEN"))) {
        rfom::prepare_launcher(opts);
        if (!rfom::settings::run_launcher()) return 0;
        // The game runs in a process of its own: every switch the settings changed is then there from its start.
        std::vector<std::string> args;
        for (int i = 1; i < argc; i++)
            if (std::string(argv[i]) != "--launcher") args.push_back(argv[i]);
        return rfom::run_self(args);
    }
    if (!settings_preview.empty()) {
        rfom::prepare_launcher(opts);
        rfom::settings::render_preview(settings_preview, settings_preview_bg);
        return 0;
    }
    if (start_level >= 0 && !set_continue_point(opts.user_root, start_level, start_checkpoint)) return 2;
    if (opts.elf_path.empty()) {
        std::fprintf(stderr, "usage: %s --elf <decrypted EBOOT.elf> [--game <game folder>]\n", argv[0]);
        return 2;
    }
    return rfom::run(rfom_recomp_info, opts);
}
