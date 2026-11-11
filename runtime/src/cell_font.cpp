// cellFont / cellFontFT: the system font library. Killzone 2 (2026-11-10) uses it only as a fallback that turns
// single characters of the system fontset into glyph outlines (EBOOT sub_00043AE8: load the font modules, init,
// open a fontset, scale, metrics of 'M'; sub_00043DB0: cellFontGenerateCharGlyph for one code, convert, delete).
// The PS3's fonts are in the console's firmware, which the project does not have, so the library is "installed,
// without glyphs": initialisation, fontsets and scales work, glyph metrics and glyph generation answer "glyph not
// supported" (the game's path for a missing glyph) and the codes asked for are logged.
// Error values: the SDK's cell/font/error.h; the game only tests for nonzero.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <rfom/runtime.hpp>
#include <atomic>
#include <mutex>

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 CELL_FONT_ERROR_INVALID_PARAMETER = 0x80540002, CELL_FONT_ERROR_UNINITIALIZED = 0x80540003,
              CELL_FONT_ERROR_ALREADY_INITIALIZED = 0x80540006, CELL_FONT_ERROR_NO_SUPPORT_GLYPH = 0x80540012;

std::mutex g_mutex;
bool g_initialised = false;
u32 g_library = 0;            // the CellFontLibrary handle cellFontInitLibraryFreeType hands out
std::atomic<u32> g_glyph_requests{0};

// cellFontInitializeWithRevision(u64 revisionFlags, CellFontConfig* config)
void cellFontInitializeWithRevision(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!ctx.r[4]) { ctx.r[3] = CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    if (g_initialised) { ctx.r[3] = CELL_FONT_ERROR_ALREADY_INITIALIZED; return; }
    g_initialised = true;
    log(Log::Info, "cellFontInitializeWithRevision(%llX): system fonts are not available (no glyphs)", (unsigned long long)ctx.r[3]);
    ctx.r[3] = CELL_OK;
}
void cellFontEnd(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_OK : CELL_FONT_ERROR_UNINITIALIZED;
    g_initialised = false;
}

// cellFontInitLibraryFreeTypeWithRevision(u64 revisionFlags, CellFontLibraryConfigFT* config, const CellFontLibrary** lib)
void cellFontInitLibraryFreeTypeWithRevision(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_mutex);
    const u32 lib = u32(ctx.r[5]);
    if (!g_initialised) { ctx.r[3] = CELL_FONT_ERROR_UNINITIALIZED; return; }
    if (!lib) { ctx.r[3] = CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    if (!g_library) g_library = rfom::mem::alloc(0x40, 16);  // opaque to the game: it only hands the pointer back
    st32(base, lib, g_library);
    ctx.r[3] = CELL_OK;
}
// cellFontEndLibrary(const CellFontLibrary* lib)
void cellFontEndLibrary(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) && u32(ctx.r[3]) == g_library ? CELL_OK : CELL_FONT_ERROR_INVALID_PARAMETER; }

// cellFontOpenFontset(const CellFontLibrary* lib, CellFontType* type, CellFont* font): the game zeroed the CellFont;
// it stays zeroed (nothing reads it but this library).
void cellFontOpenFontset(PPUContext& ctx, u8* base) {
    const u32 lib = u32(ctx.r[3]), type = u32(ctx.r[4]), font = u32(ctx.r[5]);
    if (!g_initialised) { ctx.r[3] = CELL_FONT_ERROR_UNINITIALIZED; return; }
    if (!lib || !type || !font) { ctx.r[3] = CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    log(Log::Info, "cellFontOpenFontset(type %08X map %08X): opened without glyphs", ld32(base, type), ld32(base, type + 4));
    ctx.r[3] = CELL_OK;
}
void cellFontCloseFont(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) ? CELL_OK : CELL_FONT_ERROR_INVALID_PARAMETER; }
// cellFontSetScalePixel(CellFont* font, float w [f1], float h [f2])
void cellFontSetScalePixel(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) ? CELL_OK : CELL_FONT_ERROR_INVALID_PARAMETER; }

void note_glyph(const char* what, u32 code) {
    const u32 n = g_glyph_requests.fetch_add(1);
    if (n < 32) log(Log::Info, "%s(U+%04X): no system font glyph%s", what, code, n == 31 ? " (further requests not logged)" : "");
}
// cellFontGetCharGlyphMetrics(CellFont* font, u32 code, CellFontGlyphMetrics* metrics)
void cellFontGetCharGlyphMetrics(PPUContext& ctx, u8*) {
    if (!u32(ctx.r[3]) || !u32(ctx.r[5])) { ctx.r[3] = CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    note_glyph("cellFontGetCharGlyphMetrics", u32(ctx.r[4]));
    ctx.r[3] = CELL_FONT_ERROR_NO_SUPPORT_GLYPH;
}
// cellFontGenerateCharGlyph(CellFont* font, u32 code, CellFontGlyph** glyph)
void cellFontGenerateCharGlyph(PPUContext& ctx, u8* base) {
    if (!u32(ctx.r[3]) || !u32(ctx.r[5])) { ctx.r[3] = CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    st32(base, u32(ctx.r[5]), 0);
    note_glyph("cellFontGenerateCharGlyph", u32(ctx.r[4]));
    ctx.r[3] = CELL_FONT_ERROR_NO_SUPPORT_GLYPH;
}
// cellFontDeleteGlyph(CellFont* font, CellFontGlyph* glyph): no glyph was ever generated.
void cellFontDeleteGlyph(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) && u32(ctx.r[4]) ? CELL_OK : CELL_FONT_ERROR_INVALID_PARAMETER; }

} // namespace

void register_cell_font() {
    const char* m = "cellFont";
    register_import(m, "cellFontInitializeWithRevision", cellFontInitializeWithRevision);
    register_import(m, "cellFontEnd", cellFontEnd);
    register_import(m, "cellFontEndLibrary", cellFontEndLibrary);
    register_import(m, "cellFontOpenFontset", cellFontOpenFontset);
    register_import(m, "cellFontCloseFont", cellFontCloseFont);
    register_import(m, "cellFontSetScalePixel", cellFontSetScalePixel);
    register_import(m, "cellFontGetCharGlyphMetrics", cellFontGetCharGlyphMetrics);
    register_import(m, "cellFontGenerateCharGlyph", cellFontGenerateCharGlyph);
    register_import(m, "cellFontDeleteGlyph", cellFontDeleteGlyph);
    register_import("cellFontFT", "cellFontInitLibraryFreeTypeWithRevision", cellFontInitLibraryFreeTypeWithRevision);
}

} // namespace rfom::hle
