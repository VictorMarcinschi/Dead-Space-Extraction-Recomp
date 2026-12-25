// Texture dump / replacement packs (see rsx_texpack.hpp, docs/TEXTURE_PACKS.md).
#include "rsx_texpack.hpp"
#include "modules.hpp"
#include "rsx_d3d12.hpp"
#include "ui_paint.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#endif

namespace rfom::rsx::texpack {

namespace fs = std::filesystem;

namespace {

constexpr u32 kBgra = 87;  // DXGI_FORMAT_B8G8R8A8_UNORM

u32 argb(u32 a, u32 r, u32 g, u32 b) { return a << 24 | r << 16 | g << 8 | b; }
u32 rd16(const u8* p) { return u32(p[0]) | u32(p[1]) << 8; }
u32 rd32(const u8* p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
float rdf32(const u8* p) { float f; std::memcpy(&f, p, 4); return f; }
float half(u32 h) {
    u32 e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? (m ? NAN : INFINITY) : std::ldexp(float(m | 1024), int(e) - 25);
    return h & 0x8000 ? -v : v;
}
u32 unorm8(float f) { return f >= 1.0f ? 255 : f > 0.0f ? u32(f * 255.0f + 0.5f) : 0; }  // (NaN -> 0)

// Bytes per texel / per 4x4 block of the supported RSX formats in the GPU layout, and a name.
struct FormatInfo { u32 bpp, block; const char* name; };
bool format_info(u32 f, FormatInfo& i) {
    switch (f) {
    case 0x81: i = {1, 0, "B8"}; return true;
    case 0x82: i = {2, 0, "A1R5G5B5"}; return true;
    case 0x83: i = {2, 0, "A4R4G4B4"}; return true;
    case 0x84: i = {2, 0, "R5G6B5"}; return true;
    case 0x85: i = {4, 0, "A8R8G8B8"}; return true;
    case 0x9E: i = {4, 0, "D8R8G8B8"}; return true;
    case 0x86: i = {0, 8, "DXT1"}; return true;
    case 0x87: i = {0, 16, "DXT23"}; return true;
    case 0x88: i = {0, 16, "DXT45"}; return true;
    case 0x8B: i = {2, 0, "G8B8"}; return true;
    case 0x94: i = {2, 0, "X16"}; return true;
    case 0x95: i = {4, 0, "Y16X16"}; return true;
    case 0x9A: i = {8, 0, "W16Z16Y16X16_FLOAT"}; return true;
    case 0x9B: i = {16, 0, "W32Z32Y32X32_FLOAT"}; return true;
    case 0x9C: i = {4, 0, "X32_FLOAT"}; return true;
    case 0x9F: i = {4, 0, "Y16X16_FLOAT"}; return true;
    default: return false;
    }
}

// One 4x4 DXT colour block (8 bytes) into px[16]; DXT1 has a 3-colour + transparent mode when c0 <= c1.
void bc_colour(const u8* b, u32 px[16], bool dxt1) {
    u32 c0 = rd16(b), c1 = rd16(b + 2), idx = rd32(b + 4);
    auto expand = [](u32 c, u32& r, u32& g, u32& bl) {
        r = (c >> 11) * 255 / 31;
        g = ((c >> 5) & 63) * 255 / 63;
        bl = (c & 31) * 255 / 31;
    };
    u32 r[4], g[4], bl[4], a[4] = {255, 255, 255, 255};
    expand(c0, r[0], g[0], bl[0]);
    expand(c1, r[1], g[1], bl[1]);
    if (!dxt1 || c0 > c1) {
        r[2] = (2 * r[0] + r[1]) / 3; g[2] = (2 * g[0] + g[1]) / 3; bl[2] = (2 * bl[0] + bl[1]) / 3;
        r[3] = (r[0] + 2 * r[1]) / 3; g[3] = (g[0] + 2 * g[1]) / 3; bl[3] = (bl[0] + 2 * bl[1]) / 3;
    } else {
        r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; bl[2] = (bl[0] + bl[1]) / 2;
        r[3] = g[3] = bl[3] = 0;
        a[3] = 0;
    }
    for (u32 i = 0; i < 16; i++) {
        u32 k = (idx >> (2 * i)) & 3;
        px[i] = argb(a[k], r[k], g[k], bl[k]);
    }
}

// Level 0 (GPU layout) as A R G B: four-channel formats as rsx_remap builds them before the
// CONTROL1 remap; one-channel formats (B8, X16, X32: the shader's layouts 1 and 3) as opaque grey,
// two-channel ones (G8B8, Y16X16: layout 2) as opaque red + green, because a replacement is
// sampled with the original's layout (it reads red, or red and green, only). Float formats are
// clamped to 0..1.
bool to_argb(u32 format, const u8* data, u32 pitch, u32 w, u32 h, std::vector<u32>& out) {
    out.assign(size_t(w) * h, 0);
    if (format >= 0x86 && format <= 0x88) {
        u32 bw = (w + 3) / 4, bh = (h + 3) / 4, bsize = format == 0x86 ? 8 : 16;
        for (u32 by = 0; by < bh; by++)
            for (u32 bx = 0; bx < bw; bx++) {
                const u8* b = data + size_t(by) * pitch + size_t(bx) * bsize;
                u32 px[16];
                bc_colour(format == 0x86 ? b : b + 8, px, format == 0x86);
                if (format == 0x87) {
                    for (u32 i = 0; i < 16; i++) {
                        u32 a4 = (b[i / 2] >> (4 * (i & 1))) & 15;
                        px[i] = (px[i] & 0xFFFFFF) | (a4 * 17) << 24;
                    }
                } else if (format == 0x88) {
                    u32 a0 = b[0], a1 = b[1], al[8] = {a0, a1};
                    if (a0 > a1) for (u32 k = 1; k < 7; k++) al[k + 1] = ((7 - k) * a0 + k * a1) / 7;
                    else {
                        for (u32 k = 1; k < 5; k++) al[k + 1] = ((5 - k) * a0 + k * a1) / 5;
                        al[6] = 0;
                        al[7] = 255;
                    }
                    u64 bits = 0;
                    for (u32 k = 0; k < 6; k++) bits |= u64(b[2 + k]) << (8 * k);
                    for (u32 i = 0; i < 16; i++) px[i] = (px[i] & 0xFFFFFF) | al[(bits >> (3 * i)) & 7] << 24;
                }
                for (u32 i = 0; i < 16; i++) {
                    u32 x = bx * 4 + (i & 3), y = by * 4 + i / 4;
                    if (x < w && y < h) out[size_t(y) * w + x] = px[i];
                }
            }
        return true;
    }
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* q = data + size_t(y) * pitch;
            u32& o = out[size_t(y) * w + x];
            switch (format) {
            case 0x81: { u32 v = q[x]; o = argb(255, v, v, v); break; }
            case 0x8B: { u32 r = q[2 * x], g = q[2 * x + 1]; o = argb(255, r, g, 0); break; }
            case 0x85: o = rd32(q + 4 * x); break;
            case 0x82: { u32 v = rd16(q + 2 * x); o = argb((v >> 15) * 255, ((v >> 10) & 31) * 255 / 31, ((v >> 5) & 31) * 255 / 31, (v & 31) * 255 / 31); break; }
            case 0x83: { u32 v = rd16(q + 2 * x); o = argb((v >> 12) * 17, ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17); break; }
            case 0x84: { u32 v = rd16(q + 2 * x); o = argb(255, (v >> 11) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31); break; }
            case 0x94: { u32 v = rd16(q + 2 * x) >> 8; o = argb(255, v, v, v); break; }
            case 0x95: { u32 r = rd16(q + 4 * x) >> 8, g = rd16(q + 4 * x + 2) >> 8; o = argb(255, r, g, 0); break; }
            case 0x9A: {
                const u8* p = q + 8 * x;
                o = argb(unorm8(half(rd16(p + 6))), unorm8(half(rd16(p))), unorm8(half(rd16(p + 2))), unorm8(half(rd16(p + 4))));
                break;
            }
            case 0x9B: {
                const u8* p = q + 16 * x;
                o = argb(unorm8(rdf32(p + 12)), unorm8(rdf32(p)), unorm8(rdf32(p + 4)), unorm8(rdf32(p + 8)));
                break;
            }
            case 0x9C: { u32 v = unorm8(rdf32(q + 4 * x)); o = argb(255, v, v, v); break; }
            case 0x9F: { u32 r = unorm8(half(rd16(q + 4 * x))), g = unorm8(half(rd16(q + 4 * x + 2))); o = argb(255, r, g, 0); break; }
            default: return false;
            }
        }
    return true;
}

// Mip chain of a B8G8R8A8 level 0, 2x2 box filter per channel (alpha is often a mask, not
// opacity: no weighting).
std::vector<std::vector<u32>> build_mips(std::vector<u32> l0, u32 w, u32 h) {
    std::vector<std::vector<u32>> levels;
    levels.push_back(std::move(l0));
    for (;;) {
        const std::vector<u32>& src = levels.back();
        u32 k = u32(levels.size()) - 1;
        u32 sw = std::max<u32>(1, w >> k), sh = std::max<u32>(1, h >> k);
        if (sw == 1 && sh == 1) return levels;
        u32 dw = std::max<u32>(1, sw / 2), dh = std::max<u32>(1, sh / 2);
        std::vector<u32> dst(size_t(dw) * dh);
        for (u32 y = 0; y < dh; y++)
            for (u32 x = 0; x < dw; x++) {
                u32 sum[4] = {};
                for (u32 dy = 0; dy < 2; dy++)
                    for (u32 dx = 0; dx < 2; dx++) {
                        u32 p = src[size_t(std::min(sh - 1, 2 * y + dy)) * sw + std::min(sw - 1, 2 * x + dx)];
                        for (u32 c = 0; c < 4; c++) sum[c] += (p >> (8 * c)) & 0xFF;
                    }
                dst[size_t(y) * dw + x] = (sum[3] + 2) / 4 << 24 | (sum[2] + 2) / 4 << 16 | (sum[1] + 2) / 4 << 8 | (sum[0] + 2) / 4;
            }
        levels.push_back(std::move(dst));
    }
}

std::atomic<u64> g_image_ids{0};

// B8G8R8A8 faces (level 0 each, all w x h) into an Image with generated mips.
std::shared_ptr<Image> from_bgra(std::vector<std::vector<u32>> faces, u32 w, u32 h) {
    auto img = std::make_shared<Image>();
    img->width = w;
    img->height = h;
    img->faces = u32(faces.size());
    img->dxgi = kBgra;
    img->bpp = 4;
    img->id = ++g_image_ids;
    for (auto& f : faces) {
        auto levels = build_mips(std::move(f), w, h);
        img->mips = u32(levels.size());
        for (auto& l : levels) {
            img->offset.push_back(img->data.size());
            img->data.insert(img->data.end(), reinterpret_cast<const u8*>(l.data()), reinterpret_cast<const u8*>(l.data() + l.size()));
        }
    }
    return img;
}

#ifdef _WIN32
IWICImagingFactory* wic() {
    static thread_local IWICImagingFactory* f = [] {
        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // (already initialised otherwise: fine)
        IWICImagingFactory* p = nullptr;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&p)))) p = nullptr;
        return p;
    }();
    return f;
}

