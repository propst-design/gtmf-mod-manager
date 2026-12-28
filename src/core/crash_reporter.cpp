#include "crash_reporter.h"
#include "version.h"

#include "../../third_party/json/json.hpp"
#include "../../third_party/miniz/miniz.h"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace gtmf::crash {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr size_t kMaxTextLogBytes = 256 * 1024;          // 256 KB tail cap per text log
constexpr uint64_t kMaxMinidumpBytes = 6ull * 1024ull * 1024ull; // 6 MB cap for optional minidump
constexpr size_t kMaxZipBytes = 7300000;                 // ~7.0 MB cap (safe under Discord 8/10 MB limits)

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string now_utc_iso() {
    SYSTEMTIME st = {};
    GetSystemTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::string make_report_id() {
    SYSTEMTIME st = {};
    GetSystemTime(&st);
    uint8_t rnd[3] = {0xA5, 0x5A, 0x3C};
    BCryptGenRandom(nullptr, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "GTMF-%04u%02u%02u-%02X%02X%02X",
                  st.wYear, st.wMonth, st.wDay, rnd[0], rnd[1], rnd[2]);
    return buf;
}

std::string detect_os_version() {
    using FnRtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto fn = reinterpret_cast<FnRtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (fn) {
            OSVERSIONINFOW osi = {};
            osi.dwOSVersionInfoSize = sizeof(osi);
            if (fn(&osi) == 0) {
                const char* label = (osi.dwMajorVersion == 10 && osi.dwBuildNumber >= 22000)
                    ? "Windows 11"
                    : (osi.dwMajorVersion == 10 ? "Windows 10" : "Windows");
                char buf[96];
                std::snprintf(buf, sizeof(buf), "%s (%lu.%lu.%lu) x64",
                              label, osi.dwMajorVersion, osi.dwMinorVersion, osi.dwBuildNumber);
                return buf;
            }
        }
    }
    return "Windows x64";
}

std::string wide_to_codepage(const std::wstring& w, UINT cp) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(cp, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(len, '\0');
    WideCharToMultiByte(cp, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

// Account name, profile folder name (often different) and computer name, in both UTF-8 and the
// system code page, since the game's own logs are not UTF-8. Longest first.
std::vector<std::string> get_private_names() {
    std::vector<std::wstring> wide;
    wchar_t buf[512] = {};
    DWORD sz = 512;
    if (GetUserNameW(buf, &sz)) wide.emplace_back(buf);
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, 512);
    if (n > 0 && n < 512) wide.push_back(fs::path(buf).filename().wstring());
    sz = 512;
    if (GetComputerNameW(buf, &sz)) wide.emplace_back(buf);

    std::vector<std::string> out;
    for (const auto& w : wide) {
        for (UINT cp : {static_cast<UINT>(CP_UTF8), static_cast<UINT>(CP_ACP)}) {
            std::string s = wide_to_codepage(w, cp);
            if (!s.empty() && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
    return out;
}

// Returns valid UTF-8 (bad bytes become U+FFFD) of at most max_bytes, never splitting a character.
// JSON output throws on anything else, and logs may hold any encoding.
std::string clean_utf8(const std::string& in, size_t max_bytes) {
    std::string out;
    size_t i = 0;
    while (i < in.size()) {
        const auto at = [&](size_t k) { return static_cast<unsigned char>(in[k]); };
        unsigned char c = at(i);
        size_t len = c < 0x80 ? 1 : (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        bool ok = len > 0 && i + len <= in.size();
        for (size_t k = 1; ok && k < len; ++k) ok = (at(i + k) & 0xC0) == 0x80;
        if (ok && len >= 3) {
            unsigned char d = at(i + 1);
            if ((c == 0xE0 && d < 0xA0) || (c == 0xED && d > 0x9F) || (c == 0xF0 && d < 0x90) || (c == 0xF4 && d > 0x8F)) ok = false;
        }
        std::string piece = ok ? in.substr(i, len) : std::string("\xEF\xBF\xBD");
        if (out.size() + piece.size() > max_bytes) break;
        out += piece;
        i += ok ? len : 1;
    }
    return out;
}

int64_t file_mtime_ticks(const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return 0;
    auto ft = fs::last_write_time(p, ec);
    if (ec) return 0;
    return ft.time_since_epoch().count();
}

uint64_t file_creation_ticks(const fs::path& p) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u = {};
    u.LowPart = fad.ftCreationTime.dwLowDateTime;
    u.HighPart = fad.ftCreationTime.dwHighDateTime;
    return u.QuadPart;
}

uint64_t file_write_win32_ticks(const fs::path& p) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u = {};
    u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    return u.QuadPart;
}

std::string read_head_text(const fs::path& p, size_t max_bytes = 4096) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::string out(max_bytes, '\0');
    f.read(out.data(), static_cast<std::streamsize>(max_bytes));
    out.resize(static_cast<size_t>(f.gcount()));
    return out;
}

bool starts_with_ci(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    return _strnicmp(s.c_str(), prefix.c_str(), prefix.size()) == 0;
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return _stricmp(s.c_str() + s.size() - suffix.size(), suffix.c_str()) == 0;
}

fs::path find_newest_matching_file(
    const fs::path& dir,
    const std::string& prefix,
    const std::string& suffix,
    int64_t* out_mtime = nullptr
) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return {};
    fs::path best;
    int64_t best_t = -1;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        std::string name = ent.path().filename().u8string();
        if (!prefix.empty() && !starts_with_ci(name, prefix)) continue;
        if (!suffix.empty() && !ends_with_ci(name, suffix)) continue;
        int64_t t = ent.last_write_time(ec).time_since_epoch().count();
        if (!ec && t > best_t) {
            best_t = t;
            best = ent.path();
        }
    }
    if (out_mtime) *out_mtime = (best_t > 0) ? best_t : 0;
    return best;
}

