// rfom-discdec: decrypts and extracts a PS3 disc image (or a disc drive on
// Windows) using the per-disc key supplied by the user.
//
//   rfom-discdec --iso <image.iso | \\.\E:> [--dkey <file.dkey | hex>] [--check]
//                [--extract <dir> [--only <path>]] [--decrypt-iso <out.iso>]
//
// Without --dkey the image is read as an already decrypted one. No keys are
// contained in this tool. PS3 Blu-ray discs encrypt the data area with
// AES-128-CBC per 2048-byte sector (IV = big-endian sector number); sector 0
// holds the table of unencrypted regions.
#include "disc.hpp"

static int check(Disc& d, Iso& iso) {
    int bad = 0;
    std::vector<u8> data;
    if (auto e = iso.find("PS3_GAME/PARAM.SFO"); e && read_file(d, *e, 4096, data) && data.size() > 20 &&
                                                   std::memcmp(data.data(), "\0PSF", 4) == 0) {
        // print TITLE_ID
        u32 kt = le32(&data[8]), dt = le32(&data[12]), n = le32(&data[16]);
        for (u32 i = 0; i < n; i++) {
            const u8* ent = &data[20 + 16 * i];
            u16 ko = u16(ent[0] | ent[1] << 8);
            u32 ln = le32(ent + 4), doff = le32(ent + 12);
            std::string k(reinterpret_cast<const char*>(&data[kt + ko]));
            if (k == "TITLE_ID" || k == "VERSION" || k == "TITLE")
                std::printf("  %s = %s\n", k.c_str(), std::string(reinterpret_cast<const char*>(&data[dt + doff]), ln).c_str());
        }
    } else {
        std::printf("  PARAM.SFO: not found or unreadable\n"); bad++;
    }
    for (const char* f : {"PS3_GAME/USRDIR/EBOOT.BIN", "PS3_GAME/USRDIR/game.self"}) {
        const Entry* e = iso.find(f);
        if (!e) { std::printf("  %s: not on disc\n", f); continue; }
        bool ok = read_file(d, *e, 16, data) && data.size() >= 4 && std::memcmp(data.data(), "SCE\0", 4) == 0;
        std::printf("  %s: %s\n", f, ok ? "OK (SCE header after decryption)" : "BAD (wrong disc key?)");
        if (!ok) bad++;
    }
    std::printf(bad ? "check FAILED\n" : "check passed: disc key is correct\n");
    return bad ? 1 : 0;
}

static int extract(Disc& d, Iso& iso, const fs::path& out, const std::string& only) {
    auto wanted = [&](const Entry& e) { return only.empty() || e.path == only || e.path.rfind(only + "/", 0) == 0; };
    u64 total = 0, done = 0;
    for (auto& e : iso.entries()) if (!e.dir && wanted(e)) total += e.size();
    for (auto& e : iso.entries()) {
        if (!wanted(e)) continue;
        if (!safe_path(e.path)) { std::fprintf(stderr, "refused the name %s\n", e.path.c_str()); return 1; }
        fs::path p = out / fs::path(reinterpret_cast<const char8_t*>(e.path.c_str()));
        if (e.dir) { fs::create_directories(p); continue; }
        fs::create_directories(p.parent_path());
        std::string err;
        if (!extract_file(d, e, p, err, [&](const u8*, size_t n) { done += n; })) {
            std::fprintf(stderr, "%s: %s\n", p.string().c_str(), err.c_str());
            return 1;
        }
        std::printf("\r  %5.1f%%  %s", total ? 100.0 * double(done) / double(total) : 100.0, e.path.c_str());
        std::fflush(stdout);
    }
    std::printf("\nextracted %llu bytes to %s\n", (unsigned long long)done, out.string().c_str());
    return 0;
}

static int decrypt_iso(Disc& d, u32 sectors, const fs::path& out) {
    std::ofstream f(out, std::ios::binary);
    if (!f) { std::fprintf(stderr, "cannot create %s\n", out.string().c_str()); return 1; }
    std::vector<u8> buf(kSector * 256);
    for (u64 lba = 0; lba < sectors;) {
        u32 n = u32(std::min<u64>(sectors - lba, 256));
        if (!d.read(lba, n, buf.data())) { std::fprintf(stderr, "read error at sector %llu\n", (unsigned long long)lba); return 1; }
        f.write(reinterpret_cast<char*>(buf.data()), std::streamsize(u64(n) * kSector));
        lba += n;
        if ((lba & 0x3FFF) == 0 || lba == sectors) { std::printf("\r  %5.1f%%", 100.0 * double(lba) / sectors); std::fflush(stdout); }
    }
    std::printf("\nwrote %s\n", out.string().c_str());
    return 0;
}

int main(int argc, char** argv) {
    std::string iso_path, key_arg, extract_dir, only, out_iso;
    bool do_check = false, list = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--iso" && i + 1 < argc) iso_path = argv[++i];
        else if (a == "--dkey" && i + 1 < argc) key_arg = argv[++i];
        else if (a == "--extract" && i + 1 < argc) extract_dir = argv[++i];
        else if (a == "--only" && i + 1 < argc) only = argv[++i];
        else if (a == "--decrypt-iso" && i + 1 < argc) out_iso = argv[++i];
        else if (a == "--check") do_check = true;
        else if (a == "--list") list = true;
        else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (iso_path.empty()) {
        std::fprintf(stderr, "usage: rfom-discdec --iso <image.iso|\\\\.\\E:> [--dkey <file|hex>] [--check] [--list] "
                             "[--extract <dir> [--only <path>]] [--decrypt-iso <out.iso>]\n");
        return 2;
    }
    u8 key[16];
    std::string err;
    if (!key_arg.empty() && !parse_key(key_arg, key, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }

    std::unique_ptr<SectorSource> src;
#ifdef _WIN32
    if (iso_path.rfind("\\\\.\\", 0) == 0) {
        auto ds = std::make_unique<DriveSource>(iso_path);
        if (!ds->ok()) { std::fprintf(stderr, "cannot open drive %s\n", iso_path.c_str()); return 1; }
        src = std::move(ds);
    }
#endif
    if (!src) {
        auto fsrc = std::make_unique<FileSource>(iso_path);
        if (!fsrc->ok()) { std::fprintf(stderr, "cannot open %s\n", iso_path.c_str()); return 1; }
        src = std::move(fsrc);
    }
    Disc disc = key_arg.empty() ? Disc(*src) : Disc(*src, key);
    std::memset(key, 0, sizeof(key));
    if (!key_arg.empty() && !disc.init(err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    Iso iso(disc);
    if (!iso.init(err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::printf("disc: %u sectors, %zu unencrypted regions, %zu entries\n", iso.volume_sectors(),
                disc.plain_regions().size(), iso.entries().size());
    if (list)
        for (auto& e : iso.entries())
            std::printf("  %s%s  %llu\n", e.path.c_str(), e.dir ? "/" : "", (unsigned long long)e.size());
    int rc = 0;
    if (do_check || (extract_dir.empty() && out_iso.empty())) rc |= check(disc, iso);
    if (!rc && !extract_dir.empty()) rc |= extract(disc, iso, extract_dir, only);
    if (!rc && !out_iso.empty()) rc |= decrypt_iso(disc, iso.volume_sectors(), out_iso);
    return rc;
}