bool load_png(const fs::path& path, std::vector<u32>& px, u32& w, u32& h) {
    IWICImagingFactory* f = wic();
    if (!f) return false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapSource* conv = nullptr;
    bool ok = false;
    UINT uw = 0, uh = 0;
    if (SUCCEEDED(f->CreateDecoderFromFilename(path.wstring().c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame, &conv)) &&
        SUCCEEDED(conv->GetSize(&uw, &uh)) && uw && uh && uw <= 16384 && uh <= 16384) {
        px.resize(size_t(uw) * uh);
        ok = SUCCEEDED(conv->CopyPixels(nullptr, uw * 4, uw * uh * 4, reinterpret_cast<BYTE*>(px.data())));
        w = uw;
        h = uh;
    }
    for (IUnknown* u : {static_cast<IUnknown*>(conv), static_cast<IUnknown*>(frame), static_cast<IUnknown*>(dec)})
        if (u) u->Release();
    return ok;
}

// Straight-alpha RGBA PNG (zlib-compressed by WIC), written to a temporary file and renamed.
bool save_png(const fs::path& path, const std::vector<u32>& px, u32 w, u32 h) {
    IWICImagingFactory* f = wic();
    if (!f) return false;
    fs::path tmp = path;
    tmp += ".tmp";
    IWICStream* s = nullptr;
    IWICBitmapEncoder* e = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    IPropertyBag2* props = nullptr;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    bool ok = SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(tmp.wstring().c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) && SUCCEEDED(e->Initialize(s, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(e->CreateNewFrame(&fr, &props)) && SUCCEEDED(fr->Initialize(props)) && SUCCEEDED(fr->SetSize(w, h)) &&
              SUCCEEDED(fr->SetPixelFormat(&pf)) && pf == GUID_WICPixelFormat32bppBGRA &&
              SUCCEEDED(fr->WritePixels(h, w * 4, w * h * 4, reinterpret_cast<BYTE*>(const_cast<u32*>(px.data())))) &&
              SUCCEEDED(fr->Commit()) && SUCCEEDED(e->Commit());
    for (IUnknown* u : {static_cast<IUnknown*>(props), static_cast<IUnknown*>(fr), static_cast<IUnknown*>(e), static_cast<IUnknown*>(s)})
        if (u) u->Release();
    std::error_code ec;
    if (ok) fs::rename(tmp, path, ec);
    if (!ok || ec) fs::remove(tmp, ec);
    return ok && !ec;
}
#else
bool load_png(const fs::path&, std::vector<u32>&, u32&, u32&) { return false; }
bool save_png(const fs::path& path, const std::vector<u32>& px, u32 w, u32 h) { write_png(path.string(), px, w, h, true); return true; }
#endif

// DDS (legacy or DX10 header): BC1-BC7, 8-bit RGBA / BGRA, RGBA16F / 32F; 2D or a full cube map.
// sRGB formats are read as their UNORM twins (the game shades in gamma space).
std::shared_ptr<Image> load_dds(const fs::path& path, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    std::vector<u8> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (buf.size() < 128 || std::memcmp(buf.data(), "DDS ", 4) != 0) { err = "not a DDS file"; return nullptr; }
    const u8* hd = buf.data() + 4;
    u32 height = rd32(hd + 8), width = rd32(hd + 12), flags = rd32(hd + 4);
    u32 mips = (flags & 0x20000) ? std::max<u32>(1, rd32(hd + 24)) : 1;
    u32 pf = rd32(hd + 76), fourcc = rd32(hd + 80), bits = rd32(hd + 84), rmask = rd32(hd + 88), gmask = rd32(hd + 92), bmask = rd32(hd + 96);
    u32 caps2 = rd32(hd + 108);
    u32 faces = (caps2 & 0x200) ? 6 : 1, dxgi = 0;
    size_t pos = 128;
    if ((caps2 & 0x200) && (caps2 & 0xFC00) != 0xFC00) { err = "cube map without all six faces"; return nullptr; }
    auto cc = [](const char* s) { return u32(u8(s[0])) | u32(u8(s[1])) << 8 | u32(u8(s[2])) << 16 | u32(u8(s[3])) << 24; };
    if (pf & 4) {
        if (fourcc == cc("DXT1")) dxgi = 71;
        else if (fourcc == cc("DXT2") || fourcc == cc("DXT3")) dxgi = 74;
        else if (fourcc == cc("DXT4") || fourcc == cc("DXT5")) dxgi = 77;
        else if (fourcc == cc("ATI1") || fourcc == cc("BC4U")) dxgi = 80;
        else if (fourcc == cc("ATI2") || fourcc == cc("BC5U")) dxgi = 83;
        else if (fourcc == 113) dxgi = 10;  // D3DFMT_A16B16G16R16F
        else if (fourcc == 116) dxgi = 2;   // D3DFMT_A32B32G32R32F
        else if (fourcc == cc("DX10")) {
            if (buf.size() < 148) { err = "truncated DX10 header"; return nullptr; }
            dxgi = rd32(buf.data() + 128);
            u32 misc = rd32(buf.data() + 136), array = rd32(buf.data() + 140);
            if (array != 1) { err = "texture arrays are not supported"; return nullptr; }
            if (misc & 4) faces = 6;
            pos = 148;
        }
    } else if ((pf & 0x40) && bits == 32) {
        if (rmask == 0xFF0000 && gmask == 0xFF00 && bmask == 0xFF) dxgi = (pf & 1) ? 87 : 88;
        else if (rmask == 0xFF && gmask == 0xFF00 && bmask == 0xFF0000) dxgi = 28;
    }
    switch (dxgi) {  // sRGB -> UNORM
    case 72: dxgi = 71; break;
    case 75: dxgi = 74; break;
    case 78: dxgi = 77; break;
    case 99: dxgi = 98; break;
    case 29: dxgi = 28; break;
    case 91: dxgi = 87; break;
    case 93: dxgi = 88; break;
    default: break;
    }
    auto img = std::make_shared<Image>();
    switch (dxgi) {
    case 71: case 80: case 81: img->block = 8; break;
    case 74: case 77: case 83: case 84: case 95: case 96: case 98: img->block = 16; break;
    case 28: case 87: case 88: img->bpp = 4; break;
    case 10: img->bpp = 8; break;
    case 2: img->bpp = 16; break;
    default: err = dxgi ? "DXGI format " + std::to_string(dxgi) + " not supported" : "pixel format not supported"; return nullptr;
    }
    if (!width || !height || width > 16384 || height > 16384) { err = "bad size"; return nullptr; }
    if (faces == 6 && width != height) { err = "cube map faces are not square"; return nullptr; }
    img->width = width;
    img->height = height;
    img->faces = faces;
    img->dxgi = dxgi;
    img->mips = std::min(mips, 1 + u32(std::log2(double(std::max(width, height)))));
    img->id = ++g_image_ids;
    for (u32 f = 0; f < faces; f++)
        for (u32 m = 0; m < mips; m++) {
            size_t n = size_t(img->rows(m)) * img->row_bytes(m);
            if (pos + n > buf.size()) { err = "file shorter than its mip chain"; return nullptr; }
            if (m < img->mips) {
                img->offset.push_back(img->data.size());
                img->data.insert(img->data.end(), buf.begin() + pos, buf.begin() + pos + n);
            }
            pos += n;
        }
    // no mips in the file: generated for the 8-bit formats (BC would need an encoder)
    if (img->mips == 1 && (dxgi == 87 || dxgi == 88 || dxgi == 28) && (width > 1 || height > 1)) {
        std::vector<std::vector<u32>> fs_px(faces);
        for (u32 f = 0; f < faces; f++) {
            fs_px[f].resize(size_t(width) * height);
            std::memcpy(fs_px[f].data(), img->sub(f, 0), fs_px[f].size() * 4);
            for (u32& p : fs_px[f]) {
                if (dxgi == 28) p = (p & 0xFF00FF00u) | (p & 0xFF) << 16 | (p >> 16 & 0xFF);
                if (dxgi == 88) p |= 0xFF000000u;
            }
        }
        return from_bgra(std::move(fs_px), width, height);
    }
    if (img->mips == 1 && img->block)
        log(Log::Warn, "texpack: %s has no mip levels (minified draws alias; save it with mips)", path.string().c_str());
    return img;
}

// A pack file (cube PNGs: the six <name>_f<k>.png next to each other; path = folder / name).
struct File {
    fs::path path;
    u8 kind = 0;     // 0 PNG, 1 DDS, 2 six PNG faces, 16 + d, 32 + d: drawn here for input device d (add_drawn_prompts)
    u64 stamp = 0;   // write time and size (all faces): a change reloads it (RFOM_TEX_PACK_WATCH)
    u64 id() const {  // this version of this file, never 0
        u64 h = 1469598103934665603ull;
        for (wchar_t c : path.native()) h = (h ^ u64(c)) * 1099511628211ull;
        return (h ^ stamp * 0x9E3779B97F4A7C15ull) | 1;
    }
};

// Prompts drawn at run time (ui_glyphs.cpp): the game's own texels of the prompt texture, kept when it is uploaded.
std::mutex g_original_mutex;
std::vector<u32> g_prompt_original;

std::shared_ptr<Image> load_file(const File& f, std::string& err) {
    if (f.kind == 1) return load_dds(f.path, err);
    if (f.kind >= 32) {
        constexpr u32 kSize = 256;
        std::vector<unsigned> px;
        if (!ui::draw_prompt_icon("cross", f.kind - 32u, kSize, px)) { err = "could not draw the button prompt"; return nullptr; }
        std::vector<std::vector<u32>> one(1);
        one[0].assign(px.begin(), px.end());
        return from_bgra(std::move(one), kSize, kSize);
    }
    if (f.kind >= 16) {
        std::vector<unsigned> src, px;
        {
            std::lock_guard l(g_original_mutex);
            src.assign(g_prompt_original.begin(), g_prompt_original.end());
        }
        constexpr u32 kScale = 4;
        if (!ui::draw_prompt_atlas(src, f.kind - 16u, kScale, px)) { err = "could not draw the button prompts"; return nullptr; }
        std::vector<std::vector<u32>> one(1);
        one[0].assign(px.begin(), px.end());
        return from_bgra(std::move(one), 512 * kScale, 256 * kScale);
    }
    u32 n = f.kind == 2 ? 6 : 1, w = 0, h = 0;
    std::vector<std::vector<u32>> faces(n);
    for (u32 k = 0; k < n; k++) {
        fs::path p = f.kind == 2 ? fs::path(f.path.native() + L"_f" + std::to_wstring(k) + L".png") : f.path;
        u32 fw, fh;
        if (!load_png(p, faces[k], fw, fh)) { err = "cannot read " + p.string() + " (not a PNG?)"; return nullptr; }
        if (k && (fw != w || fh != h)) { err = "cube faces of different sizes"; return nullptr; }
        w = fw;
        h = fh;
    }
    if (n == 6 && w != h) { err = "cube map faces are not square"; return nullptr; }
    return from_bgra(std::move(faces), w, h);
}

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(u8(c)));
    return s;
}

