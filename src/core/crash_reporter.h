#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gtmf::crash {

struct ModSnapshot {
    std::string id;
    std::string name;
    std::string kind;
    std::string version;
    bool enabled = false;
    int load_rank = 0;
};

struct SessionBaseline {
    int64_t crash_info_mtime = 0;
    int64_t minidump_mtime = 0;
    int64_t hang_dump_mtime = 0;
    int64_t desync_report_mtime = 0;
    int64_t bridge_log_mtime = 0;
};

struct DetectedIncident {
    bool detected = false;
    std::string kind; // "crash" | "hang" | "coop_desync"
    std::string title;
    std::string headline;
    std::string detected_coop_role; // "host" | "client" | ""
    std::string timestamp_utc;
    bool has_minidump = false;
    std::string minidump_name;
    uint64_t minidump_size = 0;
};

struct ReportFileItem {
    std::string archive_path;
    std::string category;
    std::string description;
    uint64_t size_bytes = 0;
    bool is_binary_dump = false;
    bool scrubbed = true;
};

struct ReportRequest {
    std::string kind;      // "crash" | "hang" | "coop_desync" | "bug"
    std::string coop_role; // "" | "singleplayer" | "host" | "client"
    std::string user_note;
    bool include_minidump = false;
    std::string app_version;
    std::string game_title;
    std::vector<ModSnapshot> mods;
    bool auto_merge_enabled = true;
    std::vector<std::string> merged_tables;
    bool plugin_loader_active = false;
    bool has_session_baseline = false;
    SessionBaseline session_baseline;
};

struct BuiltReport {
    std::string report_id;
    std::string timestamp_utc;
    std::string headline;
    std::string summary_json;
    std::string payload_json;
    std::vector<ReportFileItem> files;
    std::vector<uint8_t> zip_bytes;
    uint64_t total_uncompressed_bytes = 0;
    bool minidump_available = false;
    std::string minidump_name;
    uint64_t minidump_size = 0;
    bool minidump_omitted_for_size = false;
};

struct UploadResult {
    bool ok = false;
    int http_status = 0;
    std::string report_id;
    std::string error;
};

// Scrubs Windows usernames/user paths, IPv4 addresses (preserving 127.0.0.1, 0.0.0.0,
// and version numbers like 10.0.26100.10248), email addresses, and Steam64 IDs.
std::string scrub_diagnostic_text(const std::string& input, const std::string& extra_username = "");

// Captures modification timestamps of crash/desync artifacts before a game session starts.
SessionBaseline capture_session_baseline(const std::filesystem::path& game_dir);

// Checks whether a new crash, hang, or Co-op desync occurred during the session.
DetectedIncident detect_session_incident(
    const std::filesystem::path& game_dir,
    const SessionBaseline& baseline
);

// Builds an in-memory, privacy-scrubbed diagnostic .zip bundle and Discord payload JSON.
BuiltReport build_crash_report(
    const std::filesystem::path& game_dir,
    const ReportRequest& req
);

// Uploads a built report over HTTPS multipart/form-data to the Cloudflare Worker endpoint.
UploadResult upload_crash_report(
    const std::string& endpoint_url,
    const BuiltReport& report
);

} // namespace gtmf::crash
