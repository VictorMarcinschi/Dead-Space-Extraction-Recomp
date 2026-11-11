// PARAM.SFO reader/writer: the game's own metadata (title id, parental level, ...)
// from the user's disc, and the SFO files of game data and save data.
// The format is little-endian:
//   header { u32 magic "\0PSF", u32 version, u32 key_table, u32 data_table, u32 count }
//   entry  { u16 key_offset, u16 format, u32 length, u32 max_length, u32 data_offset }
// Keys are sorted; each value occupies max_length bytes of the data table.
#include "modules.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace rfom::hle {

namespace {
Sfo g_game;

u32 le32(const u8* p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
u16 le16(const u8* p) { return u16(p[0] | p[1] << 8); }
void put32(std::vector<u8>& d, u32 v) { for (int i = 0; i < 4; i++) d.push_back(u8(v >> (8 * i))); }
void put16(std::vector<u8>& d, u16 v) { d.push_back(u8(v)); d.push_back(u8(v >> 8)); }
u32 align4(u32 v) { return (v + 3) & ~3u; }
} // namespace

bool Sfo::load(const std::filesystem::path& path) {
    entries.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<u8> d((std::istreambuf_iterator<char>(in)), {});
    if (d.size() < 20 || std::memcmp(d.data(), "\0PSF", 4) != 0) return false;
    u32 keys = le32(&d[8]), data = le32(&d[12]), count = le32(&d[16]);
    for (u32 i = 0; i < count; i++) {
        size_t e = 20 + size_t(i) * 16;
        if (e + 16 > d.size()) return false;
        u32 koff = keys + le16(&d[e]), fmt = le16(&d[e + 2]), len = le32(&d[e + 4]), max = le32(&d[e + 8]),
            doff = data + le32(&d[e + 12]);
        if (koff >= d.size() || doff + len > d.size()) return false;
        std::string key(reinterpret_cast<const char*>(&d[koff]), strnlen(reinterpret_cast<const char*>(&d[koff]), d.size() - koff));
        Value v{u16(fmt), {}, 0, max};
        if (fmt == kInt && len >= 4) v.num = le32(&d[doff]);
        else if (fmt == kString) v.str.assign(reinterpret_cast<const char*>(&d[doff]), strnlen(reinterpret_cast<const char*>(&d[doff]), len));
        else v.str.assign(reinterpret_cast<const char*>(&d[doff]), len);
        entries[key] = std::move(v);
    }
    return true;
}

bool Sfo::save(const std::filesystem::path& path) const {
    std::vector<u8> keys, data, table;
    for (const auto& [k, v] : entries) {
        u32 len = v.fmt == kInt ? 4 : u32(v.str.size()) + (v.fmt == kString ? 1 : 0);
        u32 max = std::max(align4(len), align4(v.max));
        put16(table, u16(keys.size()));
        put16(table, v.fmt);
        put32(table, len);
        put32(table, max);
        put32(table, u32(data.size()));
        keys.insert(keys.end(), k.begin(), k.end());
        keys.push_back(0);
        size_t at = data.size();
        data.resize(at + max, 0);
        if (v.fmt == kInt) for (int i = 0; i < 4; i++) data[at + i] = u8(v.num >> (8 * i));
        else std::memcpy(&data[at], v.str.data(), v.str.size());
    }
    keys.resize(align4(u32(keys.size())), 0);
    std::vector<u8> out = {0, 'P', 'S', 'F'};
    put32(out, 0x00000101);  // version 1.1
    put32(out, 20 + u32(table.size()));
    put32(out, 20 + u32(table.size() + keys.size()));
    put32(out, u32(entries.size()));
    out.insert(out.end(), table.begin(), table.end());
    out.insert(out.end(), keys.begin(), keys.end());
    out.insert(out.end(), data.begin(), data.end());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
    return bool(f);
}

std::string Sfo::str(const std::string& key, const std::string& fallback) const {
    auto it = entries.find(key);
    return it == entries.end() || it->second.fmt == kInt ? fallback : it->second.str;
}

u32 Sfo::num(const std::string& key, u32 fallback) const {
    auto it = entries.find(key);
    return it == entries.end() || it->second.fmt != kInt ? fallback : it->second.num;
}

void Sfo::set_str(const std::string& key, const std::string& value, u32 max_len) { entries[key] = {kString, value, 0, max_len}; }
void Sfo::set_num(const std::string& key, u32 value) { entries[key] = {kInt, {}, value, 4}; }

bool sfo_load(const std::filesystem::path& path) { return g_game.load(path); }
std::string sfo_string(const std::string& key, const std::string& fallback) { return g_game.str(key, fallback); }
u32 sfo_int(const std::string& key, u32 fallback) { return g_game.num(key, fallback); }

} // namespace rfom::hle
