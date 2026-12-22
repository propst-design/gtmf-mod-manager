#include "azp3.h"

#include <cstdint>
#include <cstring>
#include <fstream>

namespace gtmf::azp3 {

namespace {
uint32_t read_u32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

std::string read_cstr32(const uint8_t* p) {
    size_t len = 0;
    while (len < 32 && p[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}
} // namespace

std::vector<EntryInfo> list_flatdata_entries(const std::filesystem::path& path) {
    std::vector<EntryInfo> out;
    std::ifstream f(path, std::ios::binary);
    if (!f) return out;

    uint8_t hdr[64] = {};
    f.read(reinterpret_cast<char*>(hdr), 64);
    if (f.gcount() != 64 || std::memcmp(hdr, "AZP3", 4) != 0) return out;

    uint32_t cnt = read_u32(hdr + 4);
    uint32_t cap = read_u32(hdr + 8);
    if (cnt == 0 || cnt > 200000u || cap > 1000000u) return out;

    uint64_t entries_off = 0x40ull + static_cast<uint64_t>(cap) * 8ull;
    f.seekg(static_cast<std::streamoff>(entries_off), std::ios::beg);
    if (!f) return out;

    std::vector<uint8_t> raw(static_cast<size_t>(cnt) * 128u);
    f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    if (static_cast<size_t>(f.gcount()) != raw.size()) return out;

    out.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        const uint8_t* e = raw.data() + static_cast<size_t>(i) * 128u;
        EntryInfo info;
        info.name = read_cstr32(e + 32);
        info.type = read_cstr32(e + 64);
        info.loc = read_cstr32(e + 96);
        if (!info.name.empty()) out.push_back(std::move(info));
    }
    return out;
}

} // namespace gtmf::azp3
