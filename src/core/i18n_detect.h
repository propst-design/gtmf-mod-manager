#pragma once
#include <cstdint>
#include <string>

namespace gtmf {

// Maps a Windows LANGID (e.g. from GetUserDefaultUILanguage()) to one of the
// supported UI locale codes: "en", "ru", "uk", "pl", "de", "zh".
inline const char* lang_from_win32_langid(uint16_t lang_id) {
    uint16_t primary = lang_id & 0x03FFu;
    switch (primary) {
        case 0x19: return "ru"; // LANG_RUSSIAN
        case 0x22: return "uk"; // LANG_UKRAINIAN
        case 0x15: return "pl"; // LANG_POLISH
        case 0x07: return "de"; // LANG_GERMAN
        case 0x04: return "zh"; // LANG_CHINESE
        default:   return "en";
    }
}

inline bool is_valid_language_pref(const std::string& lang) {
    return lang == "auto" || lang == "en" || lang == "ru" || lang == "uk" ||
           lang == "pl" || lang == "de" || lang == "zh";
}

} // namespace gtmf
