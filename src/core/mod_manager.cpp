#include "mod_manager.h"
#include "azcf.h"
#include "azcf_merge.h"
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
#include <regex>
#include <sstream>
#include <unordered_set>

namespace gtmf {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct ClassifiedPackage {
    std::string kind; // "addon" | "dll" | "hybrid"
    std::string suggested_id;
    std::string addon_folder_hint;
    std::string name;
    std::string authors;
    std::string version;
    std::string description;
    fs::path addon_src; // empty if no addon
    std::unordered_map<std::string, fs::path> root_files_map;
};

namespace {

const std::unordered_set<std::string> kOfficialAddonFolders = {
    "typhoon", "cold_spr", "rage_bridge", "pivot", "op_victory",
    "predators", "bird_grove", "count_bl", "stal_donets", "don_bend",
    "far_esc", "gops", "trlakes",
};

constexpr const char* kMergedAddonFolder = "_gtmf_merged";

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

// Folders with a fixed place in the game folder. A package's outer wrapper folder can be dropped, these cannot.
const std::unordered_set<std::string> kGameRootDirs = {
    "data", "bin", "docs", "new_updates", "root", "users", "gtmf_plugins", "modkit", "mpmod1",
};

const std::unordered_set<std::string> kNestedPackageExts = {".gt3ext", ".gt2extension"};
const std::unordered_set<std::string> kDocExts = {
    ".txt", ".md", ".pdf", ".rtf", ".doc", ".docx", ".url", ".htm", ".html", ".nfo", ".png", ".jpg", ".jpeg",
};

// Community mods that only work together with another mod, keyed by addon folder
struct KnownRequirement { std::string addon_folder; std::string name; };
const std::unordered_map<std::string, std::vector<KnownRequirement>> kKnownRequirements = {
    {"achtung_panzer_ostfront_mius_database", {{"achtung_panzer_ostfront_mius_configs", "Achtung Panzer Ostfront Mius Configs"}}},
    {"achtung_panzer_ostfront_mius_configs", {{"achtung_panzer_ostfront_mius_database", "Achtung Panzer Ostfront Mius DataBase"}}},
    // "splitter winter helm", a submod of the two above
    {"50fc2213_7067_4345_94d6_03d59597d9d6", {
        {"achtung_panzer_ostfront_mius_configs", "Achtung Panzer Ostfront Mius Configs"},
        {"achtung_panzer_ostfront_mius_database", "Achtung Panzer Ostfront Mius DataBase"},
    }},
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

// Standalone manual-install helpers shipped in release zips (not needed when Mod Manager handles install/uninstall)
bool is_manual_helper_file(const std::string& rel) {
    std::string low = to_lower(rel);
    if (low.find('/') != std::string::npos) return false; // only filter top-level helper files
    if (low == "gtmf_mod.json") return true;
    if (low.rfind("install_", 0) == 0 && (has_extension_in(low, {".exe", ".bat", ".cmd"}))) return true;
    if (low.rfind("uninstall", 0) == 0 && (has_extension_in(low, {".exe", ".bat", ".cmd"}))) return true;
    if (low.rfind("readme", 0) == 0 && has_extension_in(low, {".md", ".txt"})) return true;
    if (low == "license" || low == "license.txt" || low == "license.md") return true;
    return false;
}

void extract_zip_safely(const fs::path& zip_path, const fs::path& target_dir) {
    mz_zip_archive zip = {};
    std::vector<uint8_t> zip_bytes = read_file_bytes(zip_path);
    auto starts_with = [&](std::initializer_list<uint8_t> magic) {
        return zip_bytes.size() >= magic.size() && std::equal(magic.begin(), magic.end(), zip_bytes.begin());
    };
    if (starts_with({'7', 'z', 0xBC, 0xAF}) || starts_with({'R', 'a', 'r', '!'})) {
        throw ModManagerError(
            zip_path.filename().u8string() + " is a .7z / .rar archive, which the Mod Manager can't open. "
            "Extract it first, then add the extracted folder or .gt3ext file."
        );
    }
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

struct ModManifestMeta {
    bool present = false;
    std::string id;
    std::string name;
    std::string author;
    std::string version;
    std::string description;
    std::string kind;
    std::string addon_folder;
};

ModManifestMeta read_mod_manifest(const fs::path& dir) {
    ModManifestMeta meta;
    fs::path mf = dir / "gtmf_mod.json";
    std::error_code ec;
    if (!fs::is_regular_file(mf, ec)) return meta;
    try {
        std::ifstream f(mf);
        json j = json::parse(f);
        if (!j.is_object()) return meta;
        meta.present = true;
        meta.id = j.value("id", "");
        meta.name = j.value("name", "");
        if (j.contains("author") && j["author"].is_string()) meta.author = j["author"].get<std::string>();
        else if (j.contains("authors") && j["authors"].is_string()) meta.author = j["authors"].get<std::string>();
        meta.version = j.value("version", "");
        if (j.contains("description") && j["description"].is_string()) meta.description = j["description"].get<std::string>();
        meta.kind = to_lower(j.value("kind", ""));
        meta.addon_folder = j.value("addon_folder", "");
    } catch (...) {
        // Malformed manifest is non-fatal; fall back to desc.addpack / filename
    }
    return meta;
}

bool is_path_equal_or_inside(const fs::path& candidate, const fs::path& ancestor) {
    std::error_code ec;
    std::wstring c = fs::weakly_canonical(candidate, ec).wstring();
    std::wstring a = fs::weakly_canonical(ancestor, ec).wstring();
    while (!c.empty() && (c.back() == L'\\' || c.back() == L'/')) c.pop_back();
    while (!a.empty() && (a.back() == L'\\' || a.back() == L'/')) a.pop_back();
    if (c.size() < a.size()) return false;
    if (_wcsnicmp(c.c_str(), a.c_str(), a.size()) != 0) return false;
    return c.size() == a.size() || c[a.size()] == L'\\' || c[a.size()] == L'/';
}

bool contains_flatdata(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec) && to_lower(e.path().extension().u8string()) == ".flatdata") return true;
    }
    return false;
}

bool is_addon_root(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / "desc.addpack", ec) || contains_flatdata(dir / "shared");
}

// Steps through outer wrapper folders ("MyMod v1.2/..."), ignoring readmes and pictures beside them
fs::path skip_wrapper_folders(const fs::path& root) {
    fs::path cur = root;
    for (int depth = 0; depth < 4 && !is_addon_root(cur); ++depth) {
        std::vector<fs::path> entries;
        for (const auto& e : fs::directory_iterator(cur)) {
            std::string low = to_lower(e.path().filename().u8string());
            if (kIgnoredImportNames.count(low) || low == "gtmf_mod.json") continue;
            if (e.is_regular_file() && (has_extension_in(low, kDocExts) || is_manual_helper_file(low))) continue;
            entries.push_back(e.path());
        }
        if (entries.size() != 1 || !fs::is_directory(entries[0])) break;
        std::string only = to_lower(entries[0].filename().u8string());
        if (kGameRootDirs.count(only) || only == "shared" || only.rfind("loc_", 0) == 0) break;
        cur = entries[0];
    }
    return cur;
}