// Every replacement file under dir (subfolders too): name -> file. A DDS beats a PNG of the same
// name; of two equal kinds the first path in sort order wins (the other is reported).
std::unordered_map<std::string, File> scan_dir(const fs::path& dir, bool quiet) {
    std::unordered_map<std::string, File> files;
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return files;
    std::vector<fs::path> all;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) all.push_back(it->path());
    std::sort(all.begin(), all.end());
    for (const fs::path& p : all) {
        std::string ext = lower(p.extension().string()), stem = p.stem().string();
        File f;
        f.path = p;
        if (ext == ".dds") f.kind = 1;
        else if (ext != ".png") continue;
        u32 face = 0;
        if (!f.kind && stem.rfind("cube_", 0) == 0 && stem.size() > 3 && stem[stem.size() - 3] == '_' && stem[stem.size() - 2] == 'f' &&
            stem.back() >= '0' && stem.back() <= '5') {
            face = u32(stem.back() - '0');
            stem.resize(stem.size() - 3);
            f.kind = 2;
            f.path = p.parent_path() / stem;
        }
        if (stem.rfind("tex_", 0) != 0 && stem.rfind("cube_", 0) != 0) continue;  // (vol_: 3D, not replaceable)
        u64 stamp = u64(fs::last_write_time(p, ec).time_since_epoch().count()) ^ u64(fs::file_size(p, ec)) << 40;
        f.stamp = stamp * (face + 1);
        auto [it, fresh] = files.emplace(stem, f);
        if (fresh) continue;
        File& o = it->second;
        if (f.kind == 2 && o.kind == 2 && o.path == f.path) o.stamp ^= f.stamp;  // another face
        else if (f.kind == 1 && o.kind != 1) o = f;
        else if (!(o.kind == 1 && f.kind != 1) && !quiet)
            log(Log::Warn, "texpack: %s: %s is replaced by %s already, ignored", stem.c_str(), p.string().c_str(), o.path.string().c_str());
    }
    return files;
}

