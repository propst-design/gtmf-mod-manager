#include "azp3.h"
#include "azcf.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace gtmf::azp3 {

namespace fs = std::filesystem;

namespace {

uint32_t read_u32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

uint64_t read_u64(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

std::string read_cstr32(const uint8_t* p) {
    size_t len = 0;
    while (len < 32 && p[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}

void write_u32_at(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    std::memcpy(buf.data() + off, &v, 4);
}

void write_u64_at(std::vector<uint8_t>& buf, size_t off, uint64_t v) {
    std::memcpy(buf.data() + off, &v, 8);
}

} // namespace

uint32_t azp3_hash(const std::string& name, const std::string& type, const std::string& loc, uint32_t cap) {
    uint32_t h = 0;
    const std::string* parts[3] = {&name, &type, &loc};
    for (const std::string* s : parts) {
        uint32_t a = 0x7E9Fu;
        for (unsigned char ch : *s) {
            int32_t c = (ch < 128) ? static_cast<int32_t>(ch) : static_cast<int32_t>(ch) - 256;
            int64_t sum = static_cast<int64_t>(static_cast<uint64_t>(a) * h) + static_cast<int64_t>(c);
            h = static_cast<uint32_t>(sum) % cap;
            a = static_cast<uint32_t>(static_cast<uint64_t>(a) * 0x6A2Fu) % (cap - 1);
        }
    }
    return h;
}

std::vector<EntryInfo> list_flatdata_entries(const fs::path& path) {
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
        info.offset = read_u64(e + 8);
        info.size = read_u64(e + 16);
        info.name = read_cstr32(e + 32);
        info.type = read_cstr32(e + 64);
        info.loc = read_cstr32(e + 96);
        if (!info.name.empty()) out.push_back(std::move(info));
    }
    return out;
}

std::vector<uint8_t> extract_entry(const fs::path& path, const EntryInfo& entry) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("Cannot open flatdata archive: " + path.u8string());
    f.seekg(static_cast<std::streamoff>(entry.offset), std::ios::beg);
    if (!f) throw std::runtime_error("Seek failed in flatdata archive: " + path.u8string());
    std::vector<uint8_t> out(static_cast<size_t>(entry.size));
    if (entry.size > 0) {
        f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(entry.size));
        if (static_cast<uint64_t>(f.gcount()) != entry.size) {
            throw std::runtime_error("Truncated entry in flatdata archive: " + entry.name);
        }
    }
    return out;
}

bool find_and_extract(
    const fs::path& path,
    const std::string& name,
    const std::string& type,
    const std::string& loc,
    std::vector<uint8_t>& out_payload
) {
    for (const auto& e : list_flatdata_entries(path)) {
        if (e.name == name && e.type == type && (loc.empty() || e.loc == loc)) {
            out_payload = extract_entry(path, e);
            return true;
        }
    }
    return false;
}

void write_azp3(const fs::path& out_path, const std::vector<WriteItem>& items) {
    constexpr uint64_t kAlign = 0x1000ull;
    constexpr uint32_t kEntrySize = 128u;

    uint32_t cnt = static_cast<uint32_t>(items.size());
    uint32_t cap = azcf::next_pow2(std::max(cnt, 1u), 16u);
    uint32_t toc_end = 0x40u + cap * 8u + cnt * kEntrySize;
    uint64_t data_start = std::max<uint64_t>(0x10000ull, (static_cast<uint64_t>(toc_end) + kAlign - 1ull) & ~(kAlign - 1ull));

    std::vector<std::pair<uint32_t, uint32_t>> kh;
    kh.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        kh.emplace_back(i, azp3_hash(items[i].name, items[i].type, items[i].loc, cap));
    }
    auto ht_bytes = azcf::build_hash_table(kh, cap);

    std::vector<uint8_t> entries_buf(static_cast<size_t>(cnt) * kEntrySize, 0);
    std::vector<uint64_t> payload_offs;
    payload_offs.reserve(cnt);
    uint64_t cur_off = data_start;

    for (uint32_t i = 0; i < cnt; ++i) {
        const auto& it = items[i];
        payload_offs.push_back(cur_off);

        uint32_t checksum = 0;
        for (uint8_t b : it.payload) checksum += b;

        size_t base = static_cast<size_t>(i) * kEntrySize;
        write_u32_at(entries_buf, base + 0, 9u);
        write_u32_at(entries_buf, base + 4, checksum);
        write_u64_at(entries_buf, base + 8, cur_off);
        write_u64_at(entries_buf, base + 16, static_cast<uint64_t>(it.payload.size()));
        write_u64_at(entries_buf, base + 24, 0ull);
        std::memcpy(entries_buf.data() + base + 32, it.name.data(), std::min<size_t>(it.name.size(), 31));
        std::memcpy(entries_buf.data() + base + 64, it.type.data(), std::min<size_t>(it.type.size(), 31));
        std::memcpy(entries_buf.data() + base + 96, it.loc.data(), std::min<size_t>(it.loc.size(), 31));

        cur_off = (cur_off + static_cast<uint64_t>(it.payload.size()) + kAlign - 1ull) & ~(kAlign - 1ull);
    }

    std::vector<uint8_t> hdr(64, 0);
    std::memcpy(hdr.data(), "AZP3", 4);
    write_u32_at(hdr, 4, cnt);
    write_u32_at(hdr, 8, cap);
    write_u32_at(hdr, 12, 0u);
    write_u32_at(hdr, 16, toc_end);
    const char* ver = "GRAVITECH3 pack system v3.0";
    std::memcpy(hdr.data() + 32, ver, std::strlen(ver));

    fs::create_directories(out_path.parent_path());
    fs::path tmp = out_path;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) throw std::runtime_error("Cannot open temp flatdata for writing: " + tmp.u8string());

        f.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        f.write(reinterpret_cast<const char*>(ht_bytes.data()), static_cast<std::streamsize>(ht_bytes.size()));
        if (!entries_buf.empty()) {
            f.write(reinterpret_cast<const char*>(entries_buf.data()), static_cast<std::streamsize>(entries_buf.size()));
        }

        uint64_t pos = hdr.size() + ht_bytes.size() + entries_buf.size();
        std::vector<uint8_t> zeros(4096, 0);
        auto write_pad = [&](uint64_t target) {
            while (pos < target) {
                uint64_t chunk = std::min<uint64_t>(zeros.size(), target - pos);
                f.write(reinterpret_cast<const char*>(zeros.data()), static_cast<std::streamsize>(chunk));
                pos += chunk;
            }
        };

        for (uint32_t i = 0; i < cnt; ++i) {
            write_pad(payload_offs[i]);
            if (!items[i].payload.empty()) {
                f.write(reinterpret_cast<const char*>(items[i].payload.data()),
                        static_cast<std::streamsize>(items[i].payload.size()));
                pos += items[i].payload.size();
            }
        }
        f.flush();
        if (!f) throw std::runtime_error("Failed writing flatdata archive: " + tmp.u8string());
    }

    if (!MoveFileExW(tmp.c_str(), out_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        fs::remove(tmp, ec);
        throw std::runtime_error("Atomic flatdata replace failed: " + out_path.u8string());
    }
}

} // namespace gtmf::azp3
