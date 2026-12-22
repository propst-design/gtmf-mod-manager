#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace gtmf::steam {

struct GameInstall {
    std::string title;
    std::string steam_app_id;
    std::filesystem::path dir;
};

// Scans exe directory, parent directory, Steam registry + libraryfolders.vdf, and common drive paths.
std::vector<GameInstall> detect_game_installs(const std::filesystem::path& exe_dir);

bool is_valid_game_dir(const std::filesystem::path& dir);

// Returns %LOCALAPPDATA%\GTMF-Mod-Manager (or exe_dir\data_store if portable.flag exists beside exe).
std::filesystem::path get_app_data_dir(const std::filesystem::path& exe_dir);

} // namespace gtmf::steam