struct Pack {
    std::string label;
    fs::path dir;
    std::unordered_map<std::string, File> files;
    void scan() {
        files = scan_dir(dir, false);
        if (!dir.empty()) log(Log::Info, "texpack: %zu replacement texture(s) in %s (%s)", files.size(), dir.string().c_str(), label.c_str());
    }
};

// A loaded file (by path): the image, kept least-recently-used under the CPU cap.
struct Entry {
    std::shared_ptr<const Image> img;
    u64 stamp = 0;     // file version of img / of the failed load
    bool loading = false, failed = false;
    u64 used = 0;      // LRU tick
    size_t bytes = 0;
};

struct DumpJob {
    std::string name;
    Level0 t;           // data = nullptr: the texels are in `bytes` (rows packed, images one after the other)
    std::vector<u8> bytes;
    u32 row_bytes = 0, rows = 0;
    u64 flip = 0;
    s32 level = -1;
};

enum { kXbox, kKbm, kPs, kPacks };  // button-prompt packs

struct State {
    std::mutex m;  // packs, cache, queue
    std::condition_variable cv;
    Pack packs[kPacks];         // button prompts (RFOM_PROMPTS)
    std::vector<Pack> generic;  // RFOM_TEX_PACK, in priority order
    std::unordered_map<std::string, Entry> cache;
    std::deque<std::pair<std::string, File>> queue;
    std::once_flag loaders;
    size_t cpu_bytes = 0, cpu_cap = 0;
    u64 gpu_cap = 0, tick = 0, loads = 0;
    bool inline_loads = false, watch = false;
    std::atomic<bool> changed{false};  // a load finished / a pack file changed: epoch at the next flip
    std::atomic<u32> epoch{0};