fs::path find_newest_matching_file_containing(
    const fs::path& dir,
    const std::string& prefix,
    const std::string& suffix,
    const std::string& needle,
    size_t max_head_bytes = 4096
) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return {};
    std::vector<std::pair<int64_t, fs::path>> candidates;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        std::string name = ent.path().filename().u8string();
        if (!prefix.empty() && !starts_with_ci(name, prefix)) continue;
        if (!suffix.empty() && !ends_with_ci(name, suffix)) continue;
        int64_t t = ent.last_write_time(ec).time_since_epoch().count();
        if (!ec) candidates.emplace_back(t, ent.path());
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    std::string needle_low = to_lower_ascii(needle);
    for (const auto& [_, p] : candidates) {
        std::string head = to_lower_ascii(read_head_text(p, max_head_bytes));
        if (head.find(needle_low) != std::string::npos) return p;
    }
    return {};
}

std::string read_tail_text(const fs::path& p, size_t max_bytes = kMaxTextLogBytes) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::streamoff sz = f.tellg();
    if (sz <= 0) return {};
    bool truncated = false;
    std::streamoff start = 0;
    if (static_cast<size_t>(sz) > max_bytes) {
        start = sz - static_cast<std::streamoff>(max_bytes);
        truncated = true;
    }
    f.seekg(start, std::ios::beg);
    std::string out(static_cast<size_t>(sz - start), '\0');
    f.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(f.gcount()));
    if (truncated) {
        // Align to next newline so we don't start mid-line
        auto nl = out.find('\n');
        if (nl != std::string::npos && nl + 1 < out.size()) {
            out.erase(0, nl + 1);
        }
        out = "[... truncated to last 256 KB ...]\n" + out;
    }
    return out;
}

std::vector<uint8_t> read_binary_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string first_nonempty_line(const std::string& text) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i < line.size()) return line.substr(i);
    }
    return {};
}

std::string find_line_containing(const std::string& text, const std::string& needle_ci) {
    std::string needle_low = to_lower_ascii(needle_ci);
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (to_lower_ascii(line).find(needle_low) != std::string::npos) {
            return line;
        }
    }
    return {};
}

bool is_email_char(unsigned char c) {
    return std::isalnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
}

bool is_ipv4_at(const std::string& s, size_t pos, size_t& end_out, std::string& ip_out) {
    if (pos > 0) {
        unsigned char prev = static_cast<unsigned char>(s[pos - 1]);
        if (std::isdigit(prev) || prev == '.') return false;
    }
    size_t cur = pos;
    int octets[4] = {};
    for (int part = 0; part < 4; ++part) {
        if (cur >= s.size() || !std::isdigit(static_cast<unsigned char>(s[cur]))) return false;
        size_t d_start = cur;
        int val = 0;
        while (cur < s.size() && std::isdigit(static_cast<unsigned char>(s[cur])) && (cur - d_start) < 4) {
            val = val * 10 + (s[cur] - '0');
            ++cur;
        }
        if (cur - d_start > 3 || val > 255) return false;
        octets[part] = val;
        if (part < 3) {
            if (cur >= s.size() || s[cur] != '.') return false;
            ++cur;
        }
    }
    if (cur < s.size()) {
        unsigned char next = static_cast<unsigned char>(s[cur]);
        if (std::isdigit(next) || next == '.') return false;
    }
    ip_out = s.substr(pos, cur - pos);
    end_out = cur;
    return true;
}

