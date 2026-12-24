#include "updater.h"
#include "version.h"

#include "../../third_party/json/json.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>
#include <tuple>
#include <vector>

namespace gtmf::updater {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    });
    return s;
}

bool parse_semver_tuple(const std::string& raw, std::tuple<int, int, int>& out) {
    std::string s = raw;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.erase(s.begin());
    // Strip pre-release suffix like -beta.1
    auto dash = s.find('-');
    if (dash != std::string::npos) s.resize(dash);
    auto plus = s.find('+');
    if (plus != std::string::npos) s.resize(plus);

    int parts[3] = {0, 0, 0};
    int idx = 0;
    size_t pos = 0;
    if (s.empty()) return false;
    while (pos <= s.size() && idx < 3) {
        size_t dot = s.find('.', pos);
        std::string tok = (dot == std::string::npos) ? s.substr(pos) : s.substr(pos, dot - pos);
        if (tok.empty()) return false;
        for (unsigned char ch : tok) {
            if (!std::isdigit(ch)) return false;
        }
        try {
            parts[idx++] = std::stoi(tok);
        } catch (...) {
            return false;
        }
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    if (idx == 0) return false;
    out = {parts[0], parts[1], parts[2]};
    return true;
}

struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
    ~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    operator HINTERNET() const { return h; }
    explicit operator bool() const { return h != nullptr; }
};

bool http_get_impl(
    const std::string& url_utf8,
    const std::function<bool(const uint8_t*, size_t)>& sink,
    std::string& err_out,
    DWORD timeout_ms = 12000,
    uint64_t* content_length = nullptr // set before the first sink call; 0 if the server did not say
) {
    std::wstring wurl = utf8_to_wide(url_utf8);
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        err_out = "Invalid URL.";
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
        err_out = "Refusing non-HTTPS update URL.";
        return false;
    }

    std::wstring ua = L"GTMF-Mod-Manager/" + utf8_to_wide(kAppVersion);
    WinHttpHandle session(WinHttpOpen(
        ua.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    ));
    if (!session) {
        err_out = "WinHttpOpen failed.";
        return false;
    }
    WinHttpSetTimeouts(session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

    WinHttpHandle conn(WinHttpConnect(session, host, uc.nPort, 0));
    if (!conn) {
        err_out = "Could not connect to update server.";
        return false;
    }

    WinHttpHandle req(WinHttpOpenRequest(
        conn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE
    ));
    if (!req) {
        err_out = "WinHttpOpenRequest failed.";
        return false;
    }

    // Allow HTTPS redirects (GitHub releases redirect to objects.githubusercontent.com)
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    std::wstring hdrs = L"Accept: application/vnd.github+json\r\n";
    if (!WinHttpSendRequest(req, hdrs.c_str(), static_cast<DWORD>(hdrs.size()), WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        err_out = "Network request failed (offline or blocked).";
        return false;
    }
    if (!WinHttpReceiveResponse(req, nullptr)) {
        err_out = "No response from update server.";
        return false;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        err_out = "Update server returned HTTP " + std::to_string(status) + ".";
        return false;
    }

    if (content_length) {
        DWORD len = 0;
        DWORD len_sz = sizeof(len);
        bool have = WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &len, &len_sz, WINHTTP_NO_HEADER_INDEX);
        *content_length = have ? len : 0;
    }

    std::vector<uint8_t> buf(32768);
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) {
            err_out = "Connection interrupted while reading update.";
            return false;
        }
        if (avail == 0) break;
        if (avail > buf.size()) buf.resize(avail);
        DWORD read = 0;
        if (!WinHttpReadData(req, buf.data(), avail, &read)) {
            err_out = "Read error while downloading update.";
            return false;
        }
        if (read == 0) break;
        if (!sink(buf.data(), read)) {
            err_out = "Failed to store downloaded update data.";
            return false;
        }
    }
    return true;
}

bool http_get_string(const std::string& url, std::string& out, std::string& err_out, DWORD timeout_ms = 8000) {
    out.clear();
    return http_get_impl(url, [&](const uint8_t* data, size_t n) {
        if (out.size() + n > 4 * 1024 * 1024) return false;
        out.append(reinterpret_cast<const char*>(data), n);
        return true;
    }, err_out, timeout_ms);
}

