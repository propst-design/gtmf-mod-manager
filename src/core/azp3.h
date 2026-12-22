#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gtmf::azp3 {

struct EntryInfo {
    std::string name;
    std::string type;
    std::string loc;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct WriteItem {
    std::string name;
    std::string type;
    std::string loc;
    std::vector<uint8_t> payload;
};

uint32_t azp3_hash(const std::string& name, const std::string& type, const std::string& loc, uint32_t cap);

// Fast header+TOC read of a GRAVITECH3 AZP3 .flatdata pack.
std::vector<EntryInfo> list_flatdata_entries(const std::filesystem::path& path);

// Extracts a specific entry's raw payload bytes from a .flatdata archive.
std::vector<uint8_t> extract_entry(const std::filesystem::path& path, const EntryInfo& entry);

// Searches for (name, type, loc) in a .flatdata archive and extracts it if found.
bool find_and_extract(
    const std::filesystem::path& path,
    const std::string& name,
    const std::string& type,
    const std::string& loc,
    std::vector<uint8_t>& out_payload
);

// Atomically writes a valid GRAVITECH3 AZP3 .flatdata archive matching engine format.
void write_azp3(const std::filesystem::path& out_path, const std::vector<WriteItem>& items);

} // namespace gtmf::azp3