std::string redact_users_paths(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        if (i + 6 <= in.size() && _strnicmp(in.c_str() + i, "users", 5) == 0) {
            bool boundary_ok = (i == 0) || in[i - 1] == '\\' || in[i - 1] == '/' || in[i - 1] == ':' ||
                               std::isspace(static_cast<unsigned char>(in[i - 1])) || in[i - 1] == '"' || in[i - 1] == '\'';
            size_t sep_pos = i + 5;
            size_t sep_len = 0;
            if (boundary_ok && sep_pos < in.size()) {
                if (in[sep_pos] == '\\' && sep_pos + 1 < in.size() && in[sep_pos + 1] == '\\') sep_len = 2;
                else if (in[sep_pos] == '\\' || in[sep_pos] == '/') sep_len = 1;
            }
            if (sep_len > 0) {
                size_t seg_start = sep_pos + sep_len;
                size_t seg_end = seg_start;
                // Folder names may hold spaces and apostrophes ("John O'Brien"), so only stop at
                // characters Windows forbids in names. This can hide extra words; that is the safe side.
                while (seg_end < in.size() && static_cast<unsigned char>(in[seg_end]) >= 0x20 &&
                       !std::strchr("\\/:*?\"<>|", in[seg_end])) {
                    ++seg_end;
                }
                if (seg_end > seg_start) {
                    out.append(in, i, 5 + sep_len);
                    out.append("<REDACTED>");
                    i = seg_end;
                    continue;
                }
            }
        }
        out.push_back(in[i]);
        ++i;
    }
    return out;
}

// Replaces whole-word occurrences of a private name anywhere in the text.
std::string redact_name(const std::string& in, const std::string& name) {
    if (name.size() < 3) return in;
    // Everyday words would blank out normal log text; paths are already covered by redact_users_paths.
    static const char* const kCommon[] = {"user", "admin", "administrator", "game", "gamer", "player", "host",
                                          "client", "owner", "guest", "test", "windows", "error", "desktop"};
    const std::string low = to_lower_ascii(name);
    for (const char* w : kCommon) if (low == w) return in;
    auto is_word = [](char ch) { unsigned char c = static_cast<unsigned char>(ch); return c >= 0x80 || std::isalnum(c); };
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        size_t end = i + name.size();
        if (end <= in.size() && _strnicmp(in.c_str() + i, name.c_str(), name.size()) == 0 &&
            (i == 0 || !is_word(in[i - 1])) && (end == in.size() || !is_word(in[end]))) {
            out.append("<REDACTED>");
            i = end;
            continue;
        }
        out.push_back(in[i]);
        ++i;
    }
    return out;
}

// Blanks the player and profile names that the co-op mod and the game write in fixed places.
std::string redact_player_names(const std::string& in) {
    struct Rule { const char* start; const char* end; };
    static const Rule kRules[] = {
        {"HELLO from '", "' (role="},
        {"--name \"", "\""},
        {" name='", "' delay="},
        {"peer=", nullptr}, // ends at ", step=" or ")"
        {"player_name=", ""},
        {"Found cur profile '", "'"},
    };
    std::istringstream iss(in);
    std::string line, out;
    out.reserve(in.size());
    bool first = true;
    while (std::getline(iss, line)) {
        if (!first) out.push_back('\n');
        first = false;
        for (const auto& r : kRules) {
            size_t a = line.find(r.start);
            if (a == std::string::npos) continue;
            a += std::strlen(r.start);
            size_t b = std::string::npos;
            if (!r.end) {
                b = line.find(", step=", a);
                if (b == std::string::npos) b = line.rfind(')');
            } else if (*r.end) {
                b = line.find(r.end, a);
            }
            if (b == std::string::npos || b < a) b = line.size(); // unknown shape: hide the rest
            if (b == line.size() && b > a && line.back() == '\r') --b;
            if (b > a) line.replace(a, b - a, "<REDACTED_NAME>");
        }
        out += line;
    }
    if (!in.empty() && in.back() == '\n') out.push_back('\n');
    return out;
}

std::string redact_user_and_computer_lines(const std::string& in) {
    std::istringstream iss(in);
    std::string line;
    std::string out;
    out.reserve(in.size());
    bool first = true;
    while (std::getline(iss, line)) {
        if (!first) out.push_back('\n');
        first = false;
        std::string trimmed = line;
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
        if (starts_with_ci(trimmed, "user name:")) {
            out.append("User name: <REDACTED>");
        } else if (starts_with_ci(trimmed, "computer name:")) {
            out.append("Computer name: <REDACTED>");
        } else {
            out.append(line);
        }
    }
    if (!in.empty() && in.back() == '\n') out.push_back('\n');
    return out;
}