bool http_download_file(
    const std::string& url,
    const fs::path& dest,
    std::string& err_out,
    DWORD timeout_ms = 60000,
    const ProgressFn& on_progress = nullptr
) {
    std::ofstream f(dest, std::ios::binary | std::ios::trunc);
    if (!f) {
        err_out = "Cannot create temporary download file.";
        return false;
    }
    uint64_t total = 0;
    uint64_t expected = 0;
    bool cancelled = false;
    bool ok = http_get_impl(url, [&](const uint8_t* data, size_t n) {
        total += n;
        if (total > 512ull * 1024ull * 1024ull) return false; // sanity cap: 512 MB for large mod packs
        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
        if (!f) return false;
        if (on_progress && !on_progress(total, expected)) {
            cancelled = true;
            return false;
        }
        return true;
    }, err_out, timeout_ms, &expected);
    if (cancelled) err_out = "Download cancelled.";
    if (ok && expected > 0 && total != expected) {
        err_out = "Download was cut off before it finished. Please try again.";
        ok = false;
    }
    f.flush();
    f.close();
    if (!ok) {
        std::error_code ec;
        fs::remove(dest, ec);
    }
    return ok;
}

bool is_dir_writable(const fs::path& dir) {
    fs::path probe = dir / (L".gtmf_mm_write_probe_" + std::to_wstring(GetCurrentProcessId()));
    std::ofstream f(probe, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.put('1');
    f.close();
    std::error_code ec;
    fs::remove(probe, ec);
    return true;
}

} // namespace

bool is_newer_version(const std::string& current, const std::string& candidate) {
    std::tuple<int, int, int> cur_v, cand_v;
    if (!parse_semver_tuple(current, cur_v)) return false;
    if (!parse_semver_tuple(candidate, cand_v)) return false;
    return cand_v > cur_v;
}

bool is_untracked_legacy_version(
    const std::string& installed_tag,
    const std::string& version,
    const std::string& source_note
) {
    if (!installed_tag.empty()) return false;
    if (source_note.find("Adopted") != std::string::npos) return true;
    std::string v = to_lower_ascii(version);
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.erase(v.begin());
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
    if (v.empty()) return true;
    // Graviteam desc.addpack default integer version = 100 formats as "v1.00" / "1.00" (not a GitHub semver tag).
    if (v == "v1.00" || v == "1.00" || v == "v1.0" || v == "1.0") return true;
    return false;
}

bool is_mod_update_available(
    const std::string& installed_tag,
    const std::string& version,
    const std::string& source_note,
    const std::string& latest_tag
) {
    if (latest_tag.empty()) return false;
    if (!installed_tag.empty()) {
        return is_newer_version(installed_tag, latest_tag);
    }
    if (is_untracked_legacy_version(installed_tag, version, source_note)) {
        return true;
    }
    return is_newer_version(version, latest_tag);
}

bool is_catalog_mod(const std::string& mod_id, const std::string& source_repo) {
    if (!source_repo.empty()) return _strnicmp(source_repo.c_str(), "propst-design/", 14) == 0;
    for (const char* id : {
        "gtmf_coop", "gtmf_trench_dig", "tiger2", "gore_mod", "gtmf_tactical_qol", "battlefield_fx",
        "gtmf_2_player_co_op_mod", "gtmf_trench_digging_mod", // zips without gtmf_mod.json, added by hand
    }) {
        if (_stricmp(mod_id.c_str(), id) == 0) return true;
    }
    return false;
}

const CatalogModEntry* find_catalog_entry_for_mod(
    const std::vector<CatalogModEntry>& catalog,
    const std::string& mod_id,
    const std::string& source_repo
) {
    if (!source_repo.empty()) {
        for (const auto& c : catalog) {
            if (!c.repo.empty() && _stricmp(source_repo.c_str(), c.repo.c_str()) == 0) {
                return &c;
            }
        }
    }
    if (!mod_id.empty()) {
        for (const auto& c : catalog) {
            if (!c.id.empty() && _stricmp(mod_id.c_str(), c.id.c_str()) == 0) {
                return &c;
            }
        }
    }
    return nullptr;
}