// Every addon in the tree, wherever the author put it. Inside data/ only data/addons/<name> counts,
// because data/common and the like are overrides of the game's own files.
void find_addon_roots(const fs::path& dir, std::vector<fs::path>& out, int depth = 0) {
    if (is_addon_root(dir)) {
        out.push_back(dir);
        return;
    }
    if (depth >= 6) return;
    std::vector<fs::path> subs;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.is_directory()) subs.push_back(e.path());
    }
    std::sort(subs.begin(), subs.end());
    for (const auto& sub : subs) {
        std::string low = to_lower(sub.filename().u8string());
        if (kIgnoredImportNames.count(low) || low == "gtmf_plugins" || low == "modkit") continue;
        if (low != "data") {
            find_addon_roots(sub, out, depth + 1);
            continue;
        }
        std::error_code ec;
        if (!fs::is_directory(sub / "addons", ec)) continue;
        std::vector<fs::path> addons;
        for (const auto& e : fs::directory_iterator(sub / "addons")) {
            if (e.is_directory() && !kOfficialAddonFolders.count(to_lower(e.path().filename().u8string()))) addons.push_back(e.path());
        }
        std::sort(addons.begin(), addons.end());
        for (const auto& addon : addons) find_addon_roots(addon, out, depth + 2);
    }
}

// Files that would silently do nothing (or land in the wrong folder) if copied into the game folder as they are
void require_placeable(const std::unordered_map<std::string, fs::path>& files, bool has_manifest) {
    bool placed = has_manifest;
    for (const auto& [rel, _] : files) {
        std::string low = to_lower(rel);
        std::string top = low.substr(0, low.find('/'));
        if (top != "data" && has_extension_in(low, {".flatdata", ".addpack", ".loc_def"})) {
            throw ModManagerError(
                "Found game data ('" + rel + "') but no complete addon around it, so the game would not load it. "
                "Look for a .gt3ext version of this mod, or ask its author for one."
            );
        }
        bool top_level = low.find('/') == std::string::npos;
        if (is_functional_mod_file(rel) && (top_level || (kGameRootDirs.count(top) && top != "mpmod1"))) placed = true;
    }
    if (!placed) {
        throw ModManagerError(
            "Can't tell where this mod's files belong in the game folder. "
            "It probably has its own installer or instructions: check its readme."
        );
    }
}

ClassifiedPackage classify_extracted_tree(const fs::path& root, const std::string& default_name) {
    ModManifestMeta outer_manifest = read_mod_manifest(root);

    fs::path cur = skip_wrapper_folders(root);
    const fs::path base = cur;
    std::vector<fs::path> addon_roots;
    find_addon_roots(cur, addon_roots);
    const bool in_data = addon_roots.size() == 1 && is_path_equal_or_inside(addon_roots[0], cur / "data" / "addons");
    if (addon_roots.size() == 1 && !in_data) cur = addon_roots[0];

    ModManifestMeta manifest = read_mod_manifest(cur);
    if (!manifest.present) manifest = read_mod_manifest(base);
    if (!manifest.present && outer_manifest.present) manifest = outer_manifest;

    auto apply_manifest = [&](ClassifiedPackage& pkg) {
        if (!manifest.present) return;
        if (!manifest.name.empty()) pkg.name = manifest.name;
        if (!manifest.author.empty()) pkg.authors = manifest.author;
        if (!manifest.version.empty()) pkg.version = manifest.version;
        pkg.description = manifest.description;
        if (!manifest.id.empty()) pkg.suggested_id = slugify(manifest.id, pkg.suggested_id);
        if (!manifest.addon_folder.empty() && !pkg.addon_src.empty()) {
            pkg.addon_folder_hint = slugify(manifest.addon_folder, pkg.addon_folder_hint);
        }
    };

    ClassifiedPackage res;
    res.addon_folder_hint = slugify(default_name, "custom_mod");
    azcf::AddonDescMeta meta;

    bool has_desc = fs::is_regular_file(cur / "desc.addpack");
    bool has_shared_packed = fs::is_directory(cur / "shared" / "packed_data") || contains_flatdata(cur / "shared");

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
        // A DLL shipped next to the addon folder belongs to the same mod
        if (cur != base) {
            bool has_dll = false;
            for (const auto& rel : iter_files_rel(base)) {
                fs::path abs_p = base / fs::u8path(rel);
                if (is_path_equal_or_inside(abs_p, cur) || is_manual_helper_file(rel) || has_extension_in(rel, kDocExts)) continue;
                if (has_extension_in(rel, {".dll", ".asi"})) has_dll = true;
                res.root_files_map[rel] = abs_p;
            }
            if (has_dll) {
                require_placeable(res.root_files_map, manifest.present);
                res.kind = "hybrid";
            } else {
                res.root_files_map.clear();
            }
        }
        apply_manifest(res);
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
        if (low == "data/paths.cfgpack" || is_manual_helper_file(low)) continue;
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
                "Could not find Graviteam mod files (desc.addpack, .flatdata, .dll, .asi, or data/ overrides) in the selected package."
            );
        }
        require_placeable(res.root_files_map, manifest.present);
        // Detect universal plugin mods:
        //   1) gtmf_mod.json explicitly declares "kind": "plugin"
        //   2) files live under gtmf_plugins/
        //   3) contains .asi file(s) without a known root proxy DLL
        bool has_proxy_dll = false;
        bool has_asi = false;
        bool all_under_plugins = true;
        for (const auto& [rel, _] : res.root_files_map) {
            std::string low = to_lower(rel);
            if (low.rfind("gtmf_plugins/", 0) != 0) all_under_plugins = false;
            if (has_extension_in(low, {".asi"})) has_asi = true;
            for (const auto& proxy : kKnownProxyDlls) {
                if (low == proxy) has_proxy_dll = true;
            }
        }
        if (manifest.kind == "plugin" || all_under_plugins || (has_asi && !has_proxy_dll)) {
            res.kind = "plugin";
        } else {
            res.kind = "dll";
        }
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
    apply_manifest(res);

    // Normalize plugin files into gtmf_plugins/<suggested_id>/... if not already placed under gtmf_plugins/
    if (res.kind == "plugin") {
        std::unordered_map<std::string, fs::path> normalized;
        for (const auto& [rel, abs_p] : res.root_files_map) {
            std::string low = to_lower(rel);
            if (low.rfind("gtmf_plugins/", 0) == 0) {
                normalized[rel] = abs_p;
            } else {
                normalized["gtmf_plugins/" + res.suggested_id + "/" + rel] = abs_p;
            }
        }
        res.root_files_map = std::move(normalized);
    }
    return res;
}

// Splits an extracted download into the mods it holds: .gt3ext files inside a zip, several addon folders, or just one mod.
// `tree` is the extracted download; `work` receives the contents of nested archives. Both must outlive the result.
std::vector<ClassifiedPackage> classify_package(const fs::path& tree, const fs::path& work, const std::string& default_name) {
    std::vector<ClassifiedPackage> out;
    // A mod shipped both packed and unpacked (VAPOSM) shows up twice with the same addon folder: keep the first
    auto add = [&](ClassifiedPackage pkg) {
        for (const auto& seen : out) {
            if (!pkg.addon_src.empty() && !seen.addon_src.empty() && seen.addon_folder_hint == pkg.addon_folder_hint) return;
        }
        out.push_back(std::move(pkg));
    };

    int n = 0;
    for (const auto& rel : iter_files_rel(tree)) {
        if (!has_extension_in(rel, kNestedPackageExts)) continue;
        fs::path nested = tree / fs::u8path(rel);
        fs::path dir = work / std::to_string(n++);
        extract_zip_safely(nested, dir);
        add(classify_extracted_tree(dir, nested.stem().u8string()));
        fs::remove(nested);
    }

    std::vector<fs::path> roots;
    find_addon_roots(tree, roots);
    bool loose_code = false;
    for (const auto& rel : iter_files_rel(tree)) {
        fs::path abs_p = tree / fs::u8path(rel);
        bool in_addon = std::any_of(roots.begin(), roots.end(), [&](const fs::path& r) { return is_path_equal_or_inside(abs_p, r); });
        if (!in_addon && has_extension_in(rel, {".dll", ".asi"})) loose_code = true;
    }

    if (roots.size() > 1) {
        if (loose_code) {
            throw ModManagerError("This package mixes several addons with DLL files. Extract it and add each part separately.");
        }
        for (const auto& r : roots) {
            std::string folder = r.filename().u8string();
            if (to_lower(folder) == "core") folder = r.parent_path().filename().u8string();
            add(classify_extracted_tree(r, folder));
        }
    } else if (out.empty() || !roots.empty() || loose_code) {
        add(classify_extracted_tree(tree, default_name));
    }
    return out;
}