std::string redact_ips_emails_steamids(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        // 1. Steam64 ID (17 digits starting with 7656119)
        if (i + 17 <= in.size() && std::memcmp(in.data() + i, "7656119", 7) == 0) {
            bool prev_dig = (i > 0) && std::isdigit(static_cast<unsigned char>(in[i - 1]));
            bool all_dig = true;
            for (size_t k = 0; k < 17; ++k) {
                if (!std::isdigit(static_cast<unsigned char>(in[i + k]))) { all_dig = false; break; }
            }
            bool next_dig = (i + 17 < in.size()) && std::isdigit(static_cast<unsigned char>(in[i + 17]));
            if (!prev_dig && all_dig && !next_dig) {
                out.append("<REDACTED_STEAMID>");
                i += 17;
                continue;
            }
        }

        // 2. IPv4 address (strictly 4 octets 0..255; preserves 127.0.0.1 and 0.0.0.0)
        if (std::isdigit(static_cast<unsigned char>(in[i]))) {
            size_t ip_end = 0;
            std::string ip;
            if (is_ipv4_at(in, i, ip_end, ip)) {
                if (ip == "127.0.0.1" || ip == "0.0.0.0") {
                    out.append(ip);
                } else {
                    out.append("<REDACTED_IP>");
                }
                i = ip_end;
                continue;
            }
        }

        // 3. Email address
        if (in[i] == '@' && !out.empty() && is_email_char(static_cast<unsigned char>(out.back()))) {
            size_t dom_start = i + 1;
            size_t dom_end = dom_start;
            bool has_dot = false;
            while (dom_end < in.size() && (std::isalnum(static_cast<unsigned char>(in[dom_end])) || in[dom_end] == '.' || in[dom_end] == '-')) {
                if (in[dom_end] == '.') has_dot = true;
                ++dom_end;
            }
            if (has_dot && dom_end > dom_start + 2) {
                while (!out.empty() && is_email_char(static_cast<unsigned char>(out.back()))) {
                    out.pop_back();
                }
                out.append("<REDACTED_EMAIL>");
                i = dom_end;
                continue;
            }
        }

        out.push_back(in[i]);
        ++i;
    }
    return out;
}

struct StagedEntry {
    std::string archive_path;
    std::string category;
    std::string description;
    std::vector<uint8_t> bytes;
    bool is_binary_dump = false;
    bool scrubbed = true;
};

bool pack_entries_to_zip(const std::vector<StagedEntry>& entries, std::vector<uint8_t>& out_zip) {
    mz_zip_archive z = {};
    if (!mz_zip_writer_init_heap(&z, 0, 0)) return false;
    bool ok = true;
    for (const auto& e : entries) {
        if (!mz_zip_writer_add_mem(&z, e.archive_path.c_str(), e.bytes.data(), e.bytes.size(), MZ_DEFAULT_COMPRESSION)) {
            ok = false;
            break;
        }
    }
    void* buf = nullptr;
    size_t sz = 0;
    if (ok && mz_zip_writer_finalize_heap_archive(&z, &buf, &sz)) {
        out_zip.assign(static_cast<uint8_t*>(buf), static_cast<uint8_t*>(buf) + sz);
        mz_free(buf);
    } else {
        ok = false;
    }
    mz_zip_writer_end(&z);
    return ok;
}

} // namespace

std::string scrub_diagnostic_text(const std::string& input, const std::string& extra_username) {
    if (input.empty()) return {};
    std::string s = redact_user_and_computer_lines(input);
    s = redact_users_paths(s);
    s = redact_player_names(s);
    s = redact_name(s, extra_username);
    for (const auto& name : get_private_names()) s = redact_name(s, name);
    s = redact_ips_emails_steamids(s);
    return s;
}

SessionBaseline capture_session_baseline(const fs::path& game_dir) {
    SessionBaseline b;
    if (game_dir.empty()) return b;
    b.crash_info_mtime = file_mtime_ticks(game_dir / "out" / "crash_info.txt");
    b.minidump_mtime = file_mtime_ticks(game_dir / "out" / "minidump.dmp");
    b.hang_dump_mtime = file_mtime_ticks(game_dir / "out" / "hang_minidump.dmp");
    find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "desync_report_", ".txt", &b.desync_report_mtime);
    find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "bridge_", ".log", &b.bridge_log_mtime);
    return b;
}