std::vector<PendingModUpdate> collect_updatable_mods(
    const std::vector<ModUpdateCandidate>& mods,
    const std::vector<CatalogModEntry>& catalog
) {
    std::vector<PendingModUpdate> out;
    for (const auto& m : mods) {
        const CatalogModEntry* c = find_catalog_entry_for_mod(catalog, m.id, m.source_repo);
        if (!c || c->latest_tag.empty() || c->asset_url.empty()) continue;
        if (is_mod_update_available(m.installed_tag, m.version, m.source_note, c->latest_tag)) {
            out.push_back(PendingModUpdate{m.id, m.name, *c});
        }
    }
    return out;
}

std::string sha256_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};

    DWORD hash_obj_len = 0, cb = 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hash_obj_len), sizeof(hash_obj_len), &cb, 0);
    std::vector<uint8_t> hash_obj(hash_obj_len);

    std::string hex;
    if (BCryptCreateHash(alg, &hash, hash_obj.data(), hash_obj_len, nullptr, 0, 0) == 0) {
        std::array<char, 32768> chunk;
        while (f) {
            f.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            std::streamsize got = f.gcount();
            if (got > 0) {
                BCryptHashData(hash, reinterpret_cast<PUCHAR>(chunk.data()), static_cast<ULONG>(got), 0);
            }
        }
        uint8_t digest[32] = {};
        if (BCryptFinishHash(hash, digest, 32, 0) == 0) {
            static const char* kHex = "0123456789abcdef";
            hex.reserve(64);
            for (uint8_t b : digest) {
                hex.push_back(kHex[(b >> 4) & 0xF]);
                hex.push_back(kHex[b & 0xF]);
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

std::string parse_sha256sums(const std::string& content, const std::string& filename) {
    std::string target = to_lower_ascii(filename);
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream ls(line);
        std::string hash, name;
        if (!(ls >> hash >> name)) continue;
        // Handle optional '*' binary-mode prefix
        if (!name.empty() && name.front() == '*') name.erase(name.begin());
        if (to_lower_ascii(name) == target && hash.size() == 64) {
            bool all_hex = std::all_of(hash.begin(), hash.end(), [](unsigned char c) {
                return std::isxdigit(c) != 0;
            });
            if (all_hex) return to_lower_ascii(hash);
        }
    }
    return {};
}

void cleanup_old_binary(const fs::path& exe_path) {
    fs::path old_path = exe_path;
    old_path += L".old";
    std::error_code ec;
    if (!fs::exists(old_path, ec)) return;
    // Retry briefly in case the previous process just finished exiting
    for (int i = 0; i < 6; ++i) {
        if (fs::remove(old_path, ec) || !fs::exists(old_path, ec)) return;
        Sleep(150);
    }
}

ReleaseInfo check_latest_release(const std::string& current_version, const std::string& repo) {
    ReleaseInfo info;
    std::string url = "https://api.github.com/repos/" + repo + "/releases/latest";
    std::string body;
    std::string err;
    if (!http_get_string(url, body, err, 6000)) {
        info.error = err;
        return info;
    }

    try {
        json j = json::parse(body);
        info.checked = true;
        info.tag_name = j.value("tag_name", "");
        info.html_url = j.value("html_url", "");
        info.latest_version = info.tag_name;
        if (!info.latest_version.empty() && (info.latest_version[0] == 'v' || info.latest_version[0] == 'V')) {
            info.latest_version.erase(info.latest_version.begin());
        }

        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                std::string name = to_lower_ascii(a.value("name", ""));
                std::string dl = a.value("browser_download_url", "");
                if (name == to_lower_ascii(kReleaseExeName)) info.exe_download_url = dl;
                else if (name == to_lower_ascii(kReleaseSumsName)) info.sums_download_url = dl;
            }
        }

        info.update_available = !info.exe_download_url.empty() && is_newer_version(current_version, info.tag_name);
    } catch (const std::exception& ex) {
        info.error = std::string("Invalid release metadata: ") + ex.what();
    }
    return info;
}

