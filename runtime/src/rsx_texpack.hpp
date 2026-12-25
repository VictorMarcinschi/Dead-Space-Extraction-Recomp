// Texture dump / replacement packs (CLAUDE.md "Texture replacement", docs/TEXTURE_PACKS.md;
// docs/ROADMAP.md 9-10).
//
// Every texture the renderer uploads in a supported format gets a stable name from its level-0
// texels in the GPU layout (deswizzled, byte-swapped: the same texture has the same name at any
// address, in any level and run): tex_<w>x<h>_<ff>_<hash> (2D), cube_<w>x<h>_<ff>_<hash> (cube
// maps, all six faces hashed), vol_<w>x<h>x<d>_<ff>_<hash> (3D); ff = the RSX format (FORMAT bits
// 8-15 without LN / UN), hash = hash_level0 below (fixed: pack file names depend on it, never
// change it). RFOM_TEX_DUMP=<dir> writes each new texture once as <dir>/<name>.png (cube faces
// <name>_f<k>.png, 3D slices <name>_z<k>.png; straight RGBA, the channels as the shader's remap
// sees them: A R G B) on a background thread and lists it in <dir>/index.txt. A file <name>.png
// or <name>.dds (cube maps: a cube DDS or <name>_f0..5.png) in RFOM_TEX_PACK=<dir>[;<dir>...]
// (first wins, subfolders included) or in the active button-prompt pack replaces it at any size;
// files load on worker threads (the original is drawn until the replacement is ready).
#pragma once
#include <rfom/runtime.hpp>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace rfom::rsx::texpack {

// A replacement as the GPU gets it: PNGs as B8G8R8A8 (u32 = A << 24 | R << 16 | G << 8 | B) with a
// generated mip chain, DDS files in their own (BC / 8-bit) format with their own mips.
struct Image {
    u32 width = 0, height = 0, faces = 1, mips = 1;
    u32 dxgi = 87;           // DXGI_FORMAT (87 = B8G8R8A8_UNORM)
    u32 block = 0, bpp = 4;  // bytes per 4x4 block (BC formats; 0 = uncompressed), else per texel
    u64 id = 0;              // unique per loaded file version
    std::vector<u8> data;    // subresource face * mips + level, rows packed, one after the other
    std::vector<size_t> offset;
    u32 level_w(u32 m) const { return std::max<u32>(1, width >> m); }
    u32 level_h(u32 m) const { return std::max<u32>(1, height >> m); }
    u32 rows(u32 m) const { return block ? (level_h(m) + 3) / 4 : level_h(m); }
    u32 row_bytes(u32 m) const { return block ? (level_w(m) + 3) / 4 * block : level_w(m) * bpp; }
    const u8* sub(u32 face, u32 m) const { return data.data() + offset[face * mips + m]; }
};

// Level 0 of an uploaded texture in the GPU layout the renderer uploads (rows of texels or of
// 4x4 blocks, byte-swapped to little endian): one image per face (cube maps: 6) or slice (3D).
struct Level0 {
    u32 format = 0, width = 0, height = 0, depth = 1, faces = 1, mips = 1;
    const u8* data = nullptr;
    u32 row_pitch = 0, slice_pitch = 0;  // bytes between rows, between faces / slices
    u32 address = 0;                     // guest address (index only)
};

bool supported(u32 format);  // RSX base format the module can hash / dump
// Chained hash of each row's row_bytes, then of {format, width, height} (2D level 0).
u64 hash_level0(const u8* data, u32 row_pitch, u32 rows, u32 row_bytes, u32 format, u32 width, u32 height);
std::string name(u32 format, u32 width, u32 height, u64 hash);  // a 2D texture's name
std::string name(const Level0& t);                               // any texture's name (hashes it)

bool active();   // something needs the names (dump, a pack or the prompt packs)
// Whether naming this texture can matter: dumping, or a pack has a file of its kind, size and format
// (cheap; hashing every upload for six prompt textures made the game stutter).
bool may_match(const Level0& t);
bool dumping();  // RFOM_TEX_DUMP
// Queues <dir>/<name>.png (+ index.txt line) the first time a name is seen; copies the texels.
void dump(const std::string& name, const Level0& t, u64 flip);
// Keeps the texels of the prompt texture this module redraws (RFOM_PROMPTS); any other texture: nothing.
void keep_original(const std::string& name, const Level0& t);
// In any pack (also the prompt pack not in use).
bool known(const std::string& name);
// The file that replaces the texture now (the current input device's prompt pack, else the first
// RFOM_TEX_PACK directory that has the name) as an id of that file version; 0: none. Cheap.
u64 file_of(const std::string& name);
// That file's image; nullptr: none, or still loading (after a change: the new version is loading;
// the renderer keeps what it has and asks again when epoch() changes).
std::shared_ptr<const Image> find(const std::string& name);
// Changes when a replacement finished loading, a pack file changed (RFOM_TEX_PACK_WATCH) or the
// prompt pack in use changed: the renderer then asks find() again for every named texture.
u32 epoch();
void on_flip();  // publishes finished loads / pack changes; re-reads the active input device
// the keyboard + mouse prompt pack is the one drawn now (cell_pad.cpp r2_prompt_aliases follows it)
bool kbm_prompts();
// Replay: loads replacements on the calling thread at the first find() (deterministic).
void set_inline_loads(bool on);
u64 gpu_cap_bytes();  // RFOM_TEX_PACK_MB (MB of VRAM for replacements, LRU-evicted by the renderer)

} // namespace rfom::rsx::texpack