static DetectedIncident detect_session_incident_raw(const fs::path& game_dir, const SessionBaseline& baseline) {
    DetectedIncident inc;
    if (game_dir.empty()) return inc;

    int64_t crash_t = file_mtime_ticks(game_dir / "out" / "crash_info.txt");
    int64_t mini_t = file_mtime_ticks(game_dir / "out" / "minidump.dmp");
    int64_t hang_t = file_mtime_ticks(game_dir / "out" / "hang_minidump.dmp");

    int64_t desync_t = 0;
    fs::path desync_p = find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "desync_report_", ".txt", &desync_t);

    int64_t bridge_t = 0;
    fs::path bridge_p = find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "bridge_", ".log", &bridge_t);

    std::error_code ec;
    bool mini_fresh = (mini_t > 0 && mini_t > baseline.minidump_mtime);
    bool hang_fresh = (hang_t > 0 && hang_t > baseline.hang_dump_mtime);
    if (mini_fresh && (!hang_fresh || mini_t >= hang_t)) {
        inc.has_minidump = true;
        inc.minidump_name = "minidump.dmp";
        inc.minidump_size = fs::file_size(game_dir / "out" / "minidump.dmp", ec);
    } else if (hang_fresh) {
        inc.has_minidump = true;
        inc.minidump_name = "hang_minidump.dmp";
        inc.minidump_size = fs::file_size(game_dir / "out" / "hang_minidump.dmp", ec);
    }

    if ((crash_t > 0 && crash_t > baseline.crash_info_mtime) ||
        (mini_t > 0 && mini_t > baseline.minidump_mtime)) {
        inc.detected = true;
        inc.kind = "crash";
        inc.title = "Game Crash Detected";
        std::string raw = read_tail_text(game_dir / "out" / "crash_info.txt", 4096);
        std::string line = first_nonempty_line(scrub_diagnostic_text(raw));
        inc.headline = !line.empty() ? line : "Game crashed unexpectedly (minidump written).";
        inc.timestamp_utc = now_utc_iso();
        return inc;
    }

    if (hang_t > 0 && hang_t > baseline.hang_dump_mtime) {
        inc.detected = true;
        inc.kind = "hang";
        inc.title = "Game Freeze / Hang Detected";
        inc.headline = "Engine detected a freeze/hang (hang_minidump.dmp).";
        inc.timestamp_utc = now_utc_iso();
        return inc;
    }

    if (!desync_p.empty() && desync_t > baseline.desync_report_mtime) {
        inc.detected = true;
        inc.kind = "coop_desync";
        inc.title = "Co-op Desync Detected";
        std::string raw = read_tail_text(desync_p, 16384);
        std::string first_line = first_nonempty_line(raw);
        if (to_lower_ascii(first_line).find("host") != std::string::npos) inc.detected_coop_role = "host";
        else if (to_lower_ascii(first_line).find("client") != std::string::npos) inc.detected_coop_role = "client";
        std::string diff_line = find_line_containing(raw, "first difference");
        if (diff_line.empty()) diff_line = find_line_containing(raw, "desync");
        inc.headline = scrub_diagnostic_text(!diff_line.empty() ? diff_line : "Co-op desync report generated.");
        inc.timestamp_utc = now_utc_iso();
        return inc;
    }

    if (!bridge_p.empty() && bridge_t > baseline.bridge_log_mtime) {
        std::string raw = read_tail_text(bridge_p, 32768);
        std::string dline = find_line_containing(raw, "DESYNC");
        if (!dline.empty()) {
            inc.detected = true;
            inc.kind = "coop_desync";
            inc.title = "Co-op Desync Detected";
            inc.headline = scrub_diagnostic_text(dline);
            inc.timestamp_utc = now_utc_iso();
            return inc;
        }
    }

    return inc;
}

DetectedIncident detect_session_incident(const fs::path& game_dir, const SessionBaseline& baseline) {
    DetectedIncident inc = detect_session_incident_raw(game_dir, baseline);
    inc.headline = clean_utf8(inc.headline, 300); // log text goes straight into the UI's JSON
    return inc;
}

