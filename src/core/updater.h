#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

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

struct CatalogModEntry {
    std::string id;
    std::string repo;         // e.g. "propst-design/gtmf-coop"
    std::string name;
    std::string kind;         // "addon" | "dll" | "hybrid"
    std::string author;
    std::string description;
    // Live GitHub release fields (populated by fetch_repo_mod_release)
    bool release_checked = false;
    std::string latest_tag;
    std::string html_url;
    std::string asset_name;
    std::string asset_url;
    uint64_t asset_size = 0;
    std::string error;
    std::string release_notes; // Markdown body of the latest release (length-capped)
};

// Semver comparison: returns true strictly when candidate > current.
bool is_newer_version(const std::string& current, const std::string& candidate);

// Returns true when a tracked mod has no GitHub installed_tag and only carries an untracked
// adopted or desc.addpack placeholder version (e.g. "v1.00" from Graviteam's integer 100).
bool is_untracked_legacy_version(
    const std::string& installed_tag,
    const std::string& version,
    const std::string& source_note
);

// Decides whether a tracked mod should be flagged as having a GitHub update to `latest_tag`.
bool is_mod_update_available(
    const std::string& installed_tag,
    const std::string& version,
    const std::string& source_note,
    const std::string& latest_tag
);

struct ModUpdateCandidate {
    std::string id;
    std::string name;
    std::string source_repo;
    std::string installed_tag;
    std::string version;
    std::string source_note;
};

struct PendingModUpdate {
    std::string mod_id;
    std::string mod_name;
    CatalogModEntry catalog_entry;
};

// True for mods from our own catalog; anything else has not been tried in co-op. Works offline.
bool is_catalog_mod(const std::string& mod_id, const std::string& source_repo);

const CatalogModEntry* find_catalog_entry_for_mod(
    const std::vector<CatalogModEntry>& catalog,
    const std::string& mod_id,
    const std::string& source_repo
);

std::vector<PendingModUpdate> collect_updatable_mods(
    const std::vector<ModUpdateCandidate>& mods,
    const std::vector<CatalogModEntry>& catalog
);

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

// Curated GitHub mod catalog (fetches remote catalog.json with built-in fallback) + release lookup + download
std::vector<CatalogModEntry> fetch_mod_catalog(const std::string& manager_repo);
CatalogModEntry fetch_repo_mod_release(const CatalogModEntry& base_entry);

// Called with (bytes received, total bytes or 0 if unknown); return false to abort the download.
using ProgressFn = std::function<bool(uint64_t, uint64_t)>;
bool download_mod_archive(
    const std::string& url,
    const std::filesystem::path& dest,
    std::string& err_out,
    const ProgressFn& on_progress = nullptr
);

} // namespace gtmf::updater