    fs::path dump_dir;
    std::unordered_set<std::string> dumped;  // FIFO thread only
    std::mutex dm;
    std::condition_variable dcv;
    std::deque<DumpJob> dumps;
    size_t dump_bytes = 0;  // queued (dm)
    u64 dumped_count = 0, dump_drops = 0;
    std::once_flag dumper;

    int mode = 3;      // RFOM_PROMPTS: 0 off, 1 xbox, 2 kbm, 3 auto, 4 ps
    int prompts = -1;  // prompt pack in use (kXbox / kKbm / kPs), -1 none
    bool drawn = false;  // the prompt texture is drawn here for the device (unless RFOM_PROMPTS=0)
    // The drawn prompt texture as a file of each prompt pack (a real file of that name wins).
    void add_drawn_prompts() {
        static const struct { int pack; u8 device; const char* path; } k[] = {
            {kXbox, 2, "drawn prompts/xbox"}, {kKbm, 1, "drawn prompts/keyboard + mouse"}, {kPs, 3, "drawn prompts/playstation"}};
        for (const auto& d : k) {
            File f;
            f.path = d.path;
            f.kind = u8(16 + d.device);
            f.stamp = 1;
            packs[d.pack].files.emplace(ui::kPromptAtlas, f);
            f.path = std::string(d.path) + ", action";
            f.kind = u8(32 + d.device);
            packs[d.pack].files.emplace(ui::kPromptAction, f);
        }
    }
    bool any = false;
    // The names in all packs up to the hash ("tex_52x52_87_"): only uploads of such a shape are
    // hashed when nothing is dumped (live run 135: with the six prompt textures every upload was
    // hashed — the FIFO thread 29 % in hash_level0, stutter wherever textures stream).
    std::unordered_set<std::string> shapes;  // (m)
    void rebuild_shapes() {
        shapes.clear();
        auto add = [&](const Pack& p) {
            for (auto& [k, f] : p.files)
                if (size_t u = k.rfind('_'); u != std::string::npos) shapes.insert(k.substr(0, u + 1));
        };
        for (Pack& p : packs) add(p);
        for (Pack& p : generic) add(p);
    }

    State() {
        if (const char* e = std::getenv("RFOM_TEX_DUMP"); e && *e) {
            dump_dir = e;
            std::error_code ec;
            fs::create_directories(dump_dir, ec);
            // names an earlier run dumped here already (index.txt: the name is the first word)
            std::ifstream idx(dump_dir / "index.txt");
            for (std::string line; std::getline(idx, line);)
                if (!line.empty() && line[0] != '#') dumped.insert(line.substr(0, line.find(' ')));
            log(Log::Info, "texpack: dumping new textures to %s (%zu already in its index.txt)", dump_dir.string().c_str(), dumped.size());
        }
        if (const char* e = std::getenv("RFOM_PROMPTS")) {
            std::string v = e;
            mode = v == "off" || v == "0" ? 0 : v == "xbox" ? 1 : v == "kbm" ? 2 : v == "ps" ? 4 : 3;
        }
        if (mode) {
            const char* base = std::getenv("RFOM_PROMPTS_DIR");
            fs::path root = base && *base ? fs::path(base) : fs::path("gamedata") / "prompts";
            packs[kXbox] = {"prompts, gamepad", root / "xbox"};
            packs[kKbm] = {"prompts, keyboard + mouse", root / "kbm"};
            packs[kPs] = {"prompts, PlayStation", root / "ps"};
            drawn = hle::sfo_string("TITLE_ID") == "NPEB00347";  // (RFOM_PROMPTS=0: the game keeps its own icons)
        }
        if (const char* e = std::getenv("RFOM_TEX_PACK"); e && *e) {
            std::string v = e;
            for (size_t p = 0; p <= v.size();) {
                size_t q = v.find(';', p);
                if (q == std::string::npos) q = v.size();
                if (q > p) generic.push_back({"RFOM_TEX_PACK " + std::to_string(generic.size() + 1), v.substr(p, q - p)});
                p = q + 1;
            }
        }
        for (Pack& p : packs) p.scan();
        for (Pack& p : generic) p.scan();
        if (drawn) add_drawn_prompts();
        rebuild_shapes();
        const char* mb = std::getenv("RFOM_TEX_PACK_MB");
        gpu_cap = u64(std::max(64.0, mb && *mb ? std::atof(mb) : 2048.0)) << 20;
        cpu_cap = size_t(std::max<u64>(gpu_cap / 2, 256ull << 20));
        const char* w = std::getenv("RFOM_TEX_PACK_WATCH");
        watch = w && *w && *w != '0';
        any = !dump_dir.empty();
        for (Pack& p : packs) any |= !p.files.empty();
        for (Pack& p : generic) any |= !p.files.empty() || watch;
        if (mode == 1) prompts = kXbox;
        if (mode == 2) prompts = kKbm;
        if (mode == 4) prompts = kPs;
        if (watch && !generic.empty()) {
            log(Log::Info, "texpack: watching the pack directories for changes (RFOM_TEX_PACK_WATCH)");
            std::thread([this] { watch_loop(); }).detach();
        }
    }