BuiltReport build_crash_report(const fs::path& game_dir, const ReportRequest& req) {
    BuiltReport out;
    out.report_id = make_report_id();
    out.timestamp_utc = now_utc_iso();
    std::string os_ver = detect_os_version();
    std::string app_ver = req.app_version.empty() ? std::string(kAppVersion) : req.app_version;
    std::string game_title = req.game_title.empty() ? std::string("Graviteam Tactics: Mius-Front") : req.game_title;
    std::string kind = req.kind.empty() ? std::string("bug") : req.kind;

    std::vector<StagedEntry> staged;
    auto add_text_file = [&](const fs::path& src, const std::string& arc, const std::string& cat, const std::string& desc) {
        std::error_code ec;
        if (!fs::is_regular_file(src, ec)) return;
        std::string raw = read_tail_text(src);
        if (raw.empty()) return;
        std::string cleaned = scrub_diagnostic_text(raw);
        StagedEntry e;
        e.archive_path = arc;
        e.category = cat;
        e.description = desc;
        e.bytes.assign(cleaned.begin(), cleaned.end());
        e.is_binary_dump = false;
        e.scrubbed = true;
        staged.push_back(std::move(e));
    };

    // Locate Co-op battle log (mode=TACGAME) first so menu-only logs don't shadow battle logs,
    // and use its creation time to filter out stale crash_info.txt from earlier sessions.
    fs::path tacgame_mod_log = find_newest_matching_file_containing(
        game_dir / "gtmf_coop" / "logs", "mod_", ".log", "mode=TACGAME", 4096
    );
    fs::path newest_mod_log = find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "mod_", ".log");
    uint64_t tacgame_creation_w = !tacgame_mod_log.empty() ? file_creation_ticks(tacgame_mod_log) : 0;

    fs::path crash_info_path = game_dir / "out" / "crash_info.txt";
    fs::path crash_dmp = game_dir / "out" / "minidump.dmp";
    fs::path hang_dmp = game_dir / "out" / "hang_minidump.dmp";
    int64_t crash_info_t = file_mtime_ticks(crash_info_path);
    int64_t crash_dmp_t = file_mtime_ticks(crash_dmp);
    int64_t hang_dmp_t = file_mtime_ticks(hang_dmp);

    bool is_crash_info_fresh = false;
    if (crash_info_t > 0) {
        if (req.has_session_baseline) {
            is_crash_info_fresh = (crash_info_t > req.session_baseline.crash_info_mtime);
        } else {
            uint64_t crash_w = file_write_win32_ticks(crash_info_path);
            uint64_t hang_w = file_write_win32_ticks(hang_dmp);
            uint64_t common_w = file_write_win32_ticks(game_dir / "out" / "common_engine.log");
            is_crash_info_fresh = true;
            if (tacgame_creation_w > 0 && crash_w > 0 && crash_w < tacgame_creation_w) {
                is_crash_info_fresh = false;
            }
            if (kind == "hang" && hang_w > 0 && crash_w > 0 && hang_w > crash_w + 50000000ull) {
                is_crash_info_fresh = false;
            }
            if (common_w > 0 && crash_w > 0 && common_w > crash_w + 3000000000ull) {
                is_crash_info_fresh = false;
            }
        }
    }

    // Never include out/sysinfo.log (contains username, computer name, and full running process list).
    if (is_crash_info_fresh) {
        add_text_file(crash_info_path, "game/crash_info.txt", "Game Crash", "Crash exception & module offset");
    }
    add_text_file(game_dir / "out" / "render_info.log", "game/render_info.log", "Game Info", "GPU / D3D11 adapter info");
    add_text_file(game_dir / "out" / "audio_info.log", "game/audio_info.log", "Game Info", "Audio device info");
    add_text_file(game_dir / "out" / "common_engine.log", "game/common_engine.log", "Game Log", "Latest engine log");
    {
        int64_t eng_crash_t = 0;
        fs::path eng_crash_p = find_newest_matching_file(game_dir / "out", "common_engine_crash_", ".log", &eng_crash_t);
        if (!eng_crash_p.empty()) {
            bool eng_crash_fresh = true;
            if (req.has_session_baseline && !is_crash_info_fresh &&
                req.session_baseline.crash_info_mtime > 0 && eng_crash_t <= req.session_baseline.crash_info_mtime) {
                eng_crash_fresh = false;
            } else if (!req.has_session_baseline && tacgame_creation_w > 0) {
                uint64_t ew = file_write_win32_ticks(eng_crash_p);
                if (ew > 0 && ew < tacgame_creation_w) eng_crash_fresh = false;
            }
            if (eng_crash_fresh) {
                add_text_file(eng_crash_p, "game/common_engine_crash_latest.log", "Game Crash", "Latest engine crash log");
            }
        }
    }

    if (auto p = find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "desync_report_", ".txt"); !p.empty()) {
        add_text_file(p, "coop/desync_report.txt", "Co-op", "Co-op desync diagnostic report");
    }
    if (!tacgame_mod_log.empty()) {
        add_text_file(tacgame_mod_log, "coop/mod_latest.log", "Co-op", "Latest Co-op battle log (mode=TACGAME)");
        if (!newest_mod_log.empty() && newest_mod_log != tacgame_mod_log) {
            add_text_file(newest_mod_log, "coop/mod_menu_latest.log", "Co-op", "Latest Co-op menu log");
        }
    } else if (!newest_mod_log.empty()) {
        add_text_file(newest_mod_log, "coop/mod_latest.log", "Co-op", "Latest Co-op mod DLL log");
    }
    if (auto p = find_newest_matching_file(game_dir / "gtmf_coop" / "logs", "bridge_", ".log"); !p.empty()) {
        add_text_file(p, "coop/bridge_latest.log", "Co-op", "Latest Co-op network bridge log");
    }
    add_text_file(game_dir / "gtmf_coop.ini", "coop/gtmf_coop.ini", "Co-op Config", "Co-op INI (IPs redacted)");

    add_text_file(game_dir / "gtmf_plugins" / "loader.log", "mods/loader.log", "Plugin Loader", "Universal plugin loader log");
    if (fs::is_regular_file(game_dir / "gtmf_plugins" / "gtmf_tactical_qol" / "gtmf_tactical_qol.log")) {
        add_text_file(game_dir / "gtmf_plugins" / "gtmf_tactical_qol" / "gtmf_tactical_qol.log", "mods/gtmf_tactical_qol.log", "Plugin Log", "Tactical QoL plugin log");
    } else {
        add_text_file(game_dir / "gtmf_tactical_qol.log", "mods/gtmf_tactical_qol.log", "Plugin Log", "Tactical QoL plugin log");
    }
    if (auto p = find_newest_matching_file(game_dir / "gtmf_trench_dig" / "logs", "", ".log"); !p.empty()) {
        add_text_file(p, "mods/trench_latest.log", "Mod Log", "Latest Trench Digging log");
    }

    // Derive headline
    for (const auto& e : staged) {
        if (e.archive_path == "game/crash_info.txt") {
            std::string txt(e.bytes.begin(), e.bytes.end());
            out.headline = first_nonempty_line(txt);
            break;
        }
    }
    if (out.headline.empty() && kind == "coop_desync") {
        for (const auto& e : staged) {
            if (e.archive_path == "coop/desync_report.txt") {
                std::string txt(e.bytes.begin(), e.bytes.end());
                out.headline = find_line_containing(txt, "first difference");
                if (out.headline.empty()) out.headline = first_nonempty_line(txt);
                break;
            }
        }
    }
    if (out.headline.empty()) {
        if (kind == "hang") out.headline = "Game freeze/hang reported";
        else if (kind == "coop_desync") out.headline = "Co-op desync reported";
        else if (kind == "crash") out.headline = "Game crash reported";
        else out.headline = "Manual bug report";
    }
    out.headline = clean_utf8(out.headline, 300);

    // Optional minidump (prefer fresh / session-matching dump)
    std::error_code ec;
    fs::path dump_path;
    if (req.has_session_baseline) {
        bool crash_dmp_fresh = (crash_dmp_t > 0 && crash_dmp_t > req.session_baseline.minidump_mtime);
        bool hang_dmp_fresh = (hang_dmp_t > 0 && hang_dmp_t > req.session_baseline.hang_dump_mtime);
        if (kind == "hang" && hang_dmp_fresh) dump_path = hang_dmp;
        else if (crash_dmp_fresh && (!hang_dmp_fresh || crash_dmp_t >= hang_dmp_t)) dump_path = crash_dmp;
        else if (hang_dmp_fresh) dump_path = hang_dmp;
    } else {
        bool crash_dmp_ok = (crash_dmp_t > 0) &&
            (tacgame_creation_w == 0 || file_write_win32_ticks(crash_dmp) >= tacgame_creation_w);
        bool hang_dmp_ok = (hang_dmp_t > 0) &&
            (tacgame_creation_w == 0 || file_write_win32_ticks(hang_dmp) >= tacgame_creation_w);
        if (kind == "hang" && hang_dmp_ok) dump_path = hang_dmp;
        else if (crash_dmp_ok && (!hang_dmp_ok || crash_dmp_t >= hang_dmp_t)) dump_path = crash_dmp;
        else if (hang_dmp_ok) dump_path = hang_dmp;
    }

    if (!dump_path.empty()) {
        out.minidump_available = true;
        out.minidump_name = dump_path.filename().u8string();
        out.minidump_size = fs::file_size(dump_path, ec);
        if (req.include_minidump) {
            if (out.minidump_size <= kMaxMinidumpBytes) {
                auto bytes = read_binary_file(dump_path);
                if (!bytes.empty()) {
                    staged.push_back({
                        "game/" + out.minidump_name,
                        "Binary Minidump",
                        "Optional engine crash minidump (not text-scrubbed)",
                        std::move(bytes),
                        true,
                        false
                    });
                }
            } else {
                out.minidump_omitted_for_size = true;
            }
        }
    }

    // Build summary.json
    std::string scrubbed_note = clean_utf8(scrub_diagnostic_text(req.user_note), 1500);

    json mods_json = json::array();
    json enabled_mods_compact = json::array();
    for (const auto& m : req.mods) {
        mods_json.push_back({
            {"id", m.id},
            {"name", m.name},
            {"kind", m.kind},
            {"version", m.version},
            {"enabled", m.enabled},
            {"load_rank", m.load_rank},
        });
        if (m.enabled) {
            enabled_mods_compact.push_back({
                {"id", m.id},
                {"name", m.name},
                {"kind", m.kind},
                {"version", m.version},
                {"load_rank", m.load_rank},
            });
        }
    }

    json summary = {
        {"report_id", out.report_id},
        {"timestamp_utc", out.timestamp_utc},
        {"kind", kind},
        {"coop_role", req.coop_role},
        {"headline", out.headline},
        {"user_note", scrubbed_note},
        {"app_version", app_ver},
        {"game_title", game_title},
        {"os_version", os_ver},
        {"auto_merge_enabled", req.auto_merge_enabled},
        {"merged_tables", req.merged_tables},
        {"plugin_loader_active", req.plugin_loader_active},
        {"mods", mods_json},
    };
    out.summary_json = summary.dump(2, ' ', false, json::error_handler_t::replace);

    staged.insert(staged.begin(), {
        "summary.json",
        "Report Metadata",
        "Mod list, versions, OS build, and report summary",
        std::vector<uint8_t>(out.summary_json.begin(), out.summary_json.end()),
        false,
        true
    });

    json payload = {
        {"report_id", out.report_id},
        {"timestamp_utc", out.timestamp_utc},
        {"kind", kind},
        {"coop_role", req.coop_role},
        {"headline", out.headline},
        {"user_note", scrubbed_note},
        {"app_version", app_ver},
        {"game_title", game_title},
        {"os_version", os_ver},
        {"auto_merge_enabled", req.auto_merge_enabled},
        {"merged_tables", req.merged_tables},
        {"plugin_loader_active", req.plugin_loader_active},
        {"include_minidump", false},
        {"enabled_mods", enabled_mods_compact},
    };

    auto finalize_files = [&]() {
        out.files.clear();
        out.total_uncompressed_bytes = 0;
        bool has_dump = false;
        for (const auto& e : staged) {
            out.files.push_back({
                e.archive_path,
                e.category,
                e.description,
                static_cast<uint64_t>(e.bytes.size()),
                e.is_binary_dump,
                e.scrubbed
            });
            out.total_uncompressed_bytes += static_cast<uint64_t>(e.bytes.size());
            if (e.is_binary_dump) has_dump = true;
        }
        payload["include_minidump"] = has_dump;
        out.payload_json = payload.dump(-1, ' ', false, json::error_handler_t::replace);
    };

    pack_entries_to_zip(staged, out.zip_bytes);
    if (out.zip_bytes.size() > kMaxZipBytes) {
        // Drop optional binary minidump if zip exceeds upload limit
        auto it = std::remove_if(staged.begin(), staged.end(), [](const StagedEntry& e) { return e.is_binary_dump; });
        if (it != staged.end()) {
            staged.erase(it, staged.end());
            out.minidump_omitted_for_size = true;
            pack_entries_to_zip(staged, out.zip_bytes);
        }
    }
    finalize_files();
    return out;
}