ApplyResult download_and_apply_update(
    const ReleaseInfo& info,
    const fs::path& exe_path,
    std::function<void(const std::string&)> on_status
) {
    ApplyResult res;
    if (info.exe_download_url.empty()) {
        res.error = "Release is missing executable download URL.";
        return res;
    }
    if (info.sums_download_url.empty()) {
        res.error = "Release is missing SHA256SUMS.txt; refusing unverified auto-update.";
        res.open_in_browser = true;
        return res;
    }

    fs::path dir = exe_path.parent_path();
    if (!is_dir_writable(dir)) {
        res.error = "Executable folder is read-only; opening release page in your browser.";
        res.open_in_browser = true;
        return res;
    }

    if (on_status) on_status("Downloading checksum for " + info.tag_name + "...");
    std::string sums_body, err;
    if (!http_get_string(info.sums_download_url, sums_body, err, 12000)) {
        res.error = "Failed to fetch SHA256SUMS.txt: " + err;
        return res;
    }
    std::string expected_sha = parse_sha256sums(sums_body, kReleaseExeName);
    if (expected_sha.size() != 64) {
        res.error = "SHA256SUMS.txt did not contain a valid digest for " + std::string(kReleaseExeName) + ".";
        return res;
    }

    fs::path new_path = exe_path;
    new_path += L".new";
    fs::path old_path = exe_path;
    old_path += L".old";

    if (on_status) on_status("Downloading " + info.tag_name + "...");
    if (!http_download_file(info.exe_download_url, new_path, err, 45000)) {
        res.error = "Download failed: " + err;
        return res;
    }

    // Verify PE header ("MZ") + minimum sane size + exact SHA-256 match
    if (on_status) on_status("Verifying SHA-256 signature...");
    std::error_code ec;
    auto fsz = fs::file_size(new_path, ec);
    if (ec || fsz < 65536) {
        fs::remove(new_path, ec);
        res.error = "Downloaded update file is unexpectedly small or corrupted.";
        return res;
    }
    {
        std::ifstream f(new_path, std::ios::binary);
        char mz[2] = {};
        f.read(mz, 2);
        if (mz[0] != 'M' || mz[1] != 'Z') {
            f.close();
            fs::remove(new_path, ec);
            res.error = "Downloaded file is not a valid Windows executable.";
            return res;
        }
    }

    std::string actual_sha = sha256_file(new_path);
    if (actual_sha != expected_sha) {
        fs::remove(new_path, ec);
        res.error = "SHA-256 mismatch! Update aborted for safety.";
        return res;
    }

    // Atomic Win32 rename-and-relaunch swap (no .bat needed!)
    if (on_status) on_status("Installing " + info.tag_name + " & restarting...");
    fs::remove(old_path, ec);
    if (!MoveFileExW(exe_path.c_str(), old_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        fs::remove(new_path, ec);
        res.error = "Could not move current executable out of the way (Win32 error " + std::to_string(GetLastError()) + ").";
        return res;
    }

    if (!MoveFileExW(new_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD move_err = GetLastError();
        // Roll back immediately so the app is never missing!
        MoveFileExW(old_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        fs::remove(new_path, ec);
        res.error = "Could not place new executable (rolled back cleanly, Win32 error " + std::to_string(move_err) + ").";
        return res;
    }

    // Launch the updated executable
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::wstring cmd = L"\"" + exe_path.wstring() + L"\"";
    if (!CreateProcessW(exe_path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        res.error = "Updated successfully, but failed to auto-relaunch. Please reopen GTMF-Mod-Manager.exe.";
        return res;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    res.ok = true;
    return res;
}

std::vector<CatalogModEntry> fetch_mod_catalog(const std::string& manager_repo) {
    std::vector<CatalogModEntry> fallback = {
        {
            "gtmf_coop",
            "propst-design/gtmf-coop",
            "GTMF 2-Player Co-op Mod",
            "dll",
            "propst-design",
            "Deterministic 2-player lockstep Co-op (Campaign & Quick Battle) with F6 in-game menu and diegetic tactical markers.",
        },
        {
            "gtmf_trench_dig",
            "propst-design/gtmf-trench-dig",
            "GTMF Trench Digging Mod",
            "dll",
            "propst-design",
            "Mid-battle 2-stage infantry trench digging (hasty foxholes to full prepared trenches) for Single-Player & Co-op.",
        },
        {
            "tiger2",
            "propst-design/gtmf-tiger2",
            "Tiger II (Pz.Kpfw. VI Ausf. B) Mod",
            "addon",
            "propst-design",
            "Playable Henschel-turret Tiger II heavy tank with custom 3D model, armor map, 8.8 cm KwK 43 L/71, and campaign/skirmish units.",
        },
        {
            "gore_mod",
            "propst-design/gtmf-gore-mod",
            "Grounded Blood & Heavy HE Gore Overhaul",
            "addon",
            "propst-design",
            "6-tier realistic blood and heavy-ordnance trauma escalation (persistent corpse pools, HE blast gore & debris). 100% cosmetic and Co-op lockstep safe.",
        },
        {
            "gtmf_tactical_qol",
            "propst-design/gtmf-tactical-qol",
            "GTMF Tactical QoL Overlay",
            "plugin",
            "propst-design",
            "Cover & Entrenchment Inspector (Alt+C), Live Rangefinder/Terrain LOS/Hull-Down Helper (Alt+R/G), Camera Bookmarks, Diegetic Commander View, Battle Event Feed, HQ Command-Link Visualizer, and 4 WW2 optical reticles. Works in SP & Co-op.",
        },
        {
            "battlefield_fx",
            "propst-design/gtmf-battlefield-fx",
            "Battlefield Smoke, Dust & Persistent Scars",
            "addon",
            "propst-design",
            "Heavier lingering muzzle-blast dust, towering burning-wreck oil smoke plumes & sparks, persistent crater soot & blast scorch marks, and richer night muzzle/flare glow. 100% Co-op lockstep-safe.",
        },
    };

    std::string url = "https://raw.githubusercontent.com/" + manager_repo + "/main/catalog.json";
    std::string body, err;
    if (!http_get_string(url, body, err, 6000)) {
        return fallback;
    }

    try {
        json j = json::parse(body);
        if (!j.contains("mods") || !j["mods"].is_array()) return fallback;
        std::vector<CatalogModEntry> out;
        for (const auto& item : j["mods"]) {
            CatalogModEntry e;
            e.id = item.value("id", "");
            e.repo = item.value("repo", "");
            e.name = item.value("name", e.repo);
            e.kind = item.value("kind", "addon");
            e.author = item.value("author", "");
            e.description = item.value("description", "");
            if (!e.repo.empty()) out.push_back(std::move(e));
        }
        return out.empty() ? fallback : out;
    } catch (...) {
        return fallback;
    }
}

CatalogModEntry fetch_repo_mod_release(const CatalogModEntry& base_entry) {
    CatalogModEntry out = base_entry;
    if (out.repo.empty()) {
        out.error = "Missing GitHub repository name (expected owner/repo).";
        return out;
    }

    std::string url = "https://api.github.com/repos/" + out.repo + "/releases/latest";
    std::string body, err;
    if (!http_get_string(url, body, err, 8000)) {
        out.error = err;
        return out;
    }

    try {
        json j = json::parse(body);
        out.release_checked = true;
        out.latest_tag = j.value("tag_name", "");
        out.html_url = j.value("html_url", "https://github.com/" + out.repo + "/releases");
        if (j.contains("body") && j["body"].is_string()) {
            out.release_notes = j["body"].get<std::string>();
            constexpr size_t kMaxNotes = 6000;
            if (out.release_notes.size() > kMaxNotes) {
                size_t n = kMaxNotes;
                while (n > 0 && (static_cast<unsigned char>(out.release_notes[n]) & 0xC0) == 0x80) --n; // keep UTF-8 whole
                out.release_notes.resize(n);
                out.release_notes += "...";
            }
        }
        if (out.name.empty() || out.name == out.repo) {
            std::string rname = j.value("name", "");
            if (!rname.empty()) out.name = rname;
        }
        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                std::string aname = a.value("name", "");
                std::string low = to_lower_ascii(aname);
                bool is_arch =
                    (low.size() >= 4 && low.compare(low.size() - 4, 4, ".zip") == 0) ||
                    (low.size() >= 7 && low.compare(low.size() - 7, 7, ".gt3ext") == 0) ||
                    (low.size() >= 13 && low.compare(low.size() - 13, 13, ".gt2extension") == 0);
                if (is_arch) {
                    out.asset_name = aname;
                    out.asset_url = a.value("browser_download_url", "");
                    out.asset_size = a.value("size", 0ull);
                    break;
                }
            }
        }
        if (out.asset_url.empty()) {
            out.error = "Latest release has no .zip / .gt3ext archive asset.";
        }
    } catch (const std::exception& ex) {
        out.error = std::string("Invalid GitHub release response: ") + ex.what();
    }
    return out;
}

bool download_mod_archive(
    const std::string& url,
    const fs::path& dest,
    std::string& err_out,
    const ProgressFn& on_progress
) {
    return http_download_file(url, dest, err_out, 120000, on_progress);
}

} // namespace gtmf::updater