    const File* lookup(const std::string& name) {
        if (prompts >= 0)
            if (auto it = packs[prompts].files.find(name); it != packs[prompts].files.end()) return &it->second;
        for (Pack& p : generic)
            if (auto it = p.files.find(name); it != p.files.end()) return &it->second;
        return nullptr;
    }

    // (m held) the image of f into the cache; drops least recently used images above the CPU cap
    void store(const std::string& key, const File& f, std::shared_ptr<Image> img, const std::string& err) {
        Entry& e = cache[key];
        e.loading = false;
        e.stamp = f.stamp;
        e.failed = !img;
        if (img) {
            cpu_bytes -= e.bytes;
            e.bytes = img->data.size();
            cpu_bytes += e.bytes;
            e.img = std::move(img);
            if (++loads <= 20 || loads % 100 == 0)
                log(Log::Info, "texpack: %s (%ux%u%s, %u mips) loaded (%llu so far)", f.path.string().c_str(), e.img->width, e.img->height,
                    e.img->faces == 6 ? " cube" : "", e.img->mips, (unsigned long long)loads);
        } else {
            log(Log::Warn, "texpack: %s: %s", f.path.string().c_str(), err.c_str());
        }
        while (cpu_bytes > cpu_cap) {
            auto victim = cache.end();
            for (auto it = cache.begin(); it != cache.end(); ++it)
                if (it->second.img && !it->second.loading && it->first != key && (victim == cache.end() || it->second.used < victim->second.used))
                    victim = it;
            if (victim == cache.end()) break;
            cpu_bytes -= victim->second.bytes;
            cache.erase(victim);
        }
        changed = true;
    }

    void load_loop() {
        for (;;) {
            std::pair<std::string, File> job;
            {
                std::unique_lock l(m);
                cv.wait(l, [&] { return !queue.empty(); });
                job = std::move(queue.front());
                queue.pop_front();
            }
            std::string err;
            auto img = load_file(job.second, err);
            std::lock_guard l(m);
            store(job.first, job.second, std::move(img), err);
        }
    }

    void dump_loop() {
        std::ofstream idx(dump_dir / "index.txt", std::ios::app);
        if (idx.tellp() == 0)
            idx << "# texture dump index (docs/TEXTURE_PACKS.md): name format=<RSX format> size=<w>x<h>[x<depth>] [faces=6] mips=<n> "
                   "address=<guest address> flip=<first seen> level=<level pack, -1 = front end>\n";
        for (;;) {
            DumpJob j;
            {
                std::unique_lock l(dm);
                dcv.wait(l, [&] { return !dumps.empty(); });
                j = std::move(dumps.front());
                dumps.pop_front();
            }
            const u32 images = j.t.faces * j.t.depth;
            const size_t image_bytes = size_t(j.row_bytes) * j.rows;
            bool ok = true;
            std::vector<u32> px;
            for (u32 k = 0; k < images && ok; k++) {
                std::string file = j.name;
                if (j.t.faces == 6) file += "_f" + std::to_string(k);
                else if (j.t.depth > 1) file += "_z" + std::to_string(k);
                fs::path p = dump_dir / (file + ".png");
                std::error_code ec;
                if (fs::exists(p, ec)) continue;
                ok = to_argb(j.t.format, j.bytes.data() + k * image_bytes, j.row_bytes, j.t.width, j.t.height, px) &&
                     save_png(p, px, j.t.width, j.t.height);
            }
            FormatInfo fi{};
            format_info(j.t.format, fi);
            char line[320];
            std::snprintf(line, sizeof line, "%s format=%02X %s size=%ux%u%s%s mips=%u address=%08X flip=%llu level=%d\n", j.name.c_str(),
                          j.t.format, fi.name, j.t.width, j.t.height, j.t.depth > 1 ? ("x" + std::to_string(j.t.depth)).c_str() : "",
                          j.t.faces == 6 ? " faces=6" : "", j.t.mips, j.t.address, (unsigned long long)j.flip, j.level);
            if (ok) {
                idx << line << std::flush;
                std::lock_guard l(dm);
                dump_bytes -= j.bytes.size();
                if (++dumped_count % 200 == 1) log(Log::Info, "texpack: %llu texture(s) dumped", (unsigned long long)dumped_count);
            } else {
                log(Log::Warn, "texpack: could not write the dump of %s", j.name.c_str());
                std::lock_guard l(dm);
                dump_bytes -= j.bytes.size();
            }
        }
    }

