#pragma once
#include "ini_config.h"
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace gtmf {

class ModManagerError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class GameRunningError : public ModManagerError {
public:
    using ModManagerError::ModManagerError;
};

class FileCollisionError : public ModManagerError {
public:
    using ModManagerError::ModManagerError;
};

struct ClassifiedPackage; // internal: classified contents of an extracted mod package

// How import_mod treats a package that looks like another version of a tracked mod.
enum class ImportMode {
    Separate, // always add as a new entry
    Ask,      // throw DuplicateModError (library untouched) so the caller can ask the user
    Replace,  // update the matching entry in place (keeps load-order slot & user configs)
};

class DuplicateModError : public ModManagerError {
public:
    DuplicateModError(std::string id, std::string name, std::string version, std::string in_name, std::string in_version)
        : ModManagerError("'" + in_name + "' is already in your mod list."),
          existing_id(std::move(id)), existing_name(std::move(name)), existing_version(std::move(version)),
          incoming_name(std::move(in_name)), incoming_version(std::move(in_version)) {}
    std::string existing_id, existing_name, existing_version;
    std::string incoming_name, incoming_version;
    std::string package_key; // picks this mod out of a package that holds several
};

struct ModRecord {
    std::string id;
    std::string name;
    std::string kind; // "addon" | "dll" | "hybrid"
    bool enabled = false;
    std::string addon_folder;
    std::string authors;
    std::string version;
    std::vector<std::string> root_files;
    std::vector<std::string> deployed_root_files;
    std::vector<std::string> backed_up_vanilla_files;
    std::string added_at;
    std::string source_note;
    std::string source_repo;   // optional GitHub owner/repo for 1-click updates
    std::string installed_tag; // optional release tag (e.g. "v0.1.1")
    std::string description;   // optional, from gtmf_mod.json
};

struct ModFileInfo {
    std::string path; // relative to the game folder
    uint64_t size = 0;
    bool is_config = false; // user-editable settings file kept across updates
};

struct DetectedMod {
    std::string suggested_id;
    std::string name;
    std::string kind; // "addon" | "dll"
    std::string addon_folder;
    std::vector<std::string> root_files;
    std::string authors;
    std::string version;
    std::string detail;
};

struct PresetRecord {
    std::string name;
    std::vector<std::string> enabled_ids; // in priority order
};

struct LoadoutEntry {
    std::string id;
    std::string name;
    std::string kind;
    std::string source_repo;
    std::string version;
};

struct LoadoutSpec {
    std::string name;
    std::vector<LoadoutEntry> mods;
};

struct LoadoutDiff {
    std::vector<std::string> matched_ids;
    std::vector<LoadoutEntry> missing_installable;
    std::vector<LoadoutEntry> missing_manual;
};

struct AddonConflictInfo {
    std::string other_mod_id;
    std::string other_mod_name;
    bool this_wins = true; // true if this mod has higher priority than other_mod
    bool auto_merged = false; // true if all shared config tables are auto-merged into _gtmf_merged
    std::vector<std::string> shared_entries; // e.g. "ui_params", "common_res_mod"
};

struct StoreMigrationResult {
    bool connected_existing = false; // true if target already had state.json (loaded without overwriting)
    std::filesystem::path new_store_dir;
};

// One archive can hold several mods (e.g. a zip with two .gt3ext files)
struct ImportResult {
    std::vector<ModRecord> imported;
    std::vector<DuplicateModError> duplicates; // left out until the player picks replace / separate
    std::vector<std::string> errors;
};

class ModManager {
public:
    using ProcessChecker = std::function<std::vector<std::string>()>;
    using LoaderBytesProvider = std::function<std::vector<uint8_t>()>;

    ModManager(
        const std::filesystem::path& game_dir,
        const std::filesystem::path& store_dir,
        ProcessChecker proc_checker = nullptr,
        LoaderBytesProvider loader_provider = nullptr
    );

    const std::filesystem::path& game_dir() const { return game_dir_; }
    const std::filesystem::path& store_dir() const { return store_dir_; }
    std::filesystem::path mods_dir() const { return store_dir_ / "mods"; }
    std::filesystem::path backups_dir() const { return store_dir_ / "backups"; }
    std::filesystem::path vanilla_files_dir() const { return backups_dir() / "vanilla_files"; }
    std::filesystem::path vanilla_paths_backup() const { return backups_dir() / "paths.cfgpack.vanilla"; }
    std::filesystem::path paths_cfgpack() const { return game_dir_ / "data" / "paths.cfgpack"; }
    std::filesystem::path addons_dir() const { return game_dir_ / "data" / "addons"; }
    std::filesystem::path mod_stage_dir(const std::string& mod_id) const { return mods_dir() / mod_id; }

    const std::vector<ModRecord>& mods() const { return mods_; }
    const std::vector<PresetRecord>& presets() const { return presets_; }
    const ModRecord& get_mod(const std::string& mod_id) const;

    std::vector<std::string> get_running_processes() const;
    std::vector<std::pair<std::string, uint32_t>> get_registered_addon_paths() const;
    std::string check_mod_health(const ModRecord& mod) const;

    std::vector<DetectedMod> scan_unmanaged_mods() const;
    ModRecord adopt_detected_mod(const DetectedMod& detected);
    std::vector<ModRecord> adopt_all_detected();

    ModRecord import_mod(
        const std::filesystem::path& source_path,
        bool enable_after = false,
        ImportMode mode = ImportMode::Separate
    );
    // Imports every mod in the package, or only the one whose key is `only` (see DuplicateModError::package_key)
    ImportResult import_package(
        const std::filesystem::path& source_path,
        ImportMode mode,
        const std::string& only = ""
    );
    // Names of partner mods this enabled mod cannot work without and that are not enabled
    std::vector<std::string> missing_requirements(const ModRecord& mod) const;
    ModRecord install_or_update_from_github(
        const std::filesystem::path& archive_path,
        const std::string& preferred_id,
        const std::string& source_repo,
        const std::string& release_tag,
        const std::string& fallback_name = "",
        const std::string& fallback_author = "",
        bool enable_if_new = true
    );
    ModRecord enable_mod(const std::string& mod_id);
    ModRecord disable_mod(const std::string& mod_id);
    ModRecord toggle_mod(const std::string& mod_id);
    ModRecord repair_mod(const std::string& mod_id);
    void remove_mod(const std::string& mod_id);
    // Moves a mod directly above `before_id` ("" = end of list). Returns false if nothing changed.
    bool move_mod_before(const std::string& mod_id, const std::string& before_id);
    int disable_all_mods(); // 1-click Restore Vanilla

    // Presets & Shareable Co-op Loadouts
    void save_preset(const std::string& name);
    std::vector<std::string> apply_preset(const std::string& name); // returns preset mod ids that are no longer installed
    void delete_preset(const std::string& name);

    std::string export_loadout_code(const std::string& label = "") const;
    static LoadoutSpec parse_loadout_code(const std::string& raw);
    LoadoutDiff analyze_loadout(const LoadoutSpec& spec) const;
    std::vector<std::string> apply_loadout_order(const std::vector<std::string>& ordered_ids, const std::string& save_as_preset = "");

    // Cross-addon .flatdata (AZP3) table conflict analysis & auto-merger
    std::unordered_map<std::string, std::vector<AddonConflictInfo>> analyze_addon_conflicts() const;
    bool auto_merge_enabled() const { return auto_merge_enabled_; }
    void set_auto_merge_enabled(bool enabled);
    std::vector<std::string> merged_tables() const;

    // Universal Plugin Loader (dbghelp.dll -> gtmf_plugins/) status
    bool plugin_loader_active() const;
    int enabled_plugin_count() const;

    // Details panel: files a mod ships, where to browse them, and its editable settings files.
    // config_file_path only accepts settings files that belong to the mod.
    std::vector<ModFileInfo> list_mod_files(const std::string& mod_id) const;
    std::filesystem::path mod_browse_dir(const std::string& mod_id) const;
    std::filesystem::path config_file_path(const std::string& mod_id, const std::string& rel) const;
    void save_config_file_updates(
        const std::string& mod_id,
        const std::string& rel,
        const std::vector<ini::IniUpdate>& updates
    );

    // Storage & migration helpers
    uint64_t store_size_bytes() const;
    StoreMigrationResult migrate_store(const std::filesystem::path& new_store_dir);

    void rebuild_paths_cfgpack();

private:
    std::filesystem::path game_dir_;
    std::filesystem::path store_dir_;
    std::filesystem::path state_path_;
    ProcessChecker proc_checker_;
    LoaderBytesProvider loader_provider_;

    std::vector<ModRecord> mods_;
    std::vector<PresetRecord> presets_;
    bool auto_merge_enabled_ = true;
    bool plugin_loader_deployed_ = false;
    bool plugin_loader_backed_up_existing_ = false;

    ModRecord& get_mod_mut(const std::string& mod_id);
    ModRecord add_package(const ClassifiedPackage& cls, const std::string& source_note);
    int find_import_match(const ClassifiedPackage& cls) const; // index into mods_, or -1
    ModRecord replace_payload(
        const std::string& mod_id,
        const ClassifiedPackage& cls,
        const std::string& name,
        const std::string& author,
        const std::string& version,
        const std::string& source_repo,
        const std::string& installed_tag,
        const std::string& source_note
    );
    bool has_enabled_plugin_files() const;
    void sync_plugin_loader();
    bool find_vanilla_config(
        const std::vector<std::pair<std::string, uint32_t>>& vanilla_rows,
        const std::string& name,
        const std::string& loc,
        std::vector<uint8_t>& out_bytes
    ) const;
    bool sync_merged_patch(
        const std::vector<const ModRecord*>& enabled_addons,
        const std::vector<std::pair<std::string, uint32_t>>& vanilla_rows
    );
    void validate_game_dir() const;
    void ensure_store_dirs() const;
    void ensure_vanilla_paths_backup() const;
    void load_state();
    void save_state() const;
    void require_game_closed() const;

    std::string unique_id(const std::string& base) const;
    std::string unique_addon_folder(const std::string& base, const std::string& ignore_mod_id = "") const;
    void check_root_collisions(const std::string& mod_id, const std::vector<std::string>& files) const;
    void prune_empty_parents(const std::filesystem::path& dir) const;
};

} // namespace gtmf
