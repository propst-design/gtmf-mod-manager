#pragma once
#include <filesystem>
#include <functional>
#include <string>

namespace gtmf::updater {

struct ReleaseInfo {
    bool checked = false;
    bool update_available = false;
    std::string latest_version;   // e.g. "1.2.0"
    std::string tag_name;         // e.g. "v1.2.0"
    std::string html_url;         // https://github.com/.../releases/tag/v1.2.0
    std::string exe_download_url;
    std::string sums_download_url;
    std::string error;
};

struct ApplyResult {
    bool ok = false;
    bool open_in_browser = false; // true if exe folder is read-only (fallback)
    std::string error;
};

// Semver comparison: returns true strictly when candidate > current.
bool is_newer_version(const std::string& current, const std::string& candidate);

// Computes lowercase 64-char hex SHA-256 of a file using Windows BCrypt.
std::string sha256_file(const std::filesystem::path& path);

// Extracts the 64-char hex digest matching `filename` from a SHA256SUMS.txt body.
std::string parse_sha256sums(const std::string& content, const std::string& filename);

// Deletes any leftover `<exe>.old` left behind by a previous self-update.
void cleanup_old_binary(const std::filesystem::path& exe_path);

// Queries GitHub Releases API for the latest release (safe to call on a worker thread).
ReleaseInfo check_latest_release(const std::string& current_version, const std::string& repo);

// Downloads new EXE + SHA256SUMS.txt, verifies MZ + SHA256, atomically swaps running EXE,
// and launches the updated process. Caller should exit immediately when result.ok == true.
ApplyResult download_and_apply_update(
    const ReleaseInfo& info,
    const std::filesystem::path& exe_path,
    std::function<void(const std::string&)> on_status = nullptr
);

} // namespace gtmf::updater