    // RFOM_TEX_PACK_WATCH: rescans the packs after any change below their directories (300 ms
    // after the last one: editors write in several steps) and marks changed names for reloading.
    void watch_loop() {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        SetThreadDescription(GetCurrentThread(), L"texpack watch");
        std::vector<HANDLE> hs;
        auto arm = [&](const fs::path& d) {
            std::error_code ec;
            if (d.empty() || !fs::is_directory(d, ec) || hs.size() >= MAXIMUM_WAIT_OBJECTS) return;
            HANDLE h = FindFirstChangeNotificationW(d.wstring().c_str(), TRUE,
                                                    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE |
                                                        FILE_NOTIFY_CHANGE_LAST_WRITE);
            if (h != INVALID_HANDLE_VALUE) hs.push_back(h);
        };
        for (Pack& p : packs) arm(p.dir);
        for (Pack& p : generic) arm(p.dir);
        if (hs.empty()) { log(Log::Warn, "texpack: RFOM_TEX_PACK_WATCH: no pack directory to watch"); return; }
        const DWORD n = DWORD(hs.size());
        for (;;) {
            DWORD r = WaitForMultipleObjects(n, hs.data(), FALSE, INFINITE);
            if (r >= WAIT_OBJECT_0 + n) { precise_sleep_for(std::chrono::seconds(1)); continue; }
            FindNextChangeNotification(hs[r - WAIT_OBJECT_0]);
            for (;;) {
                DWORD q = WaitForMultipleObjects(n, hs.data(), FALSE, 300);
                if (q >= WAIT_OBJECT_0 + n) break;
                FindNextChangeNotification(hs[q - WAIT_OBJECT_0]);
            }
            rescan();
        }
#endif
    }

    void rescan() {
        auto diff = [](const std::unordered_map<std::string, File>& a, const std::unordered_map<std::string, File>& b) {
            size_t n = 0;
            for (auto& [k, f] : a)
                if (auto it = b.find(k); it == b.end() || it->second.stamp != f.stamp || it->second.path != f.path) n++;
            for (auto& [k, f] : b)
                if (!a.count(k)) n++;
            return n;
        };
        std::vector<std::unordered_map<std::string, File>> fresh_prompts, fresh;
        for (Pack& p : packs) fresh_prompts.push_back(scan_dir(p.dir, true));
        for (Pack& p : generic) fresh.push_back(scan_dir(p.dir, true));
        std::lock_guard l(m);
        size_t n = 0;
        for (u32 i = 0; i < kPacks; i++) {
            n += diff(packs[i].files, fresh_prompts[i]);
            packs[i].files = std::move(fresh_prompts[i]);
        }
        if (drawn) add_drawn_prompts();
        for (size_t i = 0; i < generic.size(); i++) {
            n += diff(generic[i].files, fresh[i]);
            generic[i].files = std::move(fresh[i]);
        }
        if (!n) return;
        rebuild_shapes();
        log(Log::Info, "texpack: %zu pack file(s) added, changed or removed: textures using them reload", n);
        changed = true;
    }
};

State& st() {
    static State s;
    return s;
}

} // namespace

bool supported(u32 f) {
    FormatInfo i;
    return format_info(f, i);
}

// 8 bytes per step (the renderer's hash_words); fixed for good: pack file names are made of it
static u64 words(const u8* p, size_t n, u64 h) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 29);
}

u64 hash_level0(const u8* data, u32 row_pitch, u32 rows, u32 row_bytes, u32 format, u32 width, u32 height) {
    u64 h = 0x9E3779B97F4A7C15ull;
    for (u32 y = 0; y < rows; y++) h = words(data + size_t(y) * row_pitch, row_bytes, h);
    const u32 meta[3] = {format, width, height};
    return words(reinterpret_cast<const u8*>(meta), sizeof meta, h);
}

std::string name(u32 format, u32 w, u32 h, u64 hash) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "tex_%ux%u_%02X_%016llX", w, h, format, (unsigned long long)hash);
    return buf;
}

std::string name(const Level0& t) {
    FormatInfo fi;
    if (!format_info(t.format, fi)) return {};
    u32 rows = fi.block ? (t.height + 3) / 4 : t.height, row_bytes = fi.block ? (t.width + 3) / 4 * fi.block : t.width * fi.bpp;
    if (t.faces == 1 && t.depth == 1) return name(t.format, t.width, t.height, hash_level0(t.data, t.row_pitch, rows, row_bytes, t.format, t.width, t.height));
    // cube maps / 3D: the rows of every face / slice in order, then {format, w, h, faces | depth << 8}
    u64 h = 0x9E3779B97F4A7C15ull;
    for (u32 k = 0; k < t.faces * t.depth; k++)
        for (u32 y = 0; y < rows; y++) h = words(t.data + size_t(k) * t.slice_pitch + size_t(y) * t.row_pitch, row_bytes, h);
    const u32 meta[4] = {t.format, t.width, t.height, t.faces | t.depth << 8};
    h = words(reinterpret_cast<const u8*>(meta), sizeof meta, h);
    char buf[80];
    if (t.faces == 6) std::snprintf(buf, sizeof buf, "cube_%ux%u_%02X_%016llX", t.width, t.height, t.format, (unsigned long long)h);
    else std::snprintf(buf, sizeof buf, "vol_%ux%ux%u_%02X_%016llX", t.width, t.height, t.depth, t.format, (unsigned long long)h);
    return buf;
}

bool active() { return st().any; }

bool may_match(const Level0& t) {
    State& s = st();
    if (!s.dump_dir.empty()) return true;  // every name is needed
    char buf[64];
    if (t.faces == 6) std::snprintf(buf, sizeof buf, "cube_%ux%u_%02X_", t.width, t.height, t.format);
    else if (t.depth > 1) std::snprintf(buf, sizeof buf, "vol_%ux%ux%u_%02X_", t.width, t.height, t.depth, t.format);
    else std::snprintf(buf, sizeof buf, "tex_%ux%u_%02X_", t.width, t.height, t.format);
    std::lock_guard l(s.m);
    return s.shapes.count(buf) != 0;
}
bool dumping() { return !st().dump_dir.empty(); }

