#include "azcf.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unordered_map>

namespace gtmf::azcf {

namespace {

uint32_t read_u32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

int32_t read_i32(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

float read_f32(const uint8_t* p) {
    float v = 0.0f;
    std::memcpy(&v, p, 4);
    return v;
}

void append_u32(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t b[4];
    std::memcpy(b, &v, 4);
    out.insert(out.end(), b, b + 4);
}

void write_u32_at(std::vector<uint8_t>& out, size_t off, uint32_t v) {
    std::memcpy(out.data() + off, &v, 4);
}

std::string read_fixed_cstr(const uint8_t* p, size_t max_len) {
    size_t len = 0;
    while (len < max_len && p[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}

std::string read_cstr_at(const std::vector<uint8_t>& data, uint32_t off) {
    if (off == 0 || off >= data.size()) return {};
    size_t end = off;
    while (end < data.size() && data[end] != 0) ++end;
    return std::string(reinterpret_cast<const char*>(data.data() + off), end - off);
}

uint32_t align16(uint32_t n) {
    return (n + 15u) & ~15u;
}

uint32_t fmt_to_ctype(char ch) {
    switch (ch) {
        case 'f': return 0;
        case 'v': return 1;
        case 's': return 2;
        case 'i': return 3;
        case 'u': return 4;
        case 'b': return 5;
        case 'a': return 6;
        default: throw std::runtime_error(std::string("Unknown AZCF fmt char: ") + ch);
    }
}

Cell decode_cell(const std::vector<uint8_t>& data, size_t off, char fmt_ch) {
    if (off + 32 > data.size()) throw std::runtime_error("AZCF truncated cell");
    const uint8_t* c = data.data() + off;
    Cell cell;
    cell.fmt = fmt_ch;
    switch (fmt_ch) {
        case 's': {
            uint32_t str_off = read_u32(c + 4);
            cell.str_val = read_cstr_at(data, str_off);
            break;
        }
        case 'u':
            cell.u_val = read_u32(c);
            break;
        case 'i':
            cell.i_val = read_i32(c);
            break;
        case 'b':
            cell.b_val = (read_u32(c) != 0);
            break;
        case 'f':
            cell.f_val = read_f32(c);
            break;
        case 'v':
            for (int k = 0; k < 4; ++k) cell.v_val[k] = read_f32(c + k * 4);
            break;
        case 'a':
            for (int k = 0; k < 4; ++k) cell.a_val[k] = read_u32(c + k * 4);
            break;
        default:
            throw std::runtime_error(std::string("Unsupported AZCF cell fmt: ") + fmt_ch);
    }
    return cell;
}

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    });
    return s;
}

std::string trim_copy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

} // namespace

std::string cp1251_to_utf8(const std::string& s) {
    if (s.empty()) return {};
    int wlen = MultiByteToWideChar(1251, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (wlen <= 0) return s;
    std::wstring ws(wlen, L'\0');
    MultiByteToWideChar(1251, 0, s.data(), static_cast<int>(s.size()), ws.data(), wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, ws.data(), wlen, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return s;
    std::string out(ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), wlen, out.data(), ulen, nullptr, nullptr);
    return out;
}

uint32_t grav_hash_str(const std::string& raw_cp1251, uint32_t cap) {
    uint32_t h = 0;
    uint32_t a = 0x7E9Fu;
    for (unsigned char ch : raw_cp1251) {
        int32_t c = (ch < 128) ? static_cast<int32_t>(ch) : static_cast<int32_t>(ch) - 256;
        int64_t sum = static_cast<int64_t>(static_cast<uint64_t>(a) * h) + static_cast<int64_t>(c);
        h = static_cast<uint32_t>(sum) % cap;
        a = static_cast<uint32_t>(static_cast<uint64_t>(a) * 0x6A2Fu) % (cap - 1);
    }
    return h;
}

uint32_t next_pow2(uint32_t n, uint32_t min_cap) {
    uint32_t c = min_cap;
    while (c < n * 2) c *= 2;
    return c;
}

std::vector<uint8_t> build_hash_table(const std::vector<std::pair<uint32_t, uint32_t>>& keys_and_hashes, uint32_t cap) {
    std::vector<std::pair<uint32_t, uint32_t>> buckets(cap, {0u, 0u});
    for (const auto& [idx, h] : keys_and_hashes) {
        uint32_t slot = h % cap;
        bool placed = false;
        for (uint32_t probe = 0; probe < cap; ++probe) {
            if (buckets[slot].first == 0u) {
                buckets[slot] = {0x80000000u | h, idx};
                placed = true;
                break;
            }
            slot = (slot + 1u) % cap;
        }
        if (!placed) throw std::runtime_error("AZCF hash table overflow");
    }
    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(cap) * 8);
    for (const auto& [tag, idx] : buckets) {
        append_u32(out, tag);
        append_u32(out, idx);
    }
    return out;
}

Document parse_azcf(const std::vector<uint8_t>& data) {
    if (data.size() < 0x40) throw std::runtime_error("File too small to be AZCF");
    if (std::memcmp(data.data(), "AZCF", 4) != 0) throw std::runtime_error("Invalid AZCF magic");

    uint32_t nblocks = read_u32(data.data() + 4);
    uint32_t blk_off = read_u32(data.data() + 8);
    if (blk_off + static_cast<size_t>(nblocks) * 0x80 > data.size()) {
        throw std::runtime_error("AZCF block table out of bounds");
    }

    Document doc;
    doc.name = read_fixed_cstr(data.data() + 32, 32);
    doc.blocks.reserve(nblocks);

    for (uint32_t i = 0; i < nblocks; ++i) {
        const uint8_t* b = data.data() + blk_off + static_cast<size_t>(i) * 0x80;
        Block blk;
        blk.idx = i;
        blk.name = read_fixed_cstr(b, 32);
        blk.type = read_u32(b + 32);
        blk.ncols = read_u32(b + 36);
        blk.nrows = read_u32(b + 40);
        uint32_t fmt_off = read_u32(b + 44);
        uint32_t rec_off = read_u32(b + 48);
        uint32_t pool_off = read_u32(b + 52);
        uint32_t nsub = read_u32(b + 56);

        if (fmt_off) blk.fmt = read_cstr_at(data, fmt_off);
        if (nsub > 0) {
            if (pool_off + static_cast<size_t>(nsub) * 4 > data.size()) {
                throw std::runtime_error("AZCF children table out of bounds");
            }
            blk.children.reserve(nsub);
            for (uint32_t c = 0; c < nsub; ++c) {
                blk.children.push_back(read_u32(data.data() + pool_off + static_cast<size_t>(c) * 4));
            }
        }

        if (blk.type == 1 && blk.nrows > 0) {
            blk.kv.reserve(blk.nrows);
            for (uint32_t r = 0; r < blk.nrows; ++r) {
                size_t ro = static_cast<size_t>(rec_off) + static_cast<size_t>(r) * 64;
                if (ro + 64 > data.size() || r >= blk.fmt.size()) {
                    throw std::runtime_error("AZCF KV record out of bounds");
                }
                KvEntry e;
                e.key = read_fixed_cstr(data.data() + ro + 32, 32);
                e.val = decode_cell(data, ro, blk.fmt[r]);
                blk.kv.push_back(std::move(e));
            }
        } else if (blk.type == 2 && blk.nrows > 0) {
            blk.rows.reserve(blk.nrows);
            for (uint32_t r = 0; r < blk.nrows; ++r) {
                std::vector<Cell> row;
                row.reserve(blk.ncols);
                for (uint32_t col = 0; col < blk.ncols; ++col) {
                    if (col >= blk.fmt.size()) throw std::runtime_error("AZCF table fmt too short");
                    size_t co = static_cast<size_t>(rec_off) + (static_cast<size_t>(r) * blk.ncols + col) * 32;
                    row.push_back(decode_cell(data, co, blk.fmt[col]));
                }
                blk.rows.push_back(std::move(row));
            }
        }

        doc.blocks.push_back(std::move(blk));
    }
    return doc;
}

std::vector<uint8_t> write_azcf(const Document& in_doc) {
    Document doc = in_doc;
    uint32_t nblocks = static_cast<uint32_t>(doc.blocks.size());
    uint32_t blk_off = 0x40u;

    std::vector<uint8_t> str_pool;
    std::unordered_map<std::string, uint32_t> str_cache;
    auto alloc_str = [&](const std::string& s) -> std::pair<uint32_t, uint32_t> {
        auto it = str_cache.find(s);
        if (it != str_cache.end()) {
            return {static_cast<uint32_t>(s.size()), it->second};
        }
        uint32_t off = static_cast<uint32_t>(str_pool.size());
        str_pool.insert(str_pool.end(), s.begin(), s.end());
        str_pool.push_back(0);
        str_cache.emplace(s, off);
        return {static_cast<uint32_t>(s.size()), off};
    };

    // Reserve empty string at offset 0 of string pool
    alloc_str("");

    uint32_t cur = blk_off + nblocks * 0x80u;
    std::vector<uint32_t> rec_offs;
    rec_offs.reserve(nblocks);

    for (auto& blk : doc.blocks) {
        cur = align16(cur);
        rec_offs.push_back(cur);
        if (blk.type == 1) {
            blk.nrows = static_cast<uint32_t>(blk.kv.size());
            blk.ncols = blk.kv.empty() ? 0u : 1u;
            blk.fmt.clear();
            blk.fmt.reserve(blk.kv.size());
            for (const auto& e : blk.kv) blk.fmt.push_back(e.val.fmt);
            cur += blk.nrows * 64u;
        } else if (blk.type == 2) {
            blk.nrows = static_cast<uint32_t>(blk.rows.size());
            blk.ncols = static_cast<uint32_t>(blk.fmt.size());
            cur += blk.nrows * blk.ncols * 32u;
        }
    }

    std::vector<uint8_t> hash_buf;
    uint32_t hash_base = align16(cur);
    std::vector<std::pair<uint32_t, uint32_t>> kv_hash_info(nblocks, {0u, 0u});
    std::vector<std::pair<uint32_t, uint32_t>> ch_hash_info(nblocks, {0u, 0u});

    for (uint32_t i = 0; i < nblocks; ++i) {
        const auto& blk = doc.blocks[i];
        if (blk.type == 1 && blk.kv.size() >= 4) {
            uint32_t cap = next_pow2(static_cast<uint32_t>(blk.kv.size()), 16u);
            std::vector<std::pair<uint32_t, uint32_t>> kh;
            kh.reserve(blk.kv.size());
            for (uint32_t k = 0; k < blk.kv.size(); ++k) {
                kh.emplace_back(k, grav_hash_str(blk.kv[k].key, cap));
            }
            auto ht = build_hash_table(kh, cap);
            kv_hash_info[i] = {cap, hash_base + static_cast<uint32_t>(hash_buf.size())};
            hash_buf.insert(hash_buf.end(), ht.begin(), ht.end());
        }
        if (blk.children.size() >= 4) {
            uint32_t cap = next_pow2(static_cast<uint32_t>(blk.children.size()), 16u);
            std::vector<std::pair<uint32_t, uint32_t>> kh;
            kh.reserve(blk.children.size());
            for (uint32_t ci : blk.children) {
                kh.emplace_back(ci, grav_hash_str(doc.blocks[ci].name, cap));
            }
            auto ht = build_hash_table(kh, cap);
            ch_hash_info[i] = {cap, hash_base + static_cast<uint32_t>(hash_buf.size())};
            hash_buf.insert(hash_buf.end(), ht.begin(), ht.end());
        }
    }

    uint32_t children_base = align16(hash_base + static_cast<uint32_t>(hash_buf.size()));
    std::vector<uint8_t> children_buf;
    std::vector<uint32_t> pool_offs;
    pool_offs.reserve(nblocks);
    for (const auto& blk : doc.blocks) {
        if (!blk.children.empty()) {
            pool_offs.push_back(children_base + static_cast<uint32_t>(children_buf.size()));
            for (uint32_t ci : blk.children) append_u32(children_buf, ci);
        } else {
            pool_offs.push_back(children_base);
        }
    }

    uint32_t str_base = align16(children_base + static_cast<uint32_t>(children_buf.size()));
    std::vector<uint32_t> fmt_rel_offs;
    fmt_rel_offs.reserve(nblocks);
    for (const auto& blk : doc.blocks) {
        fmt_rel_offs.push_back(alloc_str(blk.fmt).second);
    }

    auto encode_cell = [&](std::vector<uint8_t>& buf, const Cell& cell, char fmt_ch) {
        uint8_t raw[32] = {};
        uint32_t ctype = fmt_to_ctype(fmt_ch);
        std::memcpy(raw + 16, &ctype, 4);
        switch (fmt_ch) {
            case 's': {
                auto [slen, roff] = alloc_str(cell.str_val);
                uint32_t abs_off = str_base + roff;
                std::memcpy(raw + 0, &slen, 4);
                std::memcpy(raw + 4, &abs_off, 4);
                break;
            }
            case 'u':
                std::memcpy(raw + 0, &cell.u_val, 4);
                break;
            case 'i':
                std::memcpy(raw + 0, &cell.i_val, 4);
                break;
            case 'b': {
                uint32_t bv = cell.b_val ? 1u : 0u;
                std::memcpy(raw + 0, &bv, 4);
                break;
            }
            case 'f':
                std::memcpy(raw + 0, &cell.f_val, 4);
                break;
            case 'v':
                for (int k = 0; k < 4; ++k) std::memcpy(raw + k * 4, &cell.v_val[k], 4);
                break;
            case 'a':
                for (int k = 0; k < 4; ++k) std::memcpy(raw + k * 4, &cell.a_val[k], 4);
                break;
        }
        buf.insert(buf.end(), raw, raw + 32);
    };

    std::vector<std::vector<uint8_t>> rec_blobs(nblocks);
    for (uint32_t i = 0; i < nblocks; ++i) {
        const auto& blk = doc.blocks[i];
        auto& buf = rec_blobs[i];
        if (blk.type == 1) {
            for (const auto& e : blk.kv) {
                encode_cell(buf, e.val, e.val.fmt);
                uint8_t key_buf[32] = {};
                size_t klen = std::min<size_t>(e.key.size(), 31);
                std::memcpy(key_buf, e.key.data(), klen);
                buf.insert(buf.end(), key_buf, key_buf + 32);
            }
        } else if (blk.type == 2) {
            for (const auto& row : blk.rows) {
                for (size_t col = 0; col < blk.fmt.size(); ++col) {
                    encode_cell(buf, row[col], blk.fmt[col]);
                }
            }
        }
    }

    // Assemble final binary
    std::vector<uint8_t> out;
    out.reserve(str_base + str_pool.size() + 64);

    // Header (0x40)
    out.resize(0x40, 0);
    std::memcpy(out.data(), "AZCF", 4);
    auto [root_ch_cap, root_ch_off] = nblocks ? ch_hash_info[0] : std::pair<uint32_t, uint32_t>{0u, 0u};
    write_u32_at(out, 4, nblocks);
    write_u32_at(out, 8, blk_off);
    write_u32_at(out, 12, root_ch_cap);
    write_u32_at(out, 16, root_ch_off);
    size_t dlen = std::min<size_t>(doc.name.size(), 31);
    std::memcpy(out.data() + 32, doc.name.data(), dlen);

    // Block headers (nblocks * 0x80)
    for (uint32_t i = 0; i < nblocks; ++i) {
        const auto& blk = doc.blocks[i];
        size_t base = out.size();
        out.resize(base + 0x80, 0);
        size_t blen = std::min<size_t>(blk.name.size(), 31);
        std::memcpy(out.data() + base, blk.name.data(), blen);
        auto [kv_cap, kv_off] = kv_hash_info[i];
        auto [ch_cap, ch_off] = ch_hash_info[i];
        write_u32_at(out, base + 32, blk.type);
        write_u32_at(out, base + 36, blk.ncols);
        write_u32_at(out, base + 40, blk.nrows);
        write_u32_at(out, base + 44, str_base + fmt_rel_offs[i]);
        write_u32_at(out, base + 48, rec_offs[i]);
        write_u32_at(out, base + 52, pool_offs[i]);
        write_u32_at(out, base + 56, static_cast<uint32_t>(blk.children.size()));
        write_u32_at(out, base + 60, kv_cap);
        write_u32_at(out, base + 64, kv_off);
        write_u32_at(out, base + 68, ch_cap);
        write_u32_at(out, base + 72, ch_off);
    }

    // Records
    for (uint32_t i = 0; i < nblocks; ++i) {
        if (rec_offs[i] > out.size()) out.resize(rec_offs[i], 0);
        out.insert(out.end(), rec_blobs[i].begin(), rec_blobs[i].end());
    }

    // Hash tables
    if (hash_base > out.size()) out.resize(hash_base, 0);
    out.insert(out.end(), hash_buf.begin(), hash_buf.end());

    // Children lists
    if (children_base > out.size()) out.resize(children_base, 0);
    out.insert(out.end(), children_buf.begin(), children_buf.end());

    // String pool
    if (str_base > out.size()) out.resize(str_base, 0);
    out.insert(out.end(), str_pool.begin(), str_pool.end());

    return out;
}

std::vector<std::pair<std::string, uint32_t>> get_objman_rows(const Document& doc) {
    for (const auto& blk : doc.blocks) {
        if (blk.name == "i_objman:objman" && blk.type == 2) {
            std::vector<std::pair<std::string, uint32_t>> out;
            out.reserve(blk.rows.size());
            for (const auto& r : blk.rows) {
                if (r.size() >= 2) {
                    out.emplace_back(r[0].str_val, r[1].u_val);
                }
            }
            return out;
        }
    }
    throw std::runtime_error("paths.cfgpack missing i_objman:objman table block");
}

void set_objman_rows(Document& doc, const std::vector<std::pair<std::string, uint32_t>>& rows) {
    for (auto& blk : doc.blocks) {
        if (blk.name == "i_objman:objman" && blk.type == 2) {
            blk.fmt = "su";
            blk.rows.clear();
            blk.rows.reserve(rows.size());
            for (const auto& [path, prio] : rows) {
                blk.rows.push_back({Cell::make_str(path), Cell::make_u32(prio)});
            }
            return;
        }
    }
    throw std::runtime_error("paths.cfgpack missing i_objman:objman table block");
}

AddonDescMeta read_desc_addpack(const std::filesystem::path& path) {
    AddonDescMeta meta;
    std::ifstream f(path, std::ios::binary);
    if (!f) return meta;
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    try {
        Document doc = parse_azcf(raw);
        for (const auto& blk : doc.blocks) {
            if (blk.type != 1) continue;
            auto find_kv = [&](const char* k) -> const Cell* {
                for (const auto& e : blk.kv) {
                    if (e.key == k) return &e.val;
                }
                return nullptr;
            };
            if (blk.name == "i_updater:updater") {
                if (auto* c = find_kv("path")) meta.path_id = trim_copy(c->str_val);
                if (auto* c = find_kv("authors")) {
                    meta.authors_utf8 = trim_copy(cp1251_to_utf8(c->str_val));
                    if (to_lower_ascii(meta.authors_utf8).find("graviteam") != std::string::npos) {
                        meta.is_official = true;
                    }
                }
                if (auto* c = find_kv("version")) {
                    if (c->u_val > 0) {
                        char buf[32];
                        std::snprintf(buf, sizeof(buf), "v%u.%02u", c->u_val / 100u, c->u_val % 100u);
                        meta.version = buf;
                    }
                }
                if (auto* c = find_kv("desc")) {
                    std::string d = trim_copy(cp1251_to_utf8(c->str_val));
                    if (!d.empty() && meta.name_utf8.empty()) meta.name_utf8 = d;
                }
            } else if (blk.name == "loc_def" || blk.name == "loc_eng") {
                if (auto* c = find_kv("desc")) {
                    std::string d = trim_copy(cp1251_to_utf8(c->str_val));
                    if (!d.empty()) meta.name_utf8 = d;
                }
            } else if (blk.name == "loc_rus" && meta.name_utf8.empty()) {
                if (auto* c = find_kv("desc")) {
                    std::string d = trim_copy(cp1251_to_utf8(c->str_val));
                    if (!d.empty()) meta.name_utf8 = d;
                }
            }
        }
    } catch (...) {
        // Non-fatal: fallback to folder name
    }
    return meta;
}

} // namespace gtmf::azcf
