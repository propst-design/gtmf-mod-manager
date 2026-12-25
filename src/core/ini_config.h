#pragma once

#include <string>
#include <vector>

namespace gtmf::ini {

struct IniField {
    std::string section;
    std::string key;
    std::string value;
    std::string comment;
    std::string control_type; // "bool", "number", or "text"
};

struct IniSection {
    std::string name;
    std::vector<IniField> fields;
};

struct IniDocument {
    std::vector<IniSection> sections;
};

struct IniUpdate {
    std::string section;
    std::string key;
    std::string value;
};

IniDocument parse_ini(const std::string& content);

std::string update_ini_content(
    const std::string& original,
    const std::vector<IniUpdate>& updates
);

} // namespace gtmf::ini