// Imported by v1.11.0 or older as loose game-folder files although it is an addon
bool is_misplaced_addon(const ModRecord& mod) {
    if (mod.kind != "dll") return false;
    return std::any_of(mod.root_files.begin(), mod.root_files.end(), [](const std::string& rel) {
        std::string low = to_lower(rel);
        return low.rfind("data/", 0) != 0 && has_extension_in(low, {".addpack", ".flatdata"});
    });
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
        {"source_repo", m.source_repo},
        {"installed_tag", m.installed_tag},
        {"description", m.description},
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
    m.source_repo = j.value("source_repo", "");
    m.installed_tag = j.value("installed_tag", "");
    m.description = j.value("description", "");
    return m;
}

// Builds a complete stage directory (addon/ + root/) for a classified package.
void write_stage_payload(
    const ClassifiedPackage& cls,
    const fs::path& target_stage,
    const std::string& addon_folder,
    const std::unordered_map<std::string, std::vector<uint8_t>>& preserved_configs,
    std::vector<std::string>& out_root_files
) {
    std::error_code ec;
    if (fs::exists(target_stage, ec)) fs::remove_all(target_stage);
    fs::create_directories(target_stage);

    if (!cls.addon_src.empty() && !addon_folder.empty()) {
        safe_copy_tree(cls.addon_src, target_stage / "addon");
        fs::remove(target_stage / "addon" / "gtmf_mod.json", ec);
    }

    out_root_files.clear();
    if (cls.root_files_map.empty()) return;
    fs::path root_stage = target_stage / "root";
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
        // Preserve existing user-edited .ini/.cfg/.json/.toml config across updates!
        auto pit = preserved_configs.find(to_lower(norm));
        if (pit != preserved_configs.end()) {
            atomic_write_bytes(dst, pit->second);
        } else {
            fs::copy_file(cls.root_files_map.at(rel), dst, fs::copy_options::overwrite_existing);
        }
        out_root_files.push_back(norm);
    }
}

// "my_mod_v1_2" / "my_mod_1_2_0" -> "my_mod". Requires a "v" or 2+ number groups so
// names that merely end in a number ("panzer_4", "tiger2") are left alone.
std::string strip_version_suffix(const std::string& id) {
    static const std::regex kVer("[_-](v[0-9]+([_.-][0-9]+)*|[0-9]+([_.-][0-9]+)+)$");
    std::string out = std::regex_replace(id, kVer, "");
    return out.empty() ? id : out;
}

} // namespace

