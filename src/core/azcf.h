#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gtmf::azcf {

struct Cell {
    char fmt = 'u'; // 'f','v','s','i','u','b','a'
    std::string str_val;           // raw CP1251 bytes (lossless round-trip)
    uint32_t u_val = 0;
    int32_t i_val = 0;
    bool b_val = false;
    float f_val = 0.0f;
    std::array<float, 4> v_val = {0.f, 0.f, 0.f, 0.f};
    std::array<uint32_t, 4> a_val = {0u, 0u, 0u, 0u};

    static Cell make_str(std::string s) { Cell c; c.fmt = 's'; c.str_val = std::move(s); return c; }
    static Cell make_u32(uint32_t u)    { Cell c; c.fmt = 'u'; c.u_val = u; return c; }
    static Cell make_i32(int32_t i)     { Cell c; c.fmt = 'i'; c.i_val = i; return c; }
    static Cell make_bool(bool b)       { Cell c; c.fmt = 'b'; c.b_val = b; return c; }
    static Cell make_f32(float f)       { Cell c; c.fmt = 'f'; c.f_val = f; return c; }
};

struct KvEntry {
    std::string key;
    Cell val;
};

struct Block {
    uint32_t idx = 0;
    std::string name;
    uint32_t type = 0;
    uint32_t ncols = 0;
    uint32_t nrows = 0;
    std::string fmt;
    std::vector<uint32_t> children;
    std::vector<KvEntry> kv;
    std::vector<std::vector<Cell>> rows;
};

struct Document {
    std::string name;
    std::vector<Block> blocks;
};

struct AddonDescMeta {
    std::string name_utf8;
    std::string authors_utf8;
    std::string version;
    std::string path_id;
    bool is_official = false;
};

uint32_t grav_hash_str(const std::string& raw_cp1251, uint32_t cap);
uint32_t next_pow2(uint32_t n, uint32_t min_cap = 16);
std::vector<uint8_t> build_hash_table(const std::vector<std::pair<uint32_t, uint32_t>>& keys_and_hashes, uint32_t cap);

Document parse_azcf(const std::vector<uint8_t>& data);
std::vector<uint8_t> write_azcf(const Document& doc);

// Convenience helpers for data/paths.cfgpack and desc.addpack
std::vector<std::pair<std::string, uint32_t>> get_objman_rows(const Document& doc);
void set_objman_rows(Document& doc, const std::vector<std::pair<std::string, uint32_t>>& rows);

AddonDescMeta read_desc_addpack(const std::filesystem::path& path);
std::string cp1251_to_utf8(const std::string& s);

} // namespace gtmf::azcf
