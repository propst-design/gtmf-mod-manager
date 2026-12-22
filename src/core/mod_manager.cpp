#include "mod_manager.h"
#include "azcf.h"
#include "azp3.h"
#include "process_guard.h"

#include "../../third_party/json/json.hpp"
#include "../../third_party/miniz/miniz.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_set>

namespace gtmf {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

const std::unordered_set<std::string> kOfficialAddonFolders = {
    "typhoon", "cold_spr", "rage_bridge", "pivot", "op_victory",
    "predators", "bird_grove", "count_bl", "stal_donets", "don_bend",
    "far_esc", "gops", "trlakes",
};

const std::unordered_set<std::string> kProtectedRootFiles = {
    "starter_x64.exe", "steam_api64.dll", "xaudio2_9redist.dll",
    "modmanager.bat", "modmanager.pyw", "gtmf-mod-manager.exe",
};

const std::unordered_set<std::string> kProtectedTopDirs = {
    "bin", "data", "docs", "new_updates", "out", "root", "users",
    "gtmf_mod_manager", "gtmf-mod-manager",
};

const std::vector<std::string> kKnownProxyDlls = {
    "dinput8.dll", "version.dll", "winmm.dll", "dxgi.dll", "d3d11.dll", "dsound.dll",
};

const std::unordered_set<std::string> kUserConfigExts = {
    ".ini", ".cfg", ".json", ".toml",
};

const std::unordered_set<std::string> kIgnoredImportNames = {
    ".git", ".venv", "__pycache__", ".ds_store", "thumbs.db", "desktop.ini",
};

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    });
    return s;
}

std::string slugify(const std::string& text, const std::string& fallback = "mod") {
    std::string out;
    bool last_us = true;
    for (unsigned char ch : text) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
            out.push_back(static_cast<char>(ch));
            last_us = false;
        } else if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
            last_us = false;
        } else if (!last_us) {
            out.push_back('_');
            last_us = true;
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.size() > 40) out.resize(40);
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? fallback : out;
}

std::string norm_rel(const std::string& raw) {
    std::string s = raw;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    std::vector<std::string> parts;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, '/')) {
        if (item.empty() || item == ".") continue;
        if (item == "..") throw ModManagerError("Unsafe relative path detected: " + raw);
        if (item.find(':') != std::string::npos) throw ModManagerError("Unsafe drive path detected: " + raw);
        parts.push_back(item);
    }
    std::string joined;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) joined.push_back('/');
        joined += parts[i];
    }
    return joined;
}

std::string now_iso() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm gmt = {};
    gmtime_s(&gmt, &tt);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &gmt);
    return buf;
}

std::vector<uint8_t> read_file_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw ModManagerError("Cannot open file for reading: " + p.u8string());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void atomic_write_bytes(const fs::path& path, const std::vector<uint8_t>& data) {
    fs::create_directories(path.parent_path());
    fs::path tmp = path;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) throw ModManagerError("Cannot write temp file: " + tmp.u8string());
        if (!data.empty()) {
            f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        f.flush();
        if (!f) throw ModManagerError("Disk write failed: " + tmp.u8string());
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        std::error_code ec;
        fs::remove(tmp, ec);
        throw ModManagerError("Atomic file replace failed for " + path.u8string() + " (Win32 error " + std::to_string(err) + ")");
    }
}

void atomic_write_text(const fs::path& path, const std::string& text) {
    std::vector<uint8_t> bytes(text.begin(), text.end());
    atomic_write_bytes(path, bytes);
}

void safe_copy_tree(const fs::path& src, const fs::path& dst) {
    fs::create_directories(dst);
    for (const auto& entry : fs::recursive_directory_iterator(src)) {
        fs::path rel = fs::relative(entry.path(), src);
        bool skip = false;
        for (const auto& part : rel) {
            if (kIgnoredImportNames.count(to_lower(part.u8string()))) {
                skip = true;
                break;
            }
        }
        if (skip) continue;
        fs::path target = dst / rel;
        if (entry.is_directory()) {
            fs::create_directories(target);
        } else if (entry.is_regular_file()) {
            fs::create_directories(target.parent_path());
            fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing);
        }
    }
}

std::vector<std::string> iter_files_rel(const fs::path& root) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return out;
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        fs::path rel = fs::relative(entry.path(), root, ec);
        bool skip = false;
        for (const auto& part : rel) {
            if (kIgnoredImportNames.count(to_lower(part.u8string()))) {
                skip = true;
                break;
            }
        }
        if (skip) continue;
        out.push_back(norm_rel(rel.u8string()));
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool has_extension_in(const std::string& rel, const std::unordered_set<std::string>& exts) {
    std::string ext = to_lower(fs::u8path(rel).extension().u8string());
    return exts.count(ext) > 0;
}

bool is_functional_mod_file(const std::string& rel) {
    static const std::unordered_set<std::string> kExts = {
        ".dll", ".exe", ".ini", ".cfg", ".asi", ".flatdata", ".cfgpack", ".textpack", ".addpack"
    };
    std::string low = to_lower(rel);
    if (low.rfind("data/", 0) == 0) return true;
    return has_extension_in(low, kExts);
}