ModManager::ModManager(
    const fs::path& game_dir,
    const fs::path& store_dir,
    ProcessChecker proc_checker,
    LoaderBytesProvider loader_provider
)
    : game_dir_(fs::weakly_canonical(game_dir)),
      store_dir_(fs::weakly_canonical(store_dir)),
      state_path_(store_dir_ / "state.json"),
      proc_checker_(proc_checker ? std::move(proc_checker) : ProcessChecker(proc::get_running_game_processes)),
      loader_provider_(std::move(loader_provider)) {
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
        auto_merge_enabled_ = j.value("auto_merge_enabled", true);
        plugin_loader_deployed_ = j.value("plugin_loader_deployed", false);
        plugin_loader_backed_up_existing_ = j.value("plugin_loader_backed_up_existing", false);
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
        {"auto_merge_enabled", auto_merge_enabled_},
        {"plugin_loader_deployed", plugin_loader_deployed_},
        {"plugin_loader_backed_up_existing", plugin_loader_backed_up_existing_},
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
    if (is_misplaced_addon(mod)) return "misplaced";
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

    if (mod.kind == "dll" || mod.kind == "plugin" || mod.kind == "hybrid") {
        const auto& expected = mod.deployed_root_files.empty() ? mod.root_files : mod.deployed_root_files;
        for (const auto& rel : expected) {
            if (!fs::is_regular_file(game_dir_ / fs::u8path(rel), ec)) return "missing_files";
        }
        if (mod.kind == "plugin" && !fs::is_regular_file(game_dir_ / "dbghelp.dll", ec)) {
            return "missing_files";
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
            if (kOfficialAddonFolders.count(lname) || lname == kMergedAddonFolder || tracked_addons.count(lname)) continue;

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
        if (rec.id == "gtmf_coop") rec.source_repo = "propst-design/gtmf-coop";
        else if (rec.id == "gtmf_trench_dig") rec.source_repo = "propst-design/gtmf-trench-dig";
        else if (rec.id == "tiger2") rec.source_repo = "propst-design/gtmf-tiger2";
        else if (rec.id == "gore_mod") rec.source_repo = "propst-design/gtmf-gore-mod";
        else if (rec.id == "gtmf_tactical_qol") rec.source_repo = "propst-design/gtmf-tactical-qol";
        else if (rec.id == "battlefield_fx") rec.source_repo = "propst-design/gtmf-battlefield-fx";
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
    used.insert(kMergedAddonFolder);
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

ModRecord ModManager::import_mod(const fs::path& source_path, bool enable_after, ImportMode mode) {
    auto res = import_package(source_path, mode);
    if (res.imported.empty()) {
        if (!res.duplicates.empty()) throw res.duplicates.front();
        throw ModManagerError(res.errors.empty() ? "Selected archive or folder is empty." : res.errors.front());
    }
    return enable_after ? enable_mod(res.imported.front().id) : res.imported.front();
}

ImportResult ModManager::import_package(const fs::path& source_path, ImportMode mode, const std::string& only) {
    fs::path src = fs::weakly_canonical(source_path);
    std::error_code ec;
    if (!fs::exists(src, ec)) {
        throw ModManagerError("Source path does not exist: " + src.u8string());
    }

    TempDirGuard tmp;
    const fs::path tree = tmp.path / "pkg";
    std::string default_name;
    if (fs::is_regular_file(src, ec)) {
        extract_zip_safely(src, tree);
        default_name = src.stem().u8string();
    } else if (fs::is_directory(src, ec)) {
        safe_copy_tree(src, tree);
        default_name = src.filename().u8string();
    } else {
        throw ModManagerError("Unsupported source: " + src.u8string());
    }

    const std::string note = src.filename().u8string();
    ImportResult result;
    for (const auto& cls : classify_package(tree, tmp.path / "nested", default_name)) {
        if (!only.empty() && cls.suggested_id != only) continue;
        try {
            int match = mode == ImportMode::Separate ? -1 : find_import_match(cls);
            if (match < 0) {
                result.imported.push_back(add_package(cls, note));
                continue;
            }
            const ModRecord existing = mods_[match];
            if (mode == ImportMode::Ask) {
                DuplicateModError dup(
                    existing.id, existing.name,
                    !existing.installed_tag.empty() ? existing.installed_tag : existing.version,
                    cls.name, cls.version
                );
                dup.package_key = cls.suggested_id;
                result.duplicates.push_back(std::move(dup));
                continue;
            }
            // Keep source_repo so GitHub updates still work, but drop the tag: this copy is a local file
            result.imported.push_back(replace_payload(
                existing.id, cls, cls.name, cls.authors, cls.version, existing.source_repo, "", note
            ));
        } catch (const std::exception& ex) {
            result.errors.push_back(ex.what());
        }
    }
    return result;
}

ModRecord ModManager::add_package(const ClassifiedPackage& cls, const std::string& source_note) {
    std::error_code ec;
    std::string id = unique_id(cls.suggested_id);
    fs::path stage = mod_stage_dir(id);
    if (fs::exists(stage, ec)) fs::remove_all(stage);
    fs::create_directories(stage);

    // Exclude gtmf_mod.json from deployed addon folders as well
    // (already stripped from root_files_map above)
    try {
        std::string addon_folder;
        if (!cls.addon_src.empty()) {
            addon_folder = unique_addon_folder(cls.addon_folder_hint);
            safe_copy_tree(cls.addon_src, stage / "addon");
            std::error_code rm_ec;
            fs::remove(stage / "addon" / "gtmf_mod.json", rm_ec);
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
        rec.source_note = source_note;
        rec.description = cls.description;
        mods_.push_back(rec);
        save_state();
        return rec;
    } catch (...) {
        fs::remove_all(stage, ec);
        throw;
    }
}

ModRecord ModManager::install_or_update_from_github(
    const fs::path& archive_path,
    const std::string& preferred_id,
    const std::string& source_repo,
    const std::string& release_tag,
    const std::string& fallback_name,
    const std::string& fallback_author,
    bool enable_if_new
) {
    require_game_closed();
    fs::path src = fs::weakly_canonical(archive_path);
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) {
        throw ModManagerError("Downloaded archive not found: " + src.u8string());
    }

    // Extract & classify into temp first so invalid downloads never disturb existing installed mods
    TempDirGuard tmp;
    extract_zip_safely(src, tmp.path / "pkg");
    std::string def_name = !fallback_name.empty() ? fallback_name : src.stem().u8string();
    auto packages = classify_package(tmp.path / "pkg", tmp.path / "nested", def_name);
    if (packages.size() != 1) {
        throw ModManagerError("This release holds several mods. Download it from GitHub and drop it onto the Mod Manager instead.");
    }
    const ClassifiedPackage& cls = packages.front();

    // Locate existing tracked mod by source_repo or preferred_id / suggested_id
    int existing_idx = -1;
    std::string repo_low = to_lower(source_repo);
    std::string pref_low = to_lower(preferred_id);
    std::string sugg_low = to_lower(cls.suggested_id);
    for (size_t i = 0; i < mods_.size(); ++i) {
        const auto& m = mods_[i];
        if ((!repo_low.empty() && to_lower(m.source_repo) == repo_low) ||
            (!pref_low.empty() && to_lower(m.id) == pref_low) ||
            (to_lower(m.id) == sugg_low)) {
            existing_idx = static_cast<int>(i);
            break;
        }
    }

    std::string final_kind = cls.kind;
    if (final_kind == "hybrid" && cls.root_files_map.empty()) final_kind = "addon";
    std::string final_name = cls.name.empty() ? def_name : cls.name;
    std::string final_author = !cls.authors.empty() ? cls.authors : fallback_author;
    std::string final_ver = !release_tag.empty() ? release_tag : cls.version;

    // Case 1: Fresh install
    if (existing_idx < 0) {
        std::string id = unique_id(!preferred_id.empty() ? preferred_id : cls.suggested_id);
        std::string addon_folder = cls.addon_src.empty() ? "" : unique_addon_folder(cls.addon_folder_hint);
        fs::path stage = mod_stage_dir(id);
        try {
            std::vector<std::string> root_files;
            write_stage_payload(cls, stage, addon_folder, {}, root_files);
            if (final_kind == "dll" && root_files.empty()) {
                throw ModManagerError("No deployable mod files were found in this release archive.");
            }
            ModRecord rec;
            rec.id = id;
            rec.name = final_name;
            rec.kind = final_kind;
            rec.enabled = false;
            rec.addon_folder = addon_folder;
            rec.authors = final_author;
            rec.version = final_ver;
            rec.root_files = root_files;
            rec.added_at = now_iso();
            rec.source_note = "GitHub: " + source_repo;
            rec.source_repo = source_repo;
            rec.installed_tag = release_tag;
            rec.description = cls.description;
            mods_.push_back(rec);
            save_state();
            if (enable_if_new) return enable_mod(rec.id);
            return rec;
        } catch (...) {
            fs::remove_all(stage, ec);
            throw;
        }
    }

    // Case 2: In-place update (preserves load-order slot & user .ini configs!)
    return replace_payload(
        mods_[existing_idx].id, cls, final_name, final_author, final_ver,
        source_repo, release_tag, "GitHub: " + source_repo
    );
}

int ModManager::find_import_match(const ClassifiedPackage& cls) const {
    const std::string id = to_lower(cls.suggested_id);
    for (size_t i = 0; i < mods_.size(); ++i) {
        if (to_lower(mods_[i].id) == id) return static_cast<int>(i);
    }
    if (!cls.addon_src.empty()) { // same addon folder = same mod, whatever the file was called
        const std::string folder = to_lower(cls.addon_folder_hint);
        for (size_t i = 0; i < mods_.size(); ++i) {
            if (to_lower(mods_[i].addon_folder) == folder) return static_cast<int>(i);
        }
    }
    const std::string base = strip_version_suffix(id);
    for (size_t i = 0; i < mods_.size(); ++i) {
        if (strip_version_suffix(to_lower(mods_[i].id)) == base) return static_cast<int>(i);
    }
    return -1;
}

ModRecord ModManager::replace_payload(
    const std::string& mod_id_in,
    const ClassifiedPackage& cls,
    const std::string& name,
    const std::string& author,
    const std::string& version,
    const std::string& source_repo,
    const std::string& installed_tag,
    const std::string& source_note
) {
    require_game_closed();
    const std::string mod_id = mod_id_in; // callers may pass a reference into mods_
    std::string kind = cls.kind;
    if (kind == "hybrid" && cls.root_files_map.empty()) kind = "addon";
    if (kind == "dll" && cls.root_files_map.empty()) {
        throw ModManagerError("No deployable mod files were found in this package.");
    }

    // If enabled, disable first so live user configs sync into stage/root cleanly
    const bool was_enabled = get_mod(mod_id).enabled;
    if (was_enabled) disable_mod(mod_id);

    std::error_code ec;
    const fs::path stage = mod_stage_dir(mod_id);
    const fs::path incoming = mods_dir() / (mod_id + ".incoming");
    const fs::path previous = mods_dir() / (mod_id + ".previous");
    std::string addon_folder = get_mod(mod_id).addon_folder;
    std::vector<std::string> root_files;

    // Build the new stage beside the old one and swap, so a failed copy never loses the working version
    try {
        std::unordered_map<std::string, std::vector<uint8_t>> preserved_configs;
        if (fs::is_directory(stage / "root", ec)) {
            for (const auto& rel : iter_files_rel(stage / "root")) {
                if (has_extension_in(rel, kUserConfigExts)) {
                    preserved_configs[to_lower(rel)] = read_file_bytes(stage / "root" / fs::u8path(rel));
                }
            }
        }
        if (cls.addon_src.empty()) {
            addon_folder.clear();
        } else if (addon_folder.empty()) {
            addon_folder = unique_addon_folder(cls.addon_folder_hint, mod_id);
        }
        write_stage_payload(cls, incoming, addon_folder, preserved_configs, root_files);
        if (fs::exists(previous, ec)) fs::remove_all(previous);
        if (fs::exists(stage, ec)) fs::rename(stage, previous);
        try {
            fs::rename(incoming, stage);
        } catch (...) {
            fs::rename(previous, stage, ec);
            throw;
        }
    } catch (...) {
        fs::remove_all(incoming, ec);
        if (was_enabled) {
            try { enable_mod(mod_id); } catch (...) {}
        }
        throw;
    }
    fs::remove_all(previous, ec);

    ModRecord& mod = get_mod_mut(mod_id);
    mod.name = name;
    mod.kind = kind;
    mod.addon_folder = addon_folder;
    if (!author.empty()) mod.authors = author;
    mod.version = version;
    mod.root_files = root_files;
    mod.source_repo = source_repo;
    mod.installed_tag = installed_tag;
    mod.source_note = source_note;
    mod.description = cls.description;
    save_state();

    if (was_enabled) return enable_mod(mod_id);
    return mod;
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
    if (mod.kind == "dll" || mod.kind == "plugin" || mod.kind == "hybrid") {
        files_to_deploy = iter_files_rel(stage / "root");
        check_root_collisions(mod.id, files_to_deploy);
        for (const auto& rel : files_to_deploy) {
            if (to_lower(rel) == "dbghelp.dll" && plugin_loader_active()) {
                throw FileCollisionError(
                    "Conflict on 'dbghelp.dll': '" + mod.name + "' and the Mod Manager's plugin loader both need this file. "
                    "Turn off your PLUGIN mods first."
                );
            }
        }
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
        sync_plugin_loader();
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

    if (mod.kind == "dll" || mod.kind == "plugin" || mod.kind == "hybrid") {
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
    sync_plugin_loader();
    save_state();
    return mod;
}

ModRecord ModManager::toggle_mod(const std::string& mod_id) {
    const auto& mod = get_mod(mod_id);
    return mod.enabled ? disable_mod(mod_id) : enable_mod(mod_id);
}

ModRecord ModManager::repair_mod(const std::string& mod_id) {
    require_game_closed();
    const ModRecord mod = get_mod(mod_id);
    if (is_misplaced_addon(mod)) {
        // The staged copy still holds the whole download, so it can be read again the right way
        TempDirGuard tmp;
        safe_copy_tree(mod_stage_dir(mod.id) / "root", tmp.path / "pkg");
        auto packages = classify_package(tmp.path / "pkg", tmp.path / "nested", mod.name);
        if (packages.size() != 1 || packages.front().addon_src.empty()) {
            throw ModManagerError("'" + mod.name + "' can't be repaired. Remove it, then add its original file again.");
        }
        const auto& cls = packages.front();
        return replace_payload(
            mod.id, cls, cls.name, cls.authors, cls.version, mod.source_repo, mod.installed_tag, mod.source_note
        );
    }
    if (!mod.enabled) return mod;
    return enable_mod(mod_id);
}

std::vector<std::string> ModManager::missing_requirements(const ModRecord& mod) const {
    std::vector<std::string> missing;
    if (!mod.enabled) return missing;
    auto it = kKnownRequirements.find(to_lower(mod.addon_folder));
    if (it != kKnownRequirements.end()) {
        for (const auto& need : it->second) {
            bool ok = std::any_of(mods_.begin(), mods_.end(), [&](const ModRecord& m) {
                return m.enabled && to_lower(m.addon_folder) == need.addon_folder;
            });
            if (!ok) missing.push_back(need.name);
        }
    }
    auto owns = [](const ModRecord& m, const std::string& prefix) {
        return std::any_of(m.root_files.begin(), m.root_files.end(), [&](const std::string& rel) {
            return to_lower(rel).rfind(prefix, 0) == 0;
        });
    };
    // modkit/mods/*.dll are loaded by the modkit's own dbghelp.dll + dinput8.dll pair
    if (owns(mod, "modkit/mods/") && !owns(mod, "dbghelp.dll")) {
        bool ok = std::any_of(mods_.begin(), mods_.end(), [&](const ModRecord& m) {
            return m.enabled && owns(m, "dbghelp.dll") && owns(m, "dinput8.dll");
        });
        if (!ok) missing.push_back("graviteam-tactics-modkit");
    }
    return missing;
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

bool ModManager::move_mod_before(const std::string& mod_id, const std::string& before_id) {
    require_game_closed();
    const ModRecord moving = get_mod(mod_id);
    if (mod_id == before_id) return false;
    if (!before_id.empty()) get_mod(before_id); // throws if unknown

    auto enabled_addon_ids = [this]() {
        std::vector<std::string> ids;
        for (const auto& m : mods_) {
            if (m.enabled && (m.kind == "addon" || m.kind == "hybrid")) ids.push_back(m.id);
        }
        return ids;
    };

    const std::vector<ModRecord> original = mods_;
    const auto addons_before = enabled_addon_ids();
    auto by_id = [](const std::string& id) { return [&id](const ModRecord& m) { return m.id == id; }; };
    mods_.erase(std::find_if(mods_.begin(), mods_.end(), by_id(mod_id)));
    auto pos = before_id.empty() ? mods_.end() : std::find_if(mods_.begin(), mods_.end(), by_id(before_id));
    mods_.insert(pos, moving);

    bool changed = false;
    for (size_t i = 0; i < mods_.size(); ++i) changed = changed || mods_[i].id != original[i].id;
    if (!changed) return false;

    // Only the relative order of enabled addons reaches the game
    if (enabled_addon_ids() != addons_before) {
        try {
            rebuild_paths_cfgpack();
        } catch (...) {
            mods_ = original;
            throw;
        }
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
    // Always restore clean vanilla paths.cfgpack and remove managed plugin loader
    rebuild_paths_cfgpack();
    sync_plugin_loader();
    save_state();
    return count;
}

bool ModManager::has_enabled_plugin_files() const {
    for (const auto& m : mods_) {
        if (!m.enabled) continue;
        if (m.kind == "plugin") return true;
        for (const auto& rel : m.deployed_root_files) {
            if (to_lower(rel).rfind("gtmf_plugins/", 0) == 0) return true;
        }
    }
    return false;
}

int ModManager::enabled_plugin_count() const {
    int count = 0;
    for (const auto& m : mods_) {
        if (!m.enabled) continue;
        if (m.kind == "plugin") {
            ++count;
        } else {
            for (const auto& rel : m.deployed_root_files) {
                if (to_lower(rel).rfind("gtmf_plugins/", 0) == 0) {
                    ++count;
                    break;
                }
            }
        }
    }
    return count;
}

bool ModManager::plugin_loader_active() const {
    std::error_code ec;
    return plugin_loader_deployed_ && fs::is_regular_file(game_dir_ / "dbghelp.dll", ec);
}

void ModManager::sync_plugin_loader() {
    fs::path loader_dst = game_dir_ / "dbghelp.dll";
    fs::path loader_backup = vanilla_files_dir() / "dbghelp.dll";
    std::error_code ec;

    if (has_enabled_plugin_files()) {
        // Ensure no enabled user DLL mod owns dbghelp.dll
        for (const auto& m : mods_) {
            if (!m.enabled) continue;
            for (const auto& rel : m.deployed_root_files) {
                if (to_lower(rel) == "dbghelp.dll") {
                    throw FileCollisionError(
                        "Cannot deploy Universal Plugin Loader (dbghelp.dll): already owned by enabled mod '" + m.name + "'."
                    );
                }
            }
        }

        std::vector<uint8_t> bytes;
        if (loader_provider_) {
            bytes = loader_provider_();
        }
        if (bytes.empty()) {
            throw ModManagerError("Embedded Universal Plugin Loader (dbghelp.dll) is unavailable in this build.");
        }

        // Back up any pre-existing third-party dbghelp.dll if not already deployed by us
        if (!plugin_loader_deployed_ && fs::is_regular_file(loader_dst, ec) && !fs::exists(loader_backup, ec)) {
            fs::create_directories(loader_backup.parent_path(), ec);
            fs::copy_file(loader_dst, loader_backup, fs::copy_options::overwrite_existing, ec);
            plugin_loader_backed_up_existing_ = true;
        }

        atomic_write_bytes(loader_dst, bytes);
        fs::create_directories(game_dir_ / "gtmf_plugins", ec);
        plugin_loader_deployed_ = true;
    } else if (plugin_loader_deployed_) {
        if (plugin_loader_backed_up_existing_ && fs::is_regular_file(loader_backup, ec)) {
            fs::copy_file(loader_backup, loader_dst, fs::copy_options::overwrite_existing, ec);
            fs::remove(loader_backup, ec);
        } else if (fs::is_regular_file(loader_dst, ec)) {
            fs::remove(loader_dst, ec);
        }
        // Clean up loader.log and empty gtmf_plugins/ directory
        fs::remove(game_dir_ / "gtmf_plugins" / "loader.log", ec);
        if (fs::is_directory(game_dir_ / "gtmf_plugins", ec) && fs::is_empty(game_dir_ / "gtmf_plugins", ec)) {
            fs::remove(game_dir_ / "gtmf_plugins", ec);
        }
        plugin_loader_deployed_ = false;
        plugin_loader_backed_up_existing_ = false;
    }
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

std::vector<std::string> ModManager::apply_preset(const std::string& name) {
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
    std::vector<std::string> missing;
    for (const auto& id : found->enabled_ids) {
        if (placed.count(id)) enable_mod(id);
        else missing.push_back(id);
    }
    rebuild_paths_cfgpack();
    save_state();
    return missing;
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

namespace {

std::string base64url_encode(const std::string& in) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    uint32_t val = 0;
    int valb = -6;
    for (uint8_t c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kTbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(kTbl[((val << 8) >> (valb + 8)) & 0x3F]);
    return out;
}

std::string base64url_decode(const std::string& in) {
    int T[256];
    std::fill(std::begin(T), std::end(T), -1);
    for (int i = 0; i < 26; ++i) {
        T['A' + i] = i;
        T['a' + i] = i + 26;
    }
    for (int i = 0; i < 10; ++i) T['0' + i] = i + 52;
    T['-'] = 62; T['+'] = 62;
    T['_'] = 63; T['/'] = 63;

    std::string out;
    out.reserve((in.size() * 3) / 4);
    int val = 0, valb = -8;
    for (uint8_t c : in) {
        if (c == '=' || std::isspace(c)) continue;
        int d = T[c];
        if (d == -1) throw ModManagerError("Invalid character in loadout code.");
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

} // namespace

std::string ModManager::export_loadout_code(const std::string& label) const {
    json arr = json::array();
    for (const auto& m : mods_) {
        if (!m.enabled) continue;
        json item = {
            {"id", m.id},
            {"name", m.name},
            {"kind", m.kind},
        };
        if (!m.source_repo.empty()) item["repo"] = m.source_repo;
        std::string ver = !m.installed_tag.empty() ? m.installed_tag : m.version;
        if (!ver.empty()) item["ver"] = ver;
        arr.push_back(std::move(item));
    }
    json payload = {
        {"v", 1},
        {"mods", std::move(arr)},
    };
    if (!label.empty()) payload["name"] = label;
    return "GTMF-LOADOUT-v1:" + base64url_encode(payload.dump());
}

LoadoutSpec ModManager::parse_loadout_code(const std::string& raw) {
    std::string s;
    s.reserve(raw.size());
    for (char c : raw) {
        if (!std::isspace(static_cast<unsigned char>(c))) s.push_back(c);
    }
    if (s.empty()) throw ModManagerError("Loadout code is empty.");

    std::string json_str;
    const std::string prefix = "GTMF-LOADOUT-v1:";
    if (s.rfind(prefix, 0) == 0) {
        json_str = base64url_decode(s.substr(prefix.size()));
    } else if (raw.find('{') != std::string::npos) {
        json_str = raw;
    } else {
        throw ModManagerError("Unrecognized loadout code format (expected GTMF-LOADOUT-v1:...).");
    }

    json j;
    try {
        j = json::parse(json_str);
    } catch (const std::exception& ex) {
        throw ModManagerError(std::string("Corrupt loadout code: ") + ex.what());
    }
    if (!j.is_object() || !j.contains("mods") || !j["mods"].is_array()) {
        throw ModManagerError("Loadout code is missing the 'mods' list.");
    }
    int ver = j.value("v", 1);
    if (ver != 1) {
        throw ModManagerError("Unsupported loadout format version: " + std::to_string(ver));
    }

    LoadoutSpec spec;
    spec.name = j.value("name", "");
    for (const auto& item : j["mods"]) {
        if (!item.is_object()) continue;
        LoadoutEntry e;
        e.id          = item.value("id", "");
        e.name        = item.value("name", e.id);
        e.kind        = item.value("kind", "addon");
        e.source_repo = item.value("repo", "");
        e.version     = item.value("ver", "");
        if (e.id.empty() && e.name.empty() && e.source_repo.empty()) {
            throw ModManagerError("Loadout contains an empty mod entry.");
        }
        spec.mods.push_back(std::move(e));
    }
    return spec;
}

LoadoutDiff ModManager::analyze_loadout(const LoadoutSpec& spec) const {
    LoadoutDiff diff;
    std::unordered_set<std::string> seen;
    for (const auto& e : spec.mods) {
        const ModRecord* match = nullptr;
        if (!e.id.empty()) {
            for (const auto& m : mods_) {
                if (to_lower(m.id) == to_lower(e.id)) { match = &m; break; }
            }
        }
        if (!match && !e.source_repo.empty()) {
            for (const auto& m : mods_) {
                if (!m.source_repo.empty() && to_lower(m.source_repo) == to_lower(e.source_repo)) {
                    match = &m;
                    break;
                }
            }
        }
        if (match) {
            if (seen.insert(match->id).second) diff.matched_ids.push_back(match->id);
        } else if (!e.source_repo.empty()) {
            diff.missing_installable.push_back(e);
        } else {
            diff.missing_manual.push_back(e);
        }
    }
    return diff;
}

std::vector<std::string> ModManager::apply_loadout_order(
    const std::vector<std::string>& ordered_ids,
    const std::string& save_as_preset
) {
    require_game_closed();
    std::unordered_set<std::string> wanted(ordered_ids.begin(), ordered_ids.end());

    // 1. Disable mods not in the loadout first to prevent DLL/file collisions
    std::vector<std::string> to_disable;
    for (const auto& m : mods_) {
        if (m.enabled && !wanted.count(m.id)) to_disable.push_back(m.id);
    }
    for (const auto& id : to_disable) disable_mod(id);

    // 2. Reorder mods so loadout entries sit at the top in exact order
    std::vector<ModRecord> reordered;
    std::unordered_set<std::string> placed;
    for (const auto& id : ordered_ids) {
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

    // 3. Enable all matched mods in order
    std::vector<std::string> missing;
    for (const auto& id : ordered_ids) {
        if (placed.count(id)) enable_mod(id);
        else missing.push_back(id);
    }
    rebuild_paths_cfgpack();
    sync_plugin_loader();
    save_state();

    if (!save_as_preset.empty()) {
        save_preset(save_as_preset);
    }
    return missing;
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

    auto active_merged = merged_tables();
    std::unordered_set<std::string> merged_set(active_merged.begin(), active_merged.end());

    for (size_t i = 0; i < active_addons.size(); ++i) {
        for (size_t j = i + 1; j < active_addons.size(); ++j) {
            std::vector<std::string> shared;
            std::set_intersection(
                active_addons[i].keys.begin(), active_addons[i].keys.end(),
                active_addons[j].keys.begin(), active_addons[j].keys.end(),
                std::back_inserter(shared)
            );
            if (!shared.empty()) {
                bool all_merged = !shared.empty() && std::all_of(shared.begin(), shared.end(), [&](const std::string& k) {
                    return merged_set.count(k) > 0;
                });
                // i sits higher than j, so i wins over j
                result[active_addons[i].id].push_back({active_addons[j].id, active_addons[j].name, true, all_merged, shared});
                result[active_addons[j].id].push_back({active_addons[i].id, active_addons[i].name, false, all_merged, shared});
            }
        }
    }
    return result;
}

void ModManager::set_auto_merge_enabled(bool enabled) {
    require_game_closed();
    if (auto_merge_enabled_ == enabled) return;
    auto_merge_enabled_ = enabled;
    rebuild_paths_cfgpack();
    save_state();
}

std::vector<std::string> ModManager::merged_tables() const {
    std::vector<std::string> out;
    fs::path merged_pack = addons_dir() / kMergedAddonFolder / "shared" / "packed_data" / "tabs_merged.flatdata";
    std::error_code ec;
    if (!fs::is_regular_file(merged_pack, ec)) return out;
    for (const auto& e : azp3::list_flatdata_entries(merged_pack)) {
        if (e.type == "config" && !e.name.empty()) out.push_back(e.name);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool ModManager::find_vanilla_config(
    const std::vector<std::pair<std::string, uint32_t>>& vanilla_rows,
    const std::string& name,
    const std::string& loc,
    std::vector<uint8_t>& out_bytes
) const {
    std::error_code ec;

    auto search_dir = [&](const fs::path& dir) -> bool {
        if (!fs::is_directory(dir, ec)) return false;
        std::vector<fs::path> packs;
        for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
            if (entry.is_regular_file(ec) && to_lower(entry.path().extension().u8string()) == ".flatdata") {
                packs.push_back(entry.path());
            }
        }
        std::sort(packs.begin(), packs.end(), [](const fs::path& a, const fs::path& b) {
            std::string na = to_lower(a.filename().u8string());
            std::string nb = to_lower(b.filename().u8string());
            bool ao = (na.find("tabs_oprum") != std::string::npos);
            bool bo = (nb.find("tabs_oprum") != std::string::npos);
            if (ao != bo) return ao;
            return na < nb;
        });
        for (const auto& pack : packs) {
            if (azp3::find_and_extract(pack, name, "config", loc, out_bytes)) {
                if (out_bytes.size() >= 4 && std::memcmp(out_bytes.data(), "AZCF", 4) == 0) {
                    return true;
                }
            }
        }
        return false;
    };

    for (const auto& [rel_path, _] : vanilla_rows) {
        std::string norm = rel_path;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        fs::path p = game_dir_ / fs::u8path(norm) / "shared" / "packed_data";
        if (search_dir(p)) return true;
    }

    if (search_dir(game_dir_ / "data" / "common" / "shared" / "packed_data")) {
        return true;
    }
    return false;
}

bool ModManager::sync_merged_patch(
    const std::vector<const ModRecord*>& enabled_addons,
    const std::vector<std::pair<std::string, uint32_t>>& vanilla_rows
) {
    fs::path merged_dir = addons_dir() / kMergedAddonFolder;
    std::error_code ec;

    if (!auto_merge_enabled_ || enabled_addons.size() < 2) {
        if (fs::exists(merged_dir, ec)) fs::remove_all(merged_dir, ec);
        return false;
    }

    struct ModPayload {
        std::string mod_id;
        std::vector<uint8_t> bytes;
    };
    struct EntryBucket {
        std::string name;
        std::string loc;
        std::vector<ModPayload> payloads_low_to_high;
    };

    std::unordered_map<std::string, EntryBucket> buckets;
    for (auto it = enabled_addons.rbegin(); it != enabled_addons.rend(); ++it) {
        const ModRecord* m = *it;
        fs::path dir = addons_dir() / fs::u8path(m->addon_folder);
        if (!fs::is_directory(dir, ec)) continue;

        std::vector<fs::path> packs;
        for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
            if (e.is_regular_file(ec) && to_lower(e.path().extension().u8string()) == ".flatdata") {
                packs.push_back(e.path());
            }
        }
        std::sort(packs.begin(), packs.end());

        std::unordered_set<std::string> seen_in_this_mod;
        for (const auto& pack : packs) {
            for (const auto& info : azp3::list_flatdata_entries(pack)) {
                if (info.type != "config" || info.name.empty()) continue;
                std::string key = info.name + "|" + info.loc;
                if (!seen_in_this_mod.insert(key).second) continue;

                auto raw = azp3::extract_entry(pack, info);
                if (raw.size() < 4 || std::memcmp(raw.data(), "AZCF", 4) != 0) continue;

                auto& b = buckets[key];
                b.name = info.name;
                b.loc = info.loc;
                b.payloads_low_to_high.push_back({m->id, std::move(raw)});
            }
        }
    }

    std::vector<azp3::WriteItem> merged_items;
    std::vector<std::string> sorted_keys;
    sorted_keys.reserve(buckets.size());
    for (const auto& [k, b] : buckets) {
        if (b.payloads_low_to_high.size() >= 2) sorted_keys.push_back(k);
    }
    std::sort(sorted_keys.begin(), sorted_keys.end());

    for (const auto& key : sorted_keys) {
        const auto& b = buckets.at(key);
        try {
            std::vector<azcf::Document> mod_docs;
            mod_docs.reserve(b.payloads_low_to_high.size());
            for (const auto& mp : b.payloads_low_to_high) {
                mod_docs.push_back(azcf::parse_azcf(mp.bytes));
            }

            std::vector<uint8_t> vanilla_bytes;
            azcf::Document base_doc;
            if (find_vanilla_config(vanilla_rows, b.name, b.loc, vanilla_bytes)) {
                base_doc = azcf::parse_azcf(vanilla_bytes);
            } else {
                base_doc = mod_docs.front();
            }

            azcf::Document merged = azcf::merge_azcf_3way(base_doc, mod_docs);
            auto serialized = azcf::write_azcf(merged);
            (void)azcf::parse_azcf(serialized);

            merged_items.push_back({b.name, "config", b.loc.empty() ? "loc_def" : b.loc, std::move(serialized)});
        } catch (...) {
            // Skip non-mergeable edge-case configs gracefully
        }
    }

    if (merged_items.empty()) {
        if (fs::exists(merged_dir, ec)) fs::remove_all(merged_dir, ec);
        return false;
    }

    fs::create_directories(merged_dir / "shared" / "packed_data");
    atomic_write_bytes(merged_dir / "desc.addpack", azcf::build_merged_desc_addpack());
    fs::path out_pack = merged_dir / "shared" / "packed_data" / "tabs_merged.flatdata";
    azp3::write_azp3(out_pack, merged_items);

    if (azp3::list_flatdata_entries(out_pack).size() != merged_items.size()) {
        fs::remove_all(merged_dir, ec);
        throw ModManagerError("Auto-merged .flatdata verification failed.");
    }
    return true;
}

std::vector<ModFileInfo> ModManager::list_mod_files(const std::string& mod_id) const {
    const ModRecord& mod = get_mod(mod_id);
    const fs::path stage = mod_stage_dir(mod.id);
    std::vector<ModFileInfo> out;
    std::error_code ec;
    auto add = [&](const fs::path& base, const std::string& prefix, bool root) {
        if (!fs::is_directory(base, ec)) return;
        for (const auto& rel : iter_files_rel(base)) {
            auto size = fs::file_size(base / fs::u8path(rel), ec);
            out.push_back({prefix + rel, ec ? 0 : static_cast<uint64_t>(size), root && has_extension_in(rel, kUserConfigExts)});
        }
    };
    add(stage / "root", "", true);
    add(stage / "addon", "data/addons/" + mod.addon_folder + "/", false);
    return out;
}

fs::path ModManager::mod_browse_dir(const std::string& mod_id) const {
    const ModRecord& mod = get_mod(mod_id);
    std::error_code ec;
    if (mod.enabled) {
        fs::path dir = !mod.addon_folder.empty() ? addons_dir() / fs::u8path(mod.addon_folder)
            : !mod.root_files.empty() ? (game_dir_ / fs::u8path(mod.root_files.front())).parent_path()
            : game_dir_;
        if (fs::is_directory(dir, ec)) return dir;
    }
    return mod_stage_dir(mod.id);
}

fs::path ModManager::config_file_path(const std::string& mod_id, const std::string& rel) const {
    const ModRecord& mod = get_mod(mod_id);
    std::error_code ec;
    if (has_extension_in(rel, kUserConfigExts) &&
        std::find(mod.root_files.begin(), mod.root_files.end(), rel) != mod.root_files.end()) {
        // While enabled the game reads the live copy, and disabling syncs it back to the library
        fs::path live = game_dir_ / fs::u8path(rel);
        if (mod.enabled && fs::is_regular_file(live, ec)) return live;
        fs::path staged = mod_stage_dir(mod.id) / "root" / fs::u8path(rel);
        if (fs::is_regular_file(staged, ec)) return staged;
    }
    throw ModManagerError("Settings file not found: " + rel);
}

void ModManager::save_config_file_updates(
    const std::string& mod_id,
    const std::string& rel,
    const std::vector<ini::IniUpdate>& updates
) {
    require_game_closed();
    std::string ext = to_lower(fs::u8path(rel).extension().u8string());
    if (ext != ".ini" && ext != ".cfg") {
        throw ModManagerError("Visual config editor only supports .ini and .cfg files.");
    }
    fs::path active = config_file_path(mod_id, rel);
    std::vector<uint8_t> raw = read_file_bytes(active);
    std::string original(raw.begin(), raw.end());
    std::string updated = ini::update_ini_content(original, updates);
    std::vector<uint8_t> out_bytes(updated.begin(), updated.end());
    atomic_write_bytes(active, out_bytes);

    const ModRecord& mod = get_mod(mod_id);
    std::error_code ec;
    if (mod.enabled) {
        fs::path staged = mod_stage_dir(mod.id) / "root" / fs::u8path(rel);
        if (fs::is_regular_file(staged, ec) && staged != active) {
            atomic_write_bytes(staged, out_bytes);
        }
    }
}

uint64_t ModManager::store_size_bytes() const {
    uint64_t total = 0;
    std::error_code ec;
    if (!fs::is_directory(store_dir_, ec)) return 0;
    for (const auto& e : fs::recursive_directory_iterator(store_dir_, ec)) {
        if (e.is_regular_file(ec)) {
            auto sz = e.file_size(ec);
            if (!ec) total += sz;
        }
    }
    return total;
}

StoreMigrationResult ModManager::migrate_store(const fs::path& target_dir) {
    require_game_closed();
    std::error_code ec;
    fs::path new_dir = fs::weakly_canonical(target_dir, ec);
    if (ec || new_dir.empty()) {
        throw ModManagerError("Invalid destination folder.");
    }

    // Reject identical path
    if (is_path_equal_or_inside(new_dir, store_dir_) && is_path_equal_or_inside(store_dir_, new_dir)) {
        return {false, store_dir_};
    }
    // Reject recursive self-nesting (new inside old, or old inside new)
    if (is_path_equal_or_inside(new_dir, store_dir_) || is_path_equal_or_inside(store_dir_, new_dir)) {
        throw ModManagerError("Destination folder cannot be inside (or contain) the current Mod Storage folder.");
    }
    // Reject placing staging directly inside the game directory
    if (is_path_equal_or_inside(new_dir, game_dir_)) {
        throw ModManagerError("Choose a Mod Storage folder outside the game directory so Steam verification never touches your staged mods.");
    }

    fs::create_directories(new_dir);

    // Check write permission upfront
    fs::path probe = new_dir / (L".gtmf_mm_probe_" + std::to_wstring(GetCurrentProcessId()));
    {
        std::ofstream pf(probe, std::ios::binary | std::ios::trunc);
        if (!pf) throw ModManagerError("Destination folder is not writable: " + new_dir.u8string());
        pf.put('1');
    }
    fs::remove(probe, ec);

    // Case A: Destination already has a valid GTMF Mod Manager library -> connect to it cleanly!
    fs::path target_state = new_dir / "state.json";
    if (fs::is_regular_file(target_state, ec)) {
        try {
            std::ifstream f(target_state);
            json parsed = json::parse(f);
            if (!parsed.contains("mods") || !parsed["mods"].is_array()) {
                throw ModManagerError("Existing state.json in destination is not a valid GTMF Mod Manager library.");
            }
        } catch (const ModManagerError&) {
            throw;
        } catch (const std::exception& ex) {
            throw ModManagerError("Existing state.json in destination is corrupted: " + std::string(ex.what()));
        }

        store_dir_ = new_dir;
        state_path_ = store_dir_ / "state.json";
        ensure_store_dirs();
        load_state();
        ensure_vanilla_paths_backup();
        return {true, store_dir_};
    }

    // Case B: Migrate current library safely (copy -> verify -> switch -> clean old)
    fs::path old_dir = store_dir_;
    fs::path dst_mods = new_dir / "mods";
    fs::path dst_backups = new_dir / "backups";
    fs::create_directories(dst_mods);
    fs::create_directories(dst_backups / "vanilla_files");

    if (fs::is_directory(old_dir / "mods", ec)) {
        safe_copy_tree(old_dir / "mods", dst_mods);
    }
    if (fs::is_directory(old_dir / "backups", ec)) {
        safe_copy_tree(old_dir / "backups", dst_backups);
    }
    if (fs::is_regular_file(old_dir / "state.json", ec)) {
        fs::copy_file(old_dir / "state.json", target_state, fs::copy_options::overwrite_existing);
    }

    // Verify integrity of copied backup + state before switching pointers or removing old files!
    fs::path dst_vanilla = dst_backups / "paths.cfgpack.vanilla";
    if (fs::is_regular_file(dst_vanilla, ec)) {
        azcf::parse_azcf(read_file_bytes(dst_vanilla));
    }
    if (fs::is_regular_file(target_state, ec)) {
        std::ifstream f(target_state);
        (void)json::parse(f);
    }

    store_dir_ = new_dir;
    state_path_ = store_dir_ / "state.json";
    ensure_store_dirs();
    ensure_vanilla_paths_backup();
    save_state();

    // Only clean up old store after full verification succeeded
    fs::remove_all(old_dir, ec);
    return {false, store_dir_};
}

void ModManager::rebuild_paths_cfgpack() {
    ensure_vanilla_paths_backup();
    auto doc = azcf::parse_azcf(read_file_bytes(vanilla_paths_backup()));
    auto base_rows = azcf::get_objman_rows(doc);

    std::vector<const ModRecord*> enabled_addons;
    std::unordered_set<std::string> enabled_paths_lower;
    enabled_paths_lower.insert(to_lower(std::string("data\\addons\\") + kMergedAddonFolder));
    for (const auto& m : mods_) {
        if (m.enabled && (m.kind == "addon" || m.kind == "hybrid") && !m.addon_folder.empty()) {
            enabled_addons.push_back(&m);
            enabled_paths_lower.insert(to_lower("data\\addons\\" + m.addon_folder));
        }
    }

    bool has_merged_patch = sync_merged_patch(enabled_addons, base_rows);

    std::vector<std::pair<std::string, uint32_t>> new_rows;
    uint32_t total = static_cast<uint32_t>(enabled_addons.size());
    if (has_merged_patch) {
        new_rows.emplace_back(std::string("data\\addons\\") + kMergedAddonFolder, 5u + total);
    }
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
