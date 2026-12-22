#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace gtmf::azp3 {

struct EntryInfo {
    std::string name;
    std::string type;
    std::string loc;
};

// Reads the TOC of a GRAVITECH3 AZP3 .flatdata pack (fast header-only read, no payload read).
// Returns empty vector if not a valid AZP3 file.
std::vector<EntryInfo> list_flatdata_entries(const std::filesystem::path& path);

} // namespace gtmf::azp3