void extract_zip_safely(const fs::path& zip_path, const fs::path& target_dir) {
    mz_zip_archive zip = {};
    std::vector<uint8_t> zip_bytes = read_file_bytes(zip_path);
    if (zip_bytes.empty() || !mz_zip_reader_init_mem(&zip, zip_bytes.data(), zip_bytes.size(), 0)) {
        throw ModManagerError("Not a valid ZIP / .gt3ext / .gt2extension archive: " + zip_path.filename().u8string());
    }

    struct ZipGuard {
        mz_zip_archive* z;
        ~ZipGuard() { mz_zip_reader_end(z); }
    } guard{&zip};

    fs::create_directories(target_dir);
    fs::path canonical_root = fs::weakly_canonical(target_dir);
    std::wstring root_prefix = canonical_root.wstring();
    if (!root_prefix.empty() && root_prefix.back() != L'\\') root_prefix.push_back(L'\\');

    mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st = {};
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
        if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;

        std::string norm = norm_rel(st.m_filename);
        if (norm.empty()) continue;

        fs::path dest = fs::weakly_canonical(target_dir / fs::u8path(norm));
        std::wstring dest_w = dest.wstring();
        if (dest_w.size() < root_prefix.size() ||
            _wcsnicmp(dest_w.c_str(), root_prefix.c_str(), root_prefix.size()) != 0) {
            throw ModManagerError(std::string("Blocked unsafe archive path: ") + st.m_filename);
        }

        fs::create_directories(dest.parent_path());
        size_t out_size = 0;
        void* buf = mz_zip_reader_extract_to_heap(&zip, i, &out_size, 0);
        if (!buf) {
            throw ModManagerError(std::string("Failed extracting archive entry: ") + st.m_filename);
        }
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        if (out && out_size > 0) {
            out.write(static_cast<const char*>(buf), static_cast<std::streamsize>(out_size));
        }
        mz_free(buf);
        if (!out) {
            throw ModManagerError("Failed writing extracted file: " + dest.u8string());
        }
    }
}

