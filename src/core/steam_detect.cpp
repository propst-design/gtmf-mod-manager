#include "steam_detect.h"

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <fstream>
#include <regex>
#include <set>

namespace gtmf::steam {

namespace {

namespace fs = std::filesystem;

std::wstring read_reg_string(HKEY root, const wchar_t* subkey, const wchar_t* value_name) {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WOW64_32KEY, &hkey) != ERROR_SUCCESS) {
        if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hkey) != ERROR_SUCCESS) return {};
    }
    DWORD type = 0;
    DWORD cb = 0;
    std::wstring result;
    if (RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= 2) {
        result.resize(cb / sizeof(wchar_t));
        if (RegQueryValueExW(hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(result.data()), &cb) == ERROR_SUCCESS) {
            while (!result.empty() && result.back() == L'\0') result.pop_back();
        } else {
            result.clear();
        }
    }
    RegCloseKey(hkey);
    return result;
}

std::vector<fs::path> get_steam_library_roots() {
    std::vector<fs::path> roots;
    std::set<std::wstring> seen;
    auto add_root = [&](const fs::path& p) {
        if (p.empty()) return;
        std::error_code ec;
        if (!fs::is_directory(p, ec)) return;
        auto canon = fs::weakly_canonical(p, ec);
        std::wstring key = canon.wstring();
        std::transform(key.begin(), key.end(), key.begin(), ::towlower);
        if (seen.insert(key).second) roots.push_back(canon);
    };

    std::wstring steam_path = read_reg_string(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (steam_path.empty()) {
        steam_path = read_reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath");
    }
    if (!steam_path.empty()) {
        fs::path sp(steam_path);
        add_root(sp);

        // Parse steamapps/libraryfolders.vdf for secondary drives (D:\SteamLibrary, E:\SteamLibrary, etc.)
        fs::path vdf = sp / "steamapps" / "libraryfolders.vdf";
        std::ifstream f(vdf);
        if (f) {
            std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::regex path_re(R"re("path"\s+"([^"]+)")re");
            for (std::sregex_iterator it(content.begin(), content.end(), path_re), end; it != end; ++it) {
                std::string raw = (*it)[1].str();
                std::string unescaped;
                for (size_t i = 0; i < raw.size(); ++i) {
                    if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') {
                        unescaped.push_back('\\');
                        ++i;
                    } else {
                        unescaped.push_back(raw[i]);
                    }
                }
                add_root(fs::u8path(unescaped));
            }
        }
    }

    // Fallback common locations across drives C..H
    for (wchar_t drive = L'C'; drive <= L'H'; ++drive) {
        std::wstring drv(1, drive);
        drv += L":\\";
        add_root(fs::path(drv) / L"SteamLibrary");
        add_root(fs::path(drv) / L"Program Files (x86)" / L"Steam");
        add_root(fs::path(drv) / L"Steam");
    }

    return roots;
}

} // namespace

bool is_valid_game_dir(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / "data" / "paths.cfgpack", ec);
}

std::vector<GameInstall> detect_game_installs(const fs::path& exe_dir) {
    std::vector<GameInstall> found;
    std::set<std::wstring> seen;

    auto try_add = [&](const fs::path& dir, const std::string& title, const std::string& appid) {
        if (!is_valid_game_dir(dir)) return;
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(dir, ec);
        std::wstring key = canon.wstring();
        std::transform(key.begin(), key.end(), key.begin(), ::towlower);
        if (seen.insert(key).second) {
            found.push_back({title, appid, canon});
        }
    };

    // 1. Check exe_dir and its parent (if placed inside game folder or subfolder like build/)
    fs::path cur = exe_dir;
    for (int depth = 0; depth < 3 && !cur.empty(); ++depth) {
        if (is_valid_game_dir(cur)) {
            std::string name = cur.filename().u8string();
            bool is_tunisia = (name.find("Tunisia") != std::string::npos || name.find("tunisia") != std::string::npos);
            try_add(cur, is_tunisia ? "Tank Warfare: Tunisia 1943" : "Graviteam Tactics: Mius-Front",
                    is_tunisia ? "549080" : "312980");
        }
        cur = cur.parent_path();
    }

    // 2. Scan all Steam libraries
    for (const auto& lib : get_steam_library_roots()) {
        fs::path common = lib / "steamapps" / "common";
        try_add(common / "Graviteam Tactics Mius-Front", "Graviteam Tactics: Mius-Front", "312980");
        try_add(common / "Tank Warfare Tunisia 1943", "Tank Warfare: Tunisia 1943", "549080");
    }

    return found;
}

fs::path get_app_data_dir(const fs::path& exe_dir) {
    std::error_code ec;
    if (fs::is_regular_file(exe_dir / "portable.flag", ec)) {
        return exe_dir / "data_store";
    }
    PWSTR local_app = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app)) && local_app) {
        fs::path base(local_app);
        CoTaskMemFree(local_app);
        return base / L"GTMF-Mod-Manager";
    }
    return exe_dir / "data_store";
}

} // namespace gtmf::steam