UploadResult upload_crash_report(const std::string& endpoint_url, const BuiltReport& report) {
    UploadResult res;
    res.report_id = report.report_id;

    if (endpoint_url.empty()) {
        res.error = "Crash report endpoint is not configured yet.";
        return res;
    }
    if (report.zip_bytes.empty()) {
        res.error = "Diagnostic bundle is empty.";
        return res;
    }

    std::wstring wurl = utf8_to_wide(endpoint_url);
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc) ||
        uc.nScheme != INTERNET_SCHEME_HTTPS) {
        res.error = "Invalid HTTPS crash report endpoint URL.";
        return res;
    }

    const std::string boundary = "----GTMFReportBoundary7MA4YWxkTrZu0gW";
    std::string body;
    body.reserve(report.payload_json.size() + report.zip_bytes.size() + 512);

    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"payload_json\"\r\n";
    body += "Content-Type: application/json\r\n\r\n";
    body += report.payload_json;
    body += "\r\n";

    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"bundle\"; filename=\"gtmf_report_" + report.report_id + ".zip\"\r\n";
    body += "Content-Type: application/zip\r\n\r\n";
    body.append(reinterpret_cast<const char*>(report.zip_bytes.data()), report.zip_bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    std::wstring ua = L"GTMF-Mod-Manager/" + utf8_to_wide(kAppVersion);
    HINTERNET session = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        res.error = "WinHttpOpen failed.";
        return res;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);

    HINTERNET conn = WinHttpConnect(session, host, uc.nPort, 0);
    HINTERNET req = conn ? WinHttpOpenRequest(conn, L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (!req) {
        if (conn) WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        res.error = "Could not connect to crash report server.";
        return res;
    }

    std::wstring hdrs =
        L"Content-Type: multipart/form-data; boundary=" + utf8_to_wide(boundary) + L"\r\n" +
        L"X-GTMF-Client: GTMF-Mod-Manager/" + utf8_to_wide(kAppVersion) + L"\r\n";

    BOOL sent = WinHttpSendRequest(
        req, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
        const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
        static_cast<DWORD>(body.size()), 0
    );
    if (!sent || !WinHttpReceiveResponse(req, nullptr)) {
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        res.error = "Network upload failed (offline or blocked).";
        return res;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    res.http_status = static_cast<int>(status);

    std::string resp_body;
    char buf[4096];
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
        DWORD to_read = std::min<DWORD>(avail, sizeof(buf));
        DWORD read = 0;
        if (!WinHttpReadData(req, buf, to_read, &read) || read == 0) break;
        if (resp_body.size() + read <= 65536) resp_body.append(buf, read);
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);

    if (status >= 200 && status < 300) {
        res.ok = true;
        return res;
    }

    try {
        json j = json::parse(resp_body);
        if (j.contains("error") && j["error"].is_string()) {
            res.error = j["error"].get<std::string>();
        }
    } catch (...) {}

    if (res.error.empty()) {
        if (status == 429) res.error = "Rate limit reached — please wait a few minutes before sending another report.";
        else res.error = "Report server returned HTTP " + std::to_string(status) + ".";
    }
    return res;
}

} // namespace gtmf::crash