struct TempDirGuard {
    fs::path path;
    TempDirGuard() {
        wchar_t tmp_base[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp_base);
        auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::path(tmp_base) / (L"gtmf_mm_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(ticks));
        fs::create_directories(path);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct ClassifiedPackage {
    std::string kind; // "addon" | "dll" | "hybrid"
    std::string suggested_id;
    std::string addon_folder_hint;
    std::string name;
    std::string authors;
    std::string version;
    fs::path addon_src; // empty if no addon
    std::unordered_map<std::string, fs::path> root_files_map;
};

ClassifiedPackage classify_extracted_tree(const fs::path& root, const std::string& default_name) {
    fs::path cur = root;
    for (int depth = 0; depth < 3; ++depth) {
        std::vector<fs::path> entries;
        for (const auto& e : fs::directory_iterator(cur)) {
            if (!kIgnoredImportNames.count(to_lower(e.path().filename().u8string()))) {
                entries.push_back(e.path());
            }
        }
        if (entries.size() == 1 && fs::is_directory(entries[0])) {
            std::string only = to_lower(entries[0].filename().u8string());
            if (only != "data" && only != "shared" && only != "loc_eng" && only != "loc_rus" && only != "loc_pol") {
                cur = entries[0];
                if (only == "core") break; // standard .gt3ext / .gt2extension wrapper
                continue;
            }
        }
        break;
    }

    ClassifiedPackage res;
    res.addon_folder_hint = slugify(default_name, "custom_mod");
    azcf::AddonDescMeta meta;

    bool has_desc = fs::is_regular_file(cur / "desc.addpack");
    bool has_shared_packed = fs::is_directory(cur / "shared" / "packed_data");
    if (!has_shared_packed && fs::is_directory(cur / "shared")) {
        for (const auto& e : fs::recursive_directory_iterator(cur / "shared")) {
            if (e.is_regular_file() && to_lower(e.path().extension().u8string()) == ".flatdata") {
                has_shared_packed = true;
                break;
            }
        }
    }

    if (has_desc || has_shared_packed) {
        res.kind = "addon";
        res.addon_src = cur;
        if (has_desc) {
            meta = azcf::read_desc_addpack(cur / "desc.addpack");
            if (!meta.path_id.empty()) {
                res.addon_folder_hint = slugify(meta.path_id, res.addon_folder_hint);
            }
        }
        if (res.addon_folder_hint == "core" || res.addon_folder_hint == "mod" ||
            res.addon_folder_hint == "staged" || res.addon_folder_hint == "out" || res.addon_folder_hint == "build") {
            res.addon_folder_hint = slugify(default_name, "custom_mod");
        }
        res.suggested_id = res.addon_folder_hint;
        res.name = meta.name_utf8.empty() ? default_name : meta.name_utf8;
        res.authors = meta.authors_utf8;
        res.version = meta.version;
        return res;
    }

    // Check data/addons/<x> inside game-root-shaped archive
    fs::path data_addons = cur / "data" / "addons";
    std::string addon_rel_prefix;
    if (fs::is_directory(data_addons)) {
        std::vector<fs::path> sub_addons;
        for (const auto& e : fs::directory_iterator(data_addons)) {
            if (e.is_directory() && !kOfficialAddonFolders.count(to_lower(e.path().filename().u8string()))) {
                sub_addons.push_back(e.path());
            }
        }
        if (sub_addons.size() == 1) {
            res.addon_src = sub_addons[0];
            std::string fname = res.addon_src.filename().u8string();
            res.addon_folder_hint = slugify(fname, res.addon_folder_hint);
            addon_rel_prefix = to_lower("data/addons/" + fname + "/");
            if (fs::is_regular_file(res.addon_src / "desc.addpack")) {
                meta = azcf::read_desc_addpack(res.addon_src / "desc.addpack");
            }
        }
    }

    for (const auto& rel : iter_files_rel(cur)) {
        std::string low = to_lower(rel);
        if (!addon_rel_prefix.empty() && low.rfind(addon_rel_prefix, 0) == 0) continue;
        if (low == "data/paths.cfgpack") continue;
        res.root_files_map[rel] = cur / fs::u8path(rel);
    }

    if (!res.addon_src.empty() && !res.root_files_map.empty()) {
        bool any_func = false;
        for (const auto& [rel, _] : res.root_files_map) {
            if (is_functional_mod_file(rel)) { any_func = true; break; }
        }
        if (!any_func) res.root_files_map.clear();
    }

    if (!res.addon_src.empty() && !res.root_files_map.empty()) {
        res.kind = "hybrid";
    } else if (!res.addon_src.empty()) {
        res.kind = "addon";
    } else if (!res.root_files_map.empty()) {
        bool any_valid = false;
        for (const auto& [rel, _] : res.root_files_map) {
            if (is_functional_mod_file(rel)) { any_valid = true; break; }
        }
        if (!any_valid) {
            throw ModManagerError(
                "Could not find Graviteam mod files (desc.addpack, .flatdata, .dll, or data/ overrides) in the selected package."
            );
        }
        res.kind = "dll";
    } else {
        throw ModManagerError("Selected archive or folder is empty.");
    }

    std::string display = meta.name_utf8.empty() ? default_name : meta.name_utf8;
    std::unordered_set<std::string> lower_keys;
    for (const auto& [rel, _] : res.root_files_map) lower_keys.insert(to_lower(rel));
    if (res.kind == "dll" && lower_keys.count("dinput8.dll") && lower_keys.count("gtmf_coop_bridge.exe")) {
        display = "GTMF 2-Player Co-op Mod";
        res.addon_folder_hint = "gtmf_coop";
    } else if (res.kind == "dll" && lower_keys.count("winmm.dll") && lower_keys.count("gtmf_trench.ini")) {
        display = "GTMF Trench Digging Mod";
        res.addon_folder_hint = "gtmf_trench_dig";
    }

    res.name = display;
    res.authors = meta.authors_utf8;
    res.version = meta.version;
    res.suggested_id = slugify(!res.addon_src.empty() ? res.addon_folder_hint : display, "mod");
    return res;
}

json mod_to_json(const ModRecord& m) {
    return json{
        {"id", m.id},
        {"name", m.name},
        {"kind", m.kind},
        {"enabled", m.enabled},
        {"addon_folder", m.addon_folder},
        {"authors", m.authors},
        {"version", m.version},
        {"root_files", m.root_files},
        {"deployed_root_files", m.deployed_root_files},
        {"backed_up_vanilla_files", m.backed_up_vanilla_files},
        {"added_at", m.added_at},
        {"source_note", m.source_note},
    };
}

ModRecord mod_from_json(const json& j) {
    ModRecord m;
    m.id = j.at("id").get<std::string>();
    m.name = j.value("name", m.id);
    m.kind = j.value("kind", "addon");
    m.enabled = j.value("enabled", false);
    m.addon_folder = j.value("addon_folder", "");
    m.authors = j.value("authors", "");
    m.version = j.value("version", "");
    m.root_files = j.value("root_files", std::vector<std::string>{});
    m.deployed_root_files = j.value("deployed_root_files", std::vector<std::string>{});
    m.backed_up_vanilla_files = j.value("backed_up_vanilla_files", std::vector<std::string>{});
    m.added_at = j.value("added_at", "");
    m.source_note = j.value("source_note", "");
    return m;
}

} // namespace

ModManager::ModManager(const fs::path& game_dir, const fs::path& store_dir, ProcessChecker proc_checker)
    : game_dir_(fs::weakly_canonical(game_dir)),
      store_dir_(fs::weakly_canonical(store_dir)),
      state_path_(store_dir_ / "state.json"),
      proc_checker_(proc_checker ? std::move(proc_checker) : ProcessChecker(proc::get_running_game_processes)) {
    validate_game_dir();
    ensure_store_dirs();
    load_state();
    ensure_vanilla_paths_backup();
}

void ModManager::validate_game_dir() const {
    std::error_code ec;
    if (!fs::is_regular_file(paths_cfgpack(), ec)) {
        throw ModManagerError(
            "Not a valid Graviteam Tactics installation (missing data/paths.cfgpack): " + game_dir_.u8string()
        );
    }
}

void ModManager::ensure_store_dirs() const {
    fs::create_directories(mods_dir());
    fs::create_directories(backups_dir());
    fs::create_directories(vanilla_files_dir());
}

void ModManager::ensure_vanilla_paths_backup() const {
    if (fs::is_regular_file(vanilla_paths_backup())) {
        // Verify integrity
        azcf::parse_azcf(read_file_bytes(vanilla_paths_backup()));
        return;
    }

    // Prefer pristine backup from tiger2_mod if available & pure vanilla
    fs::path candidate = game_dir_ / "tiger2_mod" / "backup" / "paths.cfgpack.orig";
    if (fs::is_regular_file(candidate)) {
        try {
            auto raw = read_file_bytes(candidate);
            auto doc = azcf::parse_azcf(raw);
            auto rows = azcf::get_objman_rows(doc);
            bool all_vanilla = true;
            for (const auto& [_, prio] : rows) {
                if (prio > 4u) { all_vanilla = false; break; }
            }
            if (all_vanilla) {
                atomic_write_bytes(vanilla_paths_backup(), raw);
                return;
            }
        } catch (...) {}
    }

    // Derive clean vanilla baseline by stripping custom priority >= 5 addon entries
    auto doc = azcf::parse_azcf(read_file_bytes(paths_cfgpack()));
    auto rows = azcf::get_objman_rows(doc);
    std::vector<std::pair<std::string, uint32_t>> clean;
    for (const auto& [rel_path, prio] : rows) {
        std::string norm = to_lower(rel_path);
        std::replace(norm.begin(), norm.end(), '/', '\\');
        if (norm.rfind("data\\addons\\", 0) == 0 && prio >= 5u) {
            std::string folder = norm.substr(12);
            if (!kOfficialAddonFolders.count(folder)) continue;
        }
        clean.emplace_back(rel_path, prio);
    }
    azcf::set_objman_rows(doc, clean);
    auto rebuilt = azcf::write_azcf(doc);
    azcf::parse_azcf(rebuilt); // verify before storing
    atomic_write_bytes(vanilla_paths_backup(), rebuilt);
}

void ModManager::load_state() {
    mods_.clear();
    presets_.clear();
    if (!fs::is_regular_file(state_path_)) return;
    try {
        std::ifstream f(state_path_);
        json j = json::parse(f);
        if (j.contains("mods") && j["mods"].is_array()) {
            for (const auto& item : j["mods"]) {
                mods_.push_back(mod_from_json(item));
            }
        }
        if (j.contains("presets") && j["presets"].is_array()) {
            for (const auto& p : j["presets"]) {
                PresetRecord pr;
                pr.name = p.value("name", "");
                pr.enabled_ids = p.value("enabled_ids", std::vector<std::string>{});
                if (!pr.name.empty()) presets_.push_back(std::move(pr));
            }
        }
    } catch (const std::exception& ex) {
        throw ModManagerError("Failed to read state.json: " + std::string(ex.what()));
    }
}

void ModManager::save_state() const {
    json j_mods = json::array();
    for (const auto& m : mods_) j_mods.push_back(mod_to_json(m));
    json j_presets = json::array();
    for (const auto& p : presets_) {
        j_presets.push_back(json{{"name", p.name}, {"enabled_ids", p.enabled_ids}});
    }
    json root = {
        {"schema_version", 2},
        {"updated_at", now_iso()},
        {"mods", j_mods},
        {"presets", j_presets},
    };
    atomic_write_text(state_path_, root.dump(2));
}

void ModManager::require_game_closed() const {
    auto running = get_running_processes();
    if (!running.empty()) {
        std::string list;
        for (size_t i = 0; i < running.size(); ++i) {
            if (i) list += ", ";
            list += running[i];
        }
        throw GameRunningError("Close Graviteam Tactics first (" + list + " is running) before changing mods.");
    }
}

std::vector<std::string> ModManager::get_running_processes() const {
    return proc_checker_ ? proc_checker_() : std::vector<std::string>{};
}

const ModRecord& ModManager::get_mod(const std::string& mod_id) const {
    for (const auto& m : mods_) {
        if (m.id == mod_id) return m;
    }
    throw ModManagerError("Mod not found: " + mod_id);
}

ModRecord& ModManager::get_mod_mut(const std::string& mod_id) {
    for (auto& m : mods_) {
        if (m.id == mod_id) return m;
    }
    throw ModManagerError("Mod not found: " + mod_id);
}

std::vector<std::pair<std::string, uint32_t>> ModManager::get_registered_addon_paths() const {
    auto doc = azcf::parse_azcf(read_file_bytes(paths_cfgpack()));
    return azcf::get_objman_rows(doc);
}

std::string ModManager::check_mod_health(const ModRecord& mod) const {
    if (!mod.enabled) return "disabled";
    std::error_code ec;

    if (mod.kind == "addon" || mod.kind == "hybrid") {
        if (mod.addon_folder.empty() || !fs::is_directory(addons_dir() / fs::u8path(mod.addon_folder), ec)) {
            return "missing_files";
        }
        std::string expected = to_lower("data\\addons\\" + mod.addon_folder);
        bool found = false;
        for (const auto& [p, _] : get_registered_addon_paths()) {
            std::string norm = to_lower(p);
            std::replace(norm.begin(), norm.end(), '/', '\\');
            if (norm == expected) { found = true; break; }
        }
        if (!found) return "not_in_paths";
    }

    if (mod.kind == "dll" || mod.kind == "hybrid") {
        const auto& expected = mod.deployed_root_files.empty() ? mod.root_files : mod.deployed_root_files;
        for (const auto& rel : expected) {
            if (!fs::is_regular_file(game_dir_ / fs::u8path(rel), ec)) return "missing_files";
        }
    }

    return "ok";
}

std::vector<DetectedMod> ModManager::scan_unmanaged_mods() const {
    std::vector<DetectedMod> detected;
    std::unordered_set<std::string> tracked_addons;
    std::unordered_set<std::string> tracked_ids;
    std::unordered_set<std::string> claimed_root;

    for (const auto& m : mods_) {
        tracked_ids.insert(to_lower(m.id));
        if (!m.addon_folder.empty()) tracked_addons.insert(to_lower(m.addon_folder));
        if (m.enabled) {
            for (const auto& f : m.deployed_root_files) claimed_root.insert(to_lower(f));
        }
    }

    // 1. Scan data/addons/
    std::error_code ec;
    if (fs::is_directory(addons_dir(), ec)) {
        std::vector<fs::path> children;
        for (const auto& e : fs::directory_iterator(addons_dir(), ec)) {
            if (e.is_directory(ec)) children.push_back(e.path());
        }
        std::sort(children.begin(), children.end());

        for (const auto& child : children) {
            std::string cname = child.filename().u8string();
            std::string lname = to_lower(cname);
            if (kOfficialAddonFolders.count(lname) || tracked_addons.count(lname)) continue;

            fs::path desc_file = child / "desc.addpack";
            azcf::AddonDescMeta meta;
            bool has_desc = fs::is_regular_file(desc_file, ec);
            if (has_desc) meta = azcf::read_desc_addpack(desc_file);
            if (meta.is_official) continue;
            if (!has_desc && !fs::is_directory(child / "shared", ec)) continue;

            std::string id = slugify(cname, "addon");
            if (tracked_ids.count(id)) continue;

            DetectedMod d;
            d.suggested_id = id;
            d.name = meta.name_utf8.empty() ? cname : meta.name_utf8;
            d.kind = "addon";
            d.addon_folder = cname;
            d.authors = meta.authors_utf8;
            d.version = meta.version;
            d.detail = "data/addons/" + cname;
            detected.push_back(std::move(d));
        }
    }

    // 2. GTMF Co-op bundle (dinput8.dll + gtmf_coop_bridge.exe [+ gtmf_coop.ini])
    if (fs::is_regular_file(game_dir_ / "dinput8.dll", ec) &&
        fs::is_regular_file(game_dir_ / "gtmf_coop_bridge.exe", ec) &&
        !claimed_root.count("dinput8.dll") && !tracked_ids.count("gtmf_coop")) {
        std::vector<std::string> files = {"dinput8.dll", "gtmf_coop_bridge.exe"};
        if (fs::is_regular_file(game_dir_ / "gtmf_coop.ini", ec)) files.push_back("gtmf_coop.ini");
        for (const auto& f : files) claimed_root.insert(to_lower(f));
        DetectedMod d;
        d.suggested_id = "gtmf_coop";
        d.name = "GTMF 2-Player Co-op Mod";
        d.kind = "dll";
        d.root_files = files;
        d.authors = "Custom Mod";
        for (size_t i = 0; i < files.size(); ++i) {
            if (i) d.detail += ", ";
            d.detail += files[i];
        }
        detected.push_back(std::move(d));
    }

    // 3. GTMF Trench Digging bundle (winmm.dll + gtmf_trench.ini)
    if (fs::is_regular_file(game_dir_ / "winmm.dll", ec) &&
        fs::is_regular_file(game_dir_ / "gtmf_trench.ini", ec) &&
        !claimed_root.count("winmm.dll") && !tracked_ids.count("gtmf_trench_dig")) {
        std::vector<std::string> files = {"winmm.dll", "gtmf_trench.ini"};
        for (const auto& f : files) claimed_root.insert(to_lower(f));
        DetectedMod d;
        d.suggested_id = "gtmf_trench_dig";
        d.name = "GTMF Trench Digging Mod";
        d.kind = "dll";
        d.root_files = files;
        d.authors = "Custom Mod";
        d.detail = "winmm.dll, gtmf_trench.ini";
        detected.push_back(std::move(d));
    }

    // 4. Generic proxy DLLs in game root
    for (const auto& dll : kKnownProxyDlls) {
        if (claimed_root.count(dll)) continue;
        fs::path dll_path = game_dir_ / fs::u8path(dll);
        if (!fs::is_regular_file(dll_path, ec)) continue;
        std::string stem = to_lower(dll_path.stem().u8string());
        std::string id = slugify("dll_" + stem, "dll_mod");
        if (tracked_ids.count(id)) continue;

        std::vector<std::string> files = {dll};
        std::string ini_name = stem + ".ini";
        if (fs::is_regular_file(game_dir_ / fs::u8path(ini_name), ec) && !claimed_root.count(ini_name)) {
            files.push_back(ini_name);
        }
        for (const auto& f : files) claimed_root.insert(to_lower(f));

        DetectedMod d;
        d.suggested_id = id;
        d.name = dll + " Native Mod";
        d.kind = "dll";
        d.root_files = files;
        for (size_t i = 0; i < files.size(); ++i) {
            if (i) d.detail += ", ";
            d.detail += files[i];
        }
        detected.push_back(std::move(d));
    }

    return detected;
}

ModRecord ModManager::adopt_detected_mod(const DetectedMod& detected) {
    std::string id = unique_id(detected.suggested_id);
    fs::path stage = mod_stage_dir(id);
    std::error_code ec;
    if (fs::exists(stage, ec)) fs::remove_all(stage);
    fs::create_directories(stage);

    try {
        std::vector<std::string> deployed_root;
        if (detected.kind == "addon" || detected.kind == "hybrid") {
            fs::path src_addon = addons_dir() / fs::u8path(detected.addon_folder);
            if (!fs::is_directory(src_addon)) {
                throw ModManagerError("Addon folder no longer exists: " + src_addon.u8string());
            }
            safe_copy_tree(src_addon, stage / "addon");
        }
        if (detected.kind == "dll" || detected.kind == "hybrid") {
            fs::path root_stage = stage / "root";
            fs::create_directories(root_stage);
            for (const auto& rel : detected.root_files) {
                std::string norm = norm_rel(rel);
                fs::path src_file = game_dir_ / fs::u8path(norm);
                if (!fs::is_regular_file(src_file)) {
                    throw ModManagerError("Expected file no longer exists: " + norm);
                }
                fs::path dst_file = root_stage / fs::u8path(norm);
                fs::create_directories(dst_file.parent_path());
                fs::copy_file(src_file, dst_file, fs::copy_options::overwrite_existing);
                deployed_root.push_back(norm);
            }
        }

        ModRecord rec;
        rec.id = id;
        rec.name = detected.name;
        rec.kind = detected.kind;
        rec.enabled = true;
        rec.addon_folder = detected.addon_folder;
        rec.authors = detected.authors;
        rec.version = detected.version;
        rec.root_files = deployed_root;
        rec.deployed_root_files = deployed_root;
        rec.added_at = now_iso();
        rec.source_note = "Adopted from existing install";
        mods_.push_back(rec);
        save_state();
        return rec;
    } catch (...) {
        fs::remove_all(stage, ec);
        throw;
    }
}

std::vector<ModRecord> ModManager::adopt_all_detected() {
    auto items = scan_unmanaged_mods();
    std::vector<ModRecord> out;
    for (const auto& d : items) {
        out.push_back(adopt_detected_mod(d));
    }
    return out;
}

std::string ModManager::unique_id(const std::string& base) const {
    std::string slug = slugify(base, "mod");
    std::unordered_set<std::string> existing;
    for (const auto& m : mods_) existing.insert(to_lower(m.id));
    if (!existing.count(slug)) return slug;
    for (int n = 2;; ++n) {
        std::string cand = slug + "_" + std::to_string(n);
        if (!existing.count(cand)) return cand;
    }
}

std::string ModManager::unique_addon_folder(const std::string& base, const std::string& ignore_mod_id) const {
    std::string slug = slugify(base, "custom_mod");
    std::unordered_set<std::string> used = kOfficialAddonFolders;
    for (const auto& m : mods_) {
        if (m.id != ignore_mod_id && !m.addon_folder.empty()) {
            used.insert(to_lower(m.addon_folder));
        }
    }
    if (!used.count(slug)) return slug;
    for (int n = 2;; ++n) {
        std::string cand = slug + "_" + std::to_string(n);
        if (!used.count(cand)) return cand;
    }
}

ModRecord ModManager::import_mod(const fs::path& source_path, bool enable_after) {
    fs::path src = fs::weakly_canonical(source_path);
    std::error_code ec;
    if (!fs::exists(src, ec)) {
        throw ModManagerError("Source path does not exist: " + src.u8string());
    }

    TempDirGuard tmp;
    std::string default_name;
    if (fs::is_regular_file(src, ec)) {
        extract_zip_safely(src, tmp.path);
        default_name = src.stem().u8string();
    } else if (fs::is_directory(src, ec)) {
        safe_copy_tree(src, tmp.path);
        default_name = src.filename().u8string();
    } else {
        throw ModManagerError("Unsupported source: " + src.u8string());
    }

    auto cls = classify_extracted_tree(tmp.path, default_name);
    std::string id = unique_id(cls.suggested_id);
    fs::path stage = mod_stage_dir(id);
    if (fs::exists(stage, ec)) fs::remove_all(stage);
    fs::create_directories(stage);

    try {
        std::string addon_folder;
        if (!cls.addon_src.empty()) {
            addon_folder = unique_addon_folder(cls.addon_folder_hint);
            safe_copy_tree(cls.addon_src, stage / "addon");
        }

        std::vector<std::string> root_files;
        if (!cls.root_files_map.empty()) {
            fs::path root_stage = stage / "root";
            fs::create_directories(root_stage);
            std::vector<std::string> keys;
            keys.reserve(cls.root_files_map.size());
            for (const auto& [k, _] : cls.root_files_map) keys.push_back(k);
            std::sort(keys.begin(), keys.end());
            for (const auto& rel : keys) {
                std::string norm = norm_rel(rel);
                if (to_lower(norm) == "data/paths.cfgpack") continue;
                fs::path dst = root_stage / fs::u8path(norm);
                fs::create_directories(dst.parent_path());
                fs::copy_file(cls.root_files_map.at(rel), dst, fs::copy_options::overwrite_existing);
                root_files.push_back(norm);
            }
        }

        std::string kind = cls.kind;
        if (kind == "hybrid" && root_files.empty()) kind = "addon";
        if (kind == "dll" && root_files.empty()) {
            throw ModManagerError("No deployable mod files were found in this package.");
        }

        ModRecord rec;
        rec.id = id;
        rec.name = cls.name;
        rec.kind = kind;
        rec.enabled = false;
        rec.addon_folder = addon_folder;
        rec.authors = cls.authors;
        rec.version = cls.version;
        rec.root_files = root_files;
        rec.added_at = now_iso();
        rec.source_note = src.filename().u8string();
        mods_.push_back(rec);
        save_state();

        if (enable_after) {
            return enable_mod(rec.id);
        }
        return rec;
    } catch (...) {
        fs::remove_all(stage, ec);
        throw;
    }
}

void ModManager::check_root_collisions(const std::string& mod_id, const std::vector<std::string>& files) const {
    std::unordered_map<std::string, std::string> wanted;
    for (const auto& f : files) wanted[to_lower(f)] = f;
    for (const auto& other : mods_) {
        if (other.id == mod_id || !other.enabled) continue;
        const auto& owned = other.deployed_root_files.empty() ? other.root_files : other.deployed_root_files;
        for (const auto& rel : owned) {
            auto it = wanted.find(to_lower(rel));
            if (it != wanted.end()) {
                throw FileCollisionError(
                    "Conflict on '" + it->second + "': already used by enabled mod '" + other.name +
                    "'. Disable '" + other.name + "' first."
                );
            }
        }
    }
}

ModRecord ModManager::enable_mod(const std::string& mod_id) {
    require_game_closed();
    ModRecord& mod = get_mod_mut(mod_id);
    if (mod.enabled && check_mod_health(mod) == "ok") return mod;

    fs::path stage = mod_stage_dir(mod.id);
    if (!fs::is_directory(stage)) {
        throw ModManagerError("Staged files missing for '" + mod.name + "'.");
    }

    std::vector<std::string> files_to_deploy;
    if (mod.kind == "dll" || mod.kind == "hybrid") {
        files_to_deploy = iter_files_rel(stage / "root");
        check_root_collisions(mod.id, files_to_deploy);
    }

    if (mod.kind == "addon" || mod.kind == "hybrid") {
        if (mod.addon_folder.empty() || kOfficialAddonFolders.count(to_lower(mod.addon_folder))) {
            throw ModManagerError("Refusing to write to protected official addon folder: " + mod.addon_folder);
        }
        if (!fs::is_directory(stage / "addon")) {
            throw ModManagerError("Staged addon files missing for '" + mod.name + "'.");
        }
    }

    std::vector<std::string> copied_root;
    std::vector<std::string> backed_up = mod.backed_up_vanilla_files;
    bool addon_deployed = false;

    try {
        if (mod.kind == "addon" || mod.kind == "hybrid") {
            fs::path dst_addon = addons_dir() / fs::u8path(mod.addon_folder);
            if (fs::exists(dst_addon)) fs::remove_all(dst_addon);
            safe_copy_tree(stage / "addon", dst_addon);
            addon_deployed = true;
        }

        if (!files_to_deploy.empty()) {
            fs::path root_stage = stage / "root";
            std::unordered_set<std::string> already_deployed(mod.deployed_root_files.begin(), mod.deployed_root_files.end());
            std::unordered_set<std::string> backed_set(backed_up.begin(), backed_up.end());
            for (const auto& rel : files_to_deploy) {
                fs::path dst = game_dir_ / fs::u8path(rel);
                if (fs::exists(dst) && !already_deployed.count(rel)) {
                    if (!backed_set.count(rel)) {
                        fs::path backup_dst = vanilla_files_dir() / fs::u8path(rel);
                        if (!fs::exists(backup_dst)) {
                            fs::create_directories(backup_dst.parent_path());
                            fs::copy_file(dst, backup_dst, fs::copy_options::overwrite_existing);
                        }
                        backed_up.push_back(rel);
                        backed_set.insert(rel);
                    }
                }
                fs::create_directories(dst.parent_path());
                fs::copy_file(root_stage / fs::u8path(rel), dst, fs::copy_options::overwrite_existing);
                copied_root.push_back(rel);
            }
        }

        mod.enabled = true;
        mod.root_files = files_to_deploy;
        mod.deployed_root_files = copied_root;
        mod.backed_up_vanilla_files = backed_up;
        if (mod.kind == "addon" || mod.kind == "hybrid") {
            rebuild_paths_cfgpack();
        }
        save_state();
        return mod;
    } catch (...) {
        std::error_code ec;
        std::unordered_set<std::string> backed_set(backed_up.begin(), backed_up.end());
        for (auto it = copied_root.rbegin(); it != copied_root.rend(); ++it) {
            fs::path dst = game_dir_ / fs::u8path(*it);
            fs::path bsrc = vanilla_files_dir() / fs::u8path(*it);
            if (backed_set.count(*it) && fs::is_regular_file(bsrc, ec)) {
                fs::copy_file(bsrc, dst, fs::copy_options::overwrite_existing, ec);
            } else if (fs::is_regular_file(dst, ec) && !kProtectedRootFiles.count(to_lower(*it))) {
                fs::remove(dst, ec);
            }
        }
        if (addon_deployed && !mod.addon_folder.empty()) {
            fs::remove_all(addons_dir() / fs::u8path(mod.addon_folder), ec);
        }
        mod.enabled = false;
        save_state();
        throw;
    }
}

ModRecord ModManager::disable_mod(const std::string& mod_id) {
    require_game_closed();
    ModRecord& mod = get_mod_mut(mod_id);
    if (!mod.enabled) return mod;

    fs::path stage = mod_stage_dir(mod.id);
    std::error_code ec;

    if (mod.kind == "dll" || mod.kind == "hybrid") {
        fs::path root_stage = stage / "root";
        auto files = mod.deployed_root_files.empty() ? mod.root_files : mod.deployed_root_files;
        std::unordered_set<std::string> backed_set(mod.backed_up_vanilla_files.begin(), mod.backed_up_vanilla_files.end());

        for (const auto& rel : files) {
            fs::path live = game_dir_ / fs::u8path(rel);
            if (fs::is_regular_file(live, ec)) {
                // Sync modified user config back to staging before removing
                if (has_extension_in(rel, kUserConfigExts) && fs::is_directory(root_stage, ec)) {
                    fs::path stg = root_stage / fs::u8path(rel);
                    fs::create_directories(stg.parent_path(), ec);
                    fs::copy_file(live, stg, fs::copy_options::overwrite_existing, ec);
                }

                fs::path bsrc = vanilla_files_dir() / fs::u8path(rel);
                if (backed_set.count(rel) && fs::is_regular_file(bsrc, ec)) {
                    fs::copy_file(bsrc, live, fs::copy_options::overwrite_existing);
                    fs::remove(bsrc, ec);
                } else if (!kProtectedRootFiles.count(to_lower(rel))) {
                    fs::remove(live);
                    prune_empty_parents(live.parent_path());
                }
            }
        }
    }

    if ((mod.kind == "addon" || mod.kind == "hybrid") && !mod.addon_folder.empty()) {
        if (!kOfficialAddonFolders.count(to_lower(mod.addon_folder))) {
            fs::path dst_addon = addons_dir() / fs::u8path(mod.addon_folder);
            if (fs::is_directory(dst_addon, ec)) fs::remove_all(dst_addon);
        }
    }

    mod.enabled = false;
    mod.deployed_root_files.clear();
    mod.backed_up_vanilla_files.clear();
    if (mod.kind == "addon" || mod.kind == "hybrid") {
        rebuild_paths_cfgpack();
    }
    save_state();
    return mod;
}

ModRecord ModManager::toggle_mod(const std::string& mod_id) {
    const auto& mod = get_mod(mod_id);
    return mod.enabled ? disable_mod(mod_id) : enable_mod(mod_id);
}

ModRecord ModManager::repair_mod(const std::string& mod_id) {
    require_game_closed();
    const auto& mod = get_mod(mod_id);
    if (!mod.enabled) return mod;
    return enable_mod(mod_id);
}

void ModManager::remove_mod(const std::string& mod_id) {
    require_game_closed();
    if (get_mod(mod_id).enabled) {
        disable_mod(mod_id);
    }
    std::error_code ec;
    fs::remove_all(mod_stage_dir(mod_id), ec);
    mods_.erase(std::remove_if(mods_.begin(), mods_.end(), [&](const ModRecord& m) { return m.id == mod_id; }), mods_.end());
    save_state();
}

bool ModManager::move_mod(const std::string& mod_id, int delta) {
    require_game_closed();
    int idx = -1;
    for (size_t i = 0; i < mods_.size(); ++i) {
        if (mods_[i].id == mod_id) { idx = static_cast<int>(i); break; }
    }
    if (idx < 0) throw ModManagerError("Mod not found: " + mod_id);
    int target = idx + delta;
    if (target < 0 || target >= static_cast<int>(mods_.size())) return false;
    std::swap(mods_[idx], mods_[target]);
    if (mods_[target].enabled && (mods_[target].kind == "addon" || mods_[target].kind == "hybrid")) {
        rebuild_paths_cfgpack();
    }
    save_state();
    return true;
}

int ModManager::disable_all_mods() {
    require_game_closed();
    int count = 0;
    std::vector<std::string> ids;
    for (const auto& m : mods_) {
        if (m.enabled) ids.push_back(m.id);
    }
    for (const auto& id : ids) {
        disable_mod(id);
        ++count;
    }
    // Always restore clean vanilla paths.cfgpack even if no addons were tracked
    rebuild_paths_cfgpack();
    return count;
}

void ModManager::save_preset(const std::string& name) {
    std::string trimmed = name;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
    if (trimmed.empty()) throw ModManagerError("Preset name cannot be empty.");

    PresetRecord pr;
    pr.name = trimmed;
    for (const auto& m : mods_) {
        if (m.enabled) pr.enabled_ids.push_back(m.id);
    }

    for (auto& existing : presets_) {
        if (to_lower(existing.name) == to_lower(trimmed)) {
            existing = std::move(pr);
            save_state();
            return;
        }
    }
    presets_.push_back(std::move(pr));
    save_state();
}

void ModManager::apply_preset(const std::string& name) {
    require_game_closed();
    const PresetRecord* found = nullptr;
    for (const auto& p : presets_) {
        if (to_lower(p.name) == to_lower(name)) { found = &p; break; }
    }
    if (!found) throw ModManagerError("Preset not found: " + name);

    std::unordered_set<std::string> wanted(found->enabled_ids.begin(), found->enabled_ids.end());

    // 1. Disable everything not in preset (avoids DLL conflicts during swap)
    std::vector<std::string> to_disable;
    for (const auto& m : mods_) {
        if (m.enabled && !wanted.count(m.id)) to_disable.push_back(m.id);
    }
    for (const auto& id : to_disable) disable_mod(id);

    // 2. Reorder mods so preset items sit at the top in exact preset order
    std::vector<ModRecord> reordered;
    std::unordered_set<std::string> placed;
    for (const auto& id : found->enabled_ids) {
        for (const auto& m : mods_) {
            if (m.id == id && placed.insert(id).second) {
                reordered.push_back(m);
                break;
            }
        }
    }
    for (const auto& m : mods_) {
        if (!placed.count(m.id)) reordered.push_back(m);
    }
    mods_ = std::move(reordered);
    save_state();

    // 3. Enable all preset mods that still exist
    for (const auto& id : found->enabled_ids) {
        bool exists = false;
        for (const auto& m : mods_) { if (m.id == id) { exists = true; break; } }
        if (exists) enable_mod(id);
    }
    rebuild_paths_cfgpack();
    save_state();
}

void ModManager::delete_preset(const std::string& name) {
    presets_.erase(
        std::remove_if(presets_.begin(), presets_.end(), [&](const PresetRecord& p) {
            return to_lower(p.name) == to_lower(name);
        }),
        presets_.end()
    );
    save_state();
}

std::unordered_map<std::string, std::vector<AddonConflictInfo>> ModManager::analyze_addon_conflicts() const {
    std::unordered_map<std::string, std::vector<AddonConflictInfo>> result;

    struct ModEntries {
        std::string id;
        std::string name;
        std::set<std::string> keys;
    };

    std::vector<ModEntries> active_addons;
    std::error_code ec;
    for (const auto& m : mods_) {
        if (!m.enabled || (m.kind != "addon" && m.kind != "hybrid") || m.addon_folder.empty()) continue;
        fs::path dir = addons_dir() / fs::u8path(m.addon_folder);
        if (!fs::is_directory(dir, ec)) continue;

        ModEntries me;
        me.id = m.id;
        me.name = m.name;
        for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (to_lower(entry.path().extension().u8string()) != ".flatdata") continue;
            for (const auto& e : azp3::list_flatdata_entries(entry.path())) {
                // Focus on config/text/script overrides that commonly conflict across mods
                if (e.type == "config" || e.type == "text" || e.type == "camp") {
                    me.keys.insert(e.name);
                }
            }
        }
        active_addons.push_back(std::move(me));
    }

    for (size_t i = 0; i < active_addons.size(); ++i) {
        for (size_t j = i + 1; j < active_addons.size(); ++j) {
            std::vector<std::string> shared;
            std::set_intersection(
                active_addons[i].keys.begin(), active_addons[i].keys.end(),
                active_addons[j].keys.begin(), active_addons[j].keys.end(),
                std::back_inserter(shared)
            );
            if (!shared.empty()) {
                // i sits higher than j, so i wins over j
                result[active_addons[i].id].push_back({active_addons[j].id, active_addons[j].name, true, shared});
                result[active_addons[j].id].push_back({active_addons[i].id, active_addons[i].name, false, shared});
            }
        }
    }
    return result;
}

void ModManager::rebuild_paths_cfgpack() {
    ensure_vanilla_paths_backup();
    auto doc = azcf::parse_azcf(read_file_bytes(vanilla_paths_backup()));
    auto base_rows = azcf::get_objman_rows(doc);

    std::vector<const ModRecord*> enabled_addons;
    std::unordered_set<std::string> enabled_paths_lower;
    for (const auto& m : mods_) {
        if (m.enabled && (m.kind == "addon" || m.kind == "hybrid") && !m.addon_folder.empty()) {
            enabled_addons.push_back(&m);
            enabled_paths_lower.insert(to_lower("data\\addons\\" + m.addon_folder));
        }
    }

    std::vector<std::pair<std::string, uint32_t>> new_rows;
    uint32_t total = static_cast<uint32_t>(enabled_addons.size());
    for (uint32_t i = 0; i < total; ++i) {
        uint32_t prio = 5u + (total - 1u - i);
        new_rows.emplace_back("data\\addons\\" + enabled_addons[i]->addon_folder, prio);
    }

    for (const auto& [rel, prio] : base_rows) {
        std::string norm = to_lower(rel);
        std::replace(norm.begin(), norm.end(), '/', '\\');
        if (!enabled_paths_lower.count(norm)) {
            new_rows.emplace_back(rel, prio);
        }
    }

    azcf::set_objman_rows(doc, new_rows);
    auto rebuilt = azcf::write_azcf(doc);

    // Round-trip verify before atomic replace
    auto verified = azcf::parse_azcf(rebuilt);
    if (azcf::get_objman_rows(verified) != new_rows) {
        throw ModManagerError("Internal AZCF verification failed while building data/paths.cfgpack.");
    }

    atomic_write_bytes(paths_cfgpack(), rebuilt);
}

void ModManager::prune_empty_parents(const fs::path& dir) const {
    std::error_code ec;
    fs::path cur = dir;
    while (!cur.empty() && cur != game_dir_) {
        fs::path rel = fs::relative(cur, game_dir_, ec);
        if (ec || rel.empty()) break;
        auto it = rel.begin();
        if (it != rel.end() && std::next(it) == rel.end() &&
            kProtectedTopDirs.count(to_lower(it->u8string()))) {
            break;
        }
        if (!fs::is_empty(cur, ec)) break;
        fs::remove(cur, ec);
        cur = cur.parent_path();
    }
}

} // namespace gtmf