void dump(const std::string& name, const Level0& t, u64 flip) {
    State& s = st();
    if (s.dumped.count(name)) return;
    FormatInfo fi;
    if (!format_info(t.format, fi)) return;
    DumpJob j;
    j.rows = fi.block ? (t.height + 3) / 4 : t.height;
    j.row_bytes = fi.block ? (t.width + 3) / 4 * fi.block : t.width * fi.bpp;
    const u32 images = t.faces * t.depth;
    const size_t bytes = size_t(j.row_bytes) * j.rows * images;
    {
        std::lock_guard l(s.dm);
        if (s.dump_bytes + bytes > (512ull << 20)) {  // the encoder is behind: try again at the next upload
            if (s.dump_drops++ % 100 == 0) log(Log::Info, "texpack: dump queue full (512 MB), %llu texture(s) postponed", (unsigned long long)s.dump_drops);
            return;
        }
        s.dump_bytes += bytes;
    }
    s.dumped.insert(name);
    j.name = name;
    j.t = t;
    j.t.data = nullptr;
    j.bytes.resize(bytes);
    for (u32 k = 0; k < images; k++)
        for (u32 y = 0; y < j.rows; y++)
            std::memcpy(j.bytes.data() + (size_t(k) * j.rows + y) * j.row_bytes, t.data + size_t(k) * t.slice_pitch + size_t(y) * t.row_pitch, j.row_bytes);
    j.flip = flip;
    j.level = hle::fs_current_level();
    std::call_once(s.dumper, [&s] {
        std::thread([&s] {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            SetThreadDescription(GetCurrentThread(), L"texpack dump");
#endif
            s.dump_loop();
        }).detach();
    });
    {
        std::lock_guard l(s.dm);
        s.dumps.push_back(std::move(j));
    }
    s.dcv.notify_one();
}

void keep_original(const std::string& name, const Level0& t) {
    if (!st().drawn || name != ui::kPromptAtlas) return;
    std::lock_guard l(g_original_mutex);
    if (g_prompt_original.empty() && !to_argb(t.format, t.data, t.row_pitch, t.width, t.height, g_prompt_original)) g_prompt_original.clear();
}

bool known(const std::string& name) {
    State& s = st();
    std::lock_guard l(s.m);
    for (Pack& p : s.packs)
        if (p.files.count(name)) return true;
    for (Pack& p : s.generic)
        if (p.files.count(name)) return true;
    return false;
}

u64 file_of(const std::string& name) {
    State& s = st();
    std::lock_guard l(s.m);
    const File* f = s.lookup(name);
    return f ? f->id() : 0;
}

std::shared_ptr<const Image> find(const std::string& name) {
    State& s = st();
    std::unique_lock l(s.m);
    const File* f = s.lookup(name);
    if (!f) return nullptr;
    std::string key = f->path.string();
    Entry& e = s.cache[key];
    e.used = ++s.tick;
    if (e.stamp == f->stamp && (e.img || e.failed) && !e.loading) return e.failed ? nullptr : e.img;
    if (e.loading) return nullptr;
    File file = *f;
    if (s.inline_loads) {
        std::string err;
        auto img = load_file(file, err);
        s.store(key, file, img, err);
        return img;
    }
    e.loading = true;
    s.queue.emplace_back(key, file);
    std::call_once(s.loaders, [&s] {
        for (int i = 0; i < 2; i++)
            std::thread([&s] {
#ifdef _WIN32
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                SetThreadDescription(GetCurrentThread(), L"texpack load");
#endif
                s.load_loop();
            }).detach();
    });
    l.unlock();
    s.cv.notify_one();
    return nullptr;
}

u32 epoch() { return st().epoch.load(std::memory_order_relaxed); }

void set_inline_loads(bool on) { st().inline_loads = on; }
u64 gpu_cap_bytes() { return st().gpu_cap; }

void on_flip() {
    State& s = st();
    if (s.changed.exchange(false)) s.epoch++;
    if (s.mode != 3 || (s.packs[kXbox].files.empty() && s.packs[kKbm].files.empty() && s.packs[kPs].files.empty())) return;
    // The device that moved last (cell_pad.cpp): 1 keyboard / mouse, 2 Xbox, 3 PlayStation, 4 other
    // gamepad (Xbox glyphs), 0 nothing yet (keyboard / mouse glyphs: a PC game starts with PC
    // prompts). With RFOM_PAD_CLASSIC=1 a gamepad keeps the PS3 layout, so its prompts from a folder are
    // the game's own; the drawn ones know the layout.
    static const bool classic = [] { const char* e = std::getenv("RFOM_PAD_CLASSIC"); return e && *e && *e != '0'; }();
    u32 dev = hle::pad0_prompt_device();
    // RFOM_PROMPTS_SCRIPT="<flip>:<kbm|xbox|ps|none>,..." (testing, headless runs have no input
    // device): from that flip on the device counts as that one.
    static const std::vector<std::pair<u64, u32>> script = [] {
        std::vector<std::pair<u64, u32>> v;
        if (const char* e = std::getenv("RFOM_PROMPTS_SCRIPT"))
            for (std::string item, all = e; !all.empty();) {
                size_t c = all.find(',');
                item = all.substr(0, c);
                all = c == std::string::npos ? "" : all.substr(c + 1);
                size_t k = item.find(':');
                if (k == std::string::npos) continue;
                std::string d = item.substr(k + 1);
                v.push_back({std::strtoull(item.c_str(), nullptr, 10), d == "kbm" ? 1u : d == "xbox" ? 2u : d == "ps" ? 3u : 0u});
            }
        return v;
    }();
    static u64 flips = 0;
    flips++;
    for (auto& [at, d] : script)
        if (flips >= at) dev = d;
    int want = dev <= 1 ? kKbm : classic && !s.drawn ? -1 : dev == 3 ? kPs : kXbox;
    if (want >= 0 && s.packs[want].files.empty()) want = -1;
    if (want == s.prompts) return;
    {
        std::lock_guard l(s.m);
        s.prompts = want;
    }
    s.epoch++;
    log(Log::Info, "texpack: button prompts %s", want >= 0 ? s.packs[want].label.c_str() : "PS3 (the game's own)");
}

bool kbm_prompts() { return st().prompts == kKbm; }

} // namespace rfom::rsx::texpack
