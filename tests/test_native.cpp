#include "../src/core/azcf.h"
#include "../src/core/azcf_merge.h"
#include "../src/core/azp3.h"
#include "../src/core/crash_reporter.h"
#include "../src/core/i18n_detect.h"
#include "../src/core/ini_config.h"
#include "../src/core/mod_manager.h"
#include "../src/core/steam_detect.h"
#include "../src/core/updater.h"
#include "../src/core/version.h"
#include "../third_party/miniz/miniz.h"

#include "../third_party/json/json.hpp"
#include <windows.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace gtmf;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAIL at line " << __LINE__ << ": " << #cond << "\n"; \
        return 1; \
    } \
} while (0)

namespace {

std::vector<uint8_t> read_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& b) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!b.empty()) f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

void write_text(const fs::path& p, const std::string& s) {
    write_bytes(p, std::vector<uint8_t>(s.begin(), s.end()));
}

std::string read_text(const fs::path& p) {
    auto b = read_bytes(p);
    return std::string(b.begin(), b.end());
}

std::vector<uint8_t> make_synthetic_paths() {
    azcf::Document doc;
    doc.name = "paths_gtmf";
    azcf::Block root;
    root.idx = 0; root.type = 0; root.children = {1};
    azcf::Block obj;
    obj.idx = 1; obj.name = "i_objman:objman"; obj.type = 2; obj.fmt = "su";
    obj.rows = {
        {azcf::Cell::make_str("data\\addons\\op_victory"), azcf::Cell::make_u32(4)},
        {azcf::Cell::make_str("data\\addons\\stal_donets"), azcf::Cell::make_u32(4)},
        {azcf::Cell::make_str("data\\oprum"), azcf::Cell::make_u32(3)},
    };
    doc.blocks = {root, obj};
    return azcf::write_azcf(doc);
}

std::vector<uint8_t> make_desc(const std::string& name, const std::string& authors, const std::string& path_id, uint32_t ver) {
    azcf::Document doc;
    doc.name = path_id + "_desc";
    azcf::Block root; root.idx = 0; root.type = 0; root.children = {1, 2, 3};
    azcf::Block upd; upd.idx = 1; upd.name = "i_updater:updater"; upd.type = 1;
    upd.kv = {
        {"path", azcf::Cell::make_str(path_id)},
        {"desc", azcf::Cell::make_str("")},
        {"authors", azcf::Cell::make_str(authors)},
        {"version", azcf::Cell::make_u32(ver)},
    };
    azcf::Block ldef; ldef.idx = 2; ldef.name = "loc_def"; ldef.type = 1;
    ldef.kv = {{"desc", azcf::Cell::make_str(name)}};
    azcf::Block lrus; lrus.idx = 3; lrus.name = "loc_rus"; lrus.type = 1;
    lrus.kv = {{"desc", azcf::Cell::make_str(name)}};
    doc.blocks = {root, upd, ldef, lrus};
    return azcf::write_azcf(doc);
}

// Build a valid minimal AZP3 .flatdata archive for testing conflict inspection
std::vector<uint8_t> make_flatdata(const std::vector<std::pair<std::string, std::string>>& entries) {
    uint32_t cnt = static_cast<uint32_t>(entries.size());
    uint32_t cap = 16;
    uint32_t toc_end = 0x40u + cap * 8u + cnt * 128u;
    std::vector<uint8_t> out(toc_end, 0);
    std::memcpy(out.data(), "AZP3", 4);
    std::memcpy(out.data() + 4, &cnt, 4);
    std::memcpy(out.data() + 8, &cap, 4);
    std::memcpy(out.data() + 16, &toc_end, 4);
    for (uint32_t i = 0; i < cnt; ++i) {
        size_t off = 0x40u + cap * 8u + static_cast<size_t>(i) * 128u;
        const auto& [nm, tp] = entries[i];
        std::memcpy(out.data() + off + 32, nm.data(), std::min<size_t>(nm.size(), 31));
        std::memcpy(out.data() + off + 64, tp.data(), std::min<size_t>(tp.size(), 31));
        std::memcpy(out.data() + off + 96, "loc_def", 7);
    }
    return out;
}

void write_zip(const fs::path& zip_path, const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
    mz_zip_archive z = {};
    mz_zip_writer_init_heap(&z, 0, 0);
    for (const auto& [name, data] : files) {
        mz_zip_writer_add_mem(&z, name.c_str(), data.data(), data.size(), MZ_DEFAULT_COMPRESSION);
    }
    void* buf = nullptr;
    size_t sz = 0;
    mz_zip_writer_finalize_heap_archive(&z, &buf, &sz);
    write_bytes(zip_path, std::vector<uint8_t>(static_cast<uint8_t*>(buf), static_cast<uint8_t*>(buf) + sz));
    mz_free(buf);
    mz_zip_writer_end(&z);
}

struct TempWorkspace {
    fs::path root;
    TempWorkspace() {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        root = fs::path(tmp) / (L"gtmf_mm_cpp_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
        fs::create_directories(root);
    }
    ~TempWorkspace() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

} // namespace

int main() {
    std::cout << std::unitbuf;
    try {
    std::cout << "=== GTMF Mod Manager Native C++17 Test Suite ===\n";

    // Test 1: AZCF round-trip on live game files (when present) + synthetic AZCF
    {
        auto syn = make_synthetic_paths();
        auto d1 = azcf::parse_azcf(syn);
        auto r1 = azcf::write_azcf(d1);
        auto d2 = azcf::parse_azcf(r1);
        CHECK(azcf::get_objman_rows(d1) == azcf::get_objman_rows(d2));

        fs::path live_game = fs::current_path().parent_path();
        for (const char* rel : {"data/paths.cfgpack", "data/addons/op_victory/desc.addpack", "data/addons/stal_donets/desc.addpack"}) {
            fs::path p = live_game / rel;
            if (!fs::is_regular_file(p)) continue;
            auto raw = read_bytes(p);
            auto a = azcf::parse_azcf(raw);
            auto rebuilt = azcf::write_azcf(a);
            auto b = azcf::parse_azcf(rebuilt);
            CHECK(a.name == b.name);
            CHECK(a.blocks.size() == b.blocks.size());
            for (size_t i = 0; i < a.blocks.size(); ++i) {
                CHECK(a.blocks[i].name == b.blocks[i].name);
                CHECK(a.blocks[i].type == b.blocks[i].type);
                CHECK(a.blocks[i].rows.size() == b.blocks[i].rows.size());
                CHECK(a.blocks[i].kv.size() == b.blocks[i].kv.size());
            }
            std::cout << "  [PASS] Live AZCF round-trip: " << rel << " (" << raw.size() << "B -> " << rebuilt.size() << "B)\n";
        }
    }

    // Test 2: Full lifecycle (gt3ext import, enable, reorder, AZP3 conflict detection, presets, Restore Vanilla)
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_bytes(gd / "data/addons/op_victory/desc.addpack", make_desc("DLC Operation Victory", "Graviteam", "ma_op_victory", 100));
        write_text(gd / "starter_x64.exe", "EXE");

        std::vector<std::string> running;
        ModManager mm(gd, st, [&]() { return running; });

        fs::path pkg_a = ws.root / "alpha.gt3ext";
        write_zip(pkg_a, {
            {"core/desc.addpack", make_desc("Alpha Tank Mod", "Modder A", "alpha_tank", 105)},
            {"core/shared/packed_data/tabs_alpha.flatdata", make_flatdata({{"ui_params", "config"}, {"techn_alpha", "config"}})},
        });

        fs::path pkg_b = ws.root / "beta.zip";
        write_zip(pkg_b, {
            {"beta_wrap/desc.addpack", make_desc("Beta UI Mod", "Modder B", "beta_ui", 210)},
            {"beta_wrap/shared/packed_data/tabs_beta.flatdata", make_flatdata({{"ui_params", "config"}, {"qbattle", "config"}})},
        });

        auto a = mm.import_mod(pkg_a);
        auto b = mm.import_mod(pkg_b);
        CHECK(a.name == "Alpha Tank Mod" && a.version == "v1.05" && a.kind == "addon" && !a.enabled);
        CHECK(b.name == "Beta UI Mod" && b.version == "v2.10" && b.kind == "addon");

        // Running-game guard blocks enable
        running = {"starter_x64.exe"};
        bool caught_running = false;
        try { mm.enable_mod(a.id); } catch (const GameRunningError&) { caught_running = true; }
        CHECK(caught_running);
        running.clear();

        mm.enable_mod(a.id);
        mm.enable_mod(b.id);
        auto rows = mm.get_registered_addon_paths();
        CHECK(rows.size() >= 2 && rows[0].first == "data\\addons\\alpha_tank" && rows[0].second == 6);
        CHECK(rows[1].first == "data\\addons\\beta_ui" && rows[1].second == 5);

        // Cross-addon .flatdata (AZP3) conflict detection!
        auto conflicts = mm.analyze_addon_conflicts();
        CHECK(conflicts.count(a.id) == 1 && conflicts[a.id][0].this_wins == true);
        CHECK(conflicts[a.id][0].shared_entries.size() == 1 && conflicts[a.id][0].shared_entries[0] == "ui_params");
        CHECK(conflicts.count(b.id) == 1 && conflicts[b.id][0].this_wins == false);

        // Save preset, move beta up, check priorities swap, then apply preset to restore order!
        mm.save_preset("AlphaFirst");
        CHECK(mm.move_mod_before(b.id, a.id));
        rows = mm.get_registered_addon_paths();
        CHECK(rows[0].first == "data\\addons\\beta_ui" && rows[0].second == 6);

        // Restore Vanilla
        int disabled = mm.disable_all_mods();
        CHECK(disabled == 2);
        CHECK(!fs::exists(gd / "data/addons/alpha_tank"));
        CHECK(!fs::exists(gd / "data/addons/beta_ui"));
        CHECK(fs::is_regular_file(gd / "data/addons/op_victory/desc.addpack"));

        // Apply saved preset -> re-enables both in AlphaFirst order!
        mm.apply_preset("AlphaFirst");
        rows = mm.get_registered_addon_paths();
        CHECK(rows[0].first == "data\\addons\\alpha_tank" && rows[0].second == 6);
        CHECK(rows[1].first == "data\\addons\\beta_ui" && rows[1].second == 5);

        std::cout << "  [PASS] Addon lifecycle, AZP3 conflict detection, presets, and Restore Vanilla\n";
    }

    // Test 3: DLL collisions, .ini preservation, adopting tiger2 + coop + trench_dig, zip-slip, repair
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_bytes(gd / "data/addons/tiger2/desc.addpack", make_desc("Tiger II Mod", "Custom Mod", "tiger2", 100));
        write_bytes(gd / "data/addons/tiger2/shared/packed_data/tabs_t2.flatdata", make_flatdata({{"techn_pz6b", "config"}}));
        write_text(gd / "dinput8.dll", "DLL_COOP");
        write_text(gd / "gtmf_coop_bridge.exe", "EXE_BRIDGE");
        write_text(gd / "gtmf_coop.ini", "[coop]\nhost_ip=127.0.0.1\n");
        write_text(gd / "winmm.dll", "DLL_TRENCH");
        write_text(gd / "gtmf_trench.ini", "[trench]\nstage1_sec=25\n");
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );
        auto det = mm.scan_unmanaged_mods();
        CHECK(det.size() == 3);
        mm.adopt_all_detected();
        CHECK(mm.scan_unmanaged_mods().empty());

        // Import colliding dinput8.dll mod
        fs::path alt_dir = ws.root / "alt_dll";
        write_text(alt_dir / "dinput8.dll", "DLL_ALT");
        auto alt = mm.import_mod(alt_dir);
        bool caught_col = false;
        try { mm.enable_mod(alt.id); } catch (const FileCollisionError&) { caught_col = true; }
        CHECK(caught_col);
        CHECK(read_text(gd / "dinput8.dll") == "DLL_COOP");

        // Edit gtmf_coop.ini -> disable -> verify removed -> re-enable -> verify edit preserved!
        write_text(gd / "gtmf_coop.ini", "[coop]\nhost_ip=10.0.0.77\n");
        mm.disable_mod("gtmf_coop");
        CHECK(!fs::exists(gd / "dinput8.dll"));
        CHECK(!fs::exists(gd / "gtmf_coop.ini"));
        mm.enable_mod("gtmf_coop");
        CHECK(read_text(gd / "gtmf_coop.ini").find("10.0.0.77") != std::string::npos);

        // Zip-slip guard
        fs::path bad_zip = ws.root / "evil.zip";
        write_zip(bad_zip, {{"../escape.dll", {'B', 'A', 'D'}}});
        bool caught_slip = false;
        try { mm.import_mod(bad_zip); } catch (const ModManagerError&) { caught_slip = true; }
        CHECK(caught_slip);

        // Health check + repair
        fs::remove_all(gd / "data/addons/tiger2");
        CHECK(mm.check_mod_health(mm.get_mod("tiger2")) == "missing_files");
        mm.repair_mod("tiger2");
        CHECK(mm.check_mod_health(mm.get_mod("tiger2")) == "ok");

        std::cout << "  [PASS] Adopt 3 mods, DLL collision guard, .ini sync, zip-slip, and repair\n";
    }

    // Test 4: Auto-updater semver comparison, BCrypt SHA-256 vectors, SHA256SUMS parsing, old-binary cleanup
    {
        CHECK(updater::is_newer_version("1.0.0", "v1.1.0") == true);
        CHECK(updater::is_newer_version("1.1.0", "v1.1.0") == false);
        CHECK(updater::is_newer_version("1.1.0", "v1.0.9") == false);
        CHECK(updater::is_newer_version("1.2.0", "v1.10.0") == true);
        CHECK(updater::is_newer_version("1.9.9", "v2.0.0") == true);
        CHECK(updater::is_newer_version("1.1.0", "not-a-ver") == false);

        TempWorkspace ws;
        fs::path empty_f = ws.root / "empty.bin";
        fs::path abc_f = ws.root / "abc.bin";
        write_text(empty_f, "");
        write_text(abc_f, "abc");
        CHECK(updater::sha256_file(empty_f) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        CHECK(updater::sha256_file(abc_f) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

        std::string sums =
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  GTMF-Mod-Manager.exe\r\n"
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 *other.zip\n";
        CHECK(updater::parse_sha256sums(sums, "GTMF-Mod-Manager.exe") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(updater::parse_sha256sums(sums, "missing.exe").empty());

        fs::path fake_exe = ws.root / "GTMF-Mod-Manager.exe";
        fs::path fake_old = ws.root / "GTMF-Mod-Manager.exe.old";
        write_text(fake_exe, "NEW");
        write_text(fake_old, "OLD");
        updater::cleanup_old_binary(fake_exe);
        CHECK(!fs::exists(fake_old));
        CHECK(fs::is_regular_file(fake_exe));

        std::cout << "  [PASS] Auto-updater semver, BCrypt SHA-256, SHA256SUMS parser, and cleanup\n";
    }

    // Test 5: Optional gtmf_mod.json manifest (stripped from deploy) + safe storage folder migration
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st1 = ws.root / "store_c";
        fs::path st2 = ws.root / "store_e";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(gd, st1, []() { return std::vector<std::string>{}; });

        // Import DLL zip with gtmf_mod.json
        fs::path dll_zip = ws.root / "custom_hook.zip";
        std::string mf = R"({"id":"trench_fx","name":"Trench FX Hook","author":"Jacob","version":"v0.4.2"})";
        write_zip(dll_zip, {
            {"gtmf_mod.json", std::vector<uint8_t>(mf.begin(), mf.end())},
            {"version.dll", {'M', 'Z', '1', '2'}},
            {"trench_fx.ini", {'[', 'f', 'x', ']'}},
        });

        auto rec = mm.import_mod(dll_zip, true);
        CHECK(rec.id == "trench_fx");
        CHECK(rec.name == "Trench FX Hook");
        CHECK(rec.authors == "Jacob");
        CHECK(rec.version == "v0.4.2");
        CHECK(fs::is_regular_file(gd / "version.dll"));
        CHECK(!fs::exists(gd / "gtmf_mod.json")); // NEVER deployed into game root!
        CHECK(mm.store_size_bytes() > 0);

        // Reject unsafe migration targets (inside game dir, or nested inside old store)
        bool rejected_game = false;
        try { mm.migrate_store(gd / "bad_store"); } catch (const ModManagerError&) { rejected_game = true; }
        CHECK(rejected_game);

        bool rejected_nested = false;
        try { mm.migrate_store(st1 / "nested"); } catch (const ModManagerError&) { rejected_nested = true; }
        CHECK(rejected_nested);

        // Safe migration from st1 -> st2
        auto mres = mm.migrate_store(st2);
        CHECK(!mres.connected_existing);
        CHECK(fs::is_regular_file(st2 / "state.json"));
        CHECK(fs::is_regular_file(st2 / "backups/paths.cfgpack.vanilla"));
        CHECK(fs::is_regular_file(st2 / "mods/trench_fx/root/version.dll"));
        CHECK(!fs::exists(st1));

        // Disabling & re-enabling after migration works seamlessly!
        mm.disable_mod("trench_fx");
        CHECK(!fs::exists(gd / "version.dll"));
        mm.enable_mod("trench_fx");
        CHECK(fs::is_regular_file(gd / "version.dll"));

        // Connecting to an existing library (st2) from a fresh store (st3) loads without overwriting!
        fs::path st3 = ws.root / "store_fresh";
        ModManager mm2(gd, st3, []() { return std::vector<std::string>{}; });
        CHECK(mm2.mods().empty());
        auto cres = mm2.migrate_store(st2);
        CHECK(cres.connected_existing);
        CHECK(mm2.mods().size() == 1 && mm2.mods()[0].id == "trench_fx");

        std::cout << "  [PASS] gtmf_mod.json manifest, deploy stripping, and safe storage migration\n";
    }

    // Test 6: Manual-installer helper filtering (tiger2 release zip) + GitHub in-place update preserving .ini & order
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );

        // Simulate exact propst-design/gtmf-tiger2 v0.1.1 release zip (includes install_tiger2.exe + .bat + README!)
        fs::path t2_zip = ws.root / "gtmf-tiger2-v0.1.1.zip";
        write_zip(t2_zip, {
            {"data/addons/tiger2/desc.addpack", make_desc("Tiger II (Pz.Kpfw. VI Ausf. B) Mod", "Custom Mod", "tiger2", 100)},
            {"data/addons/tiger2/shared/packed_data/tabs_tiger2.flatdata", make_flatdata({{"techn_pz6b", "config"}})},
            {"install_tiger2.exe", {'M', 'Z', 'I', 'N'}},
            {"install_tiger2.bat", {'@', 'e', 'c', 'h', 'o'}},
            {"uninstall_tiger2.bat", {'@', 'e', 'c', 'h', 'o'}},
            {"README_TIGER2.md", {'#', ' ', 'T', '2'}},
        });
        auto t2 = mm.install_or_update_from_github(t2_zip, "tiger2", "propst-design/gtmf-tiger2", "v0.1.1", "Tiger II Mod", "propst-design", true);
        CHECK(t2.kind == "addon"); // Pure ADDON, NOT polluted into hybrid by install_tiger2.exe!
        CHECK(t2.root_files.empty());
        CHECK(!fs::exists(gd / "install_tiger2.exe"));
        CHECK(!fs::exists(gd / "README_TIGER2.md"));
        CHECK(fs::is_regular_file(gd / "data/addons/tiger2/desc.addpack"));

        // Simulate propst-design/gtmf-coop v0.1.1 -> user edits gtmf_coop.ini -> in-place update to v0.2.0!
        fs::path coop_v1 = ws.root / "gtmf-coop-v0.1.1.zip";
        write_zip(coop_v1, {
            {"dinput8.dll", {'V', '1', '0', '0'}},
            {"gtmf_coop_bridge.exe", {'B', 'R', '1'}},
            {"gtmf_coop.ini", {'[', 'c', 'o', 'o', 'p', ']', '\n', 'i', 'p', '=', '1', '\n'}},
            {"README_COOP.md", {'#', ' ', 'C'}},
            {"uninstall_coop.bat", {'@', 'e'}},
        });
        auto c1 = mm.install_or_update_from_github(coop_v1, "gtmf_coop", "propst-design/gtmf-coop", "v0.1.1", "GTMF Co-op", "propst-design", true);
        CHECK(c1.kind == "dll" && c1.enabled && c1.installed_tag == "v0.1.1");
        CHECK(!fs::exists(gd / "uninstall_coop.bat"));
        CHECK(read_text(gd / "dinput8.dll") == "V100");

        // User edits gtmf_coop.ini with their WAN IP
        write_text(gd / "gtmf_coop.ini", "[coop]\nhost_ip=203.0.113.99\n");

        // Update in place to v0.2.0
        fs::path coop_v2 = ws.root / "gtmf-coop-v0.2.0.zip";
        write_zip(coop_v2, {
            {"dinput8.dll", {'V', '2', '0', '0'}},
            {"gtmf_coop_bridge.exe", {'B', 'R', '2'}},
            {"gtmf_coop.ini", {'[', 'c', 'o', 'o', 'p', ']', '\n', 'i', 'p', '=', '0', '\n'}},
        });
        auto c2 = mm.install_or_update_from_github(coop_v2, "gtmf_coop", "propst-design/gtmf-coop", "v0.2.0", "GTMF Co-op", "propst-design", true);
        CHECK(mm.mods().size() == 2); // Updated in place, NOT duplicated!
        CHECK(c2.id == "gtmf_coop" && c2.installed_tag == "v0.2.0" && c2.enabled);
        CHECK(read_text(gd / "dinput8.dll") == "V200");
        CHECK(read_text(gd / "gtmf_coop.ini").find("203.0.113.99") != std::string::npos); // User config preserved!

        std::cout << "  [PASS] Manual helper filtering (tiger2) and GitHub in-place mod update with .ini preservation\n";
    }

    // Test 7: 3-Way AZCF Auto-Merger (two competing vehicle mods: tiger2 + jagdtiger)
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        // Build realistic vanilla ui_params (unique col0 'techns' + non-unique col0 'managed') & ammo (named child subtrees)
        auto make_ui_params = [](float pz6h1_armor, bool add_pz6b, bool add_jgdtgr) {
            azcf::Document doc;
            doc.name = "ui_params";
            azcf::Block root; root.idx = 0; root.type = 0; root.children = {1, 2};
            azcf::Block techns; techns.idx = 1; techns.name = "techns"; techns.type = 2; techns.fmt = "sf";
            techns.rows.push_back({azcf::Cell::make_str("pz6h1"), azcf::Cell::make_f32(pz6h1_armor)});
            if (add_pz6b)   techns.rows.push_back({azcf::Cell::make_str("pz6b"),   azcf::Cell::make_f32(185.0f)});
            if (add_jgdtgr) techns.rows.push_back({azcf::Cell::make_str("jgdtgr"), azcf::Cell::make_f32(250.0f)});

            // Non-unique col0 table (duplicates 'shared_grp' like vanilla ui_params/managed & qbattle/ccombat)
            azcf::Block managed; managed.idx = 2; managed.name = "managed"; managed.type = 2; managed.fmt = "ss";
            managed.rows.push_back({azcf::Cell::make_str("shared_grp"), azcf::Cell::make_str("pz6h1_a")});
            managed.rows.push_back({azcf::Cell::make_str("shared_grp"), azcf::Cell::make_str("pz6h1_b")});
            if (add_pz6b)   managed.rows.push_back({azcf::Cell::make_str("pz6b"),   azcf::Cell::make_str("tiger2_ui")});
            if (add_jgdtgr) managed.rows.push_back({azcf::Cell::make_str("jgdtgr"), azcf::Cell::make_str("jgdtgr_ui")});

            doc.blocks = {root, techns, managed};
            return azcf::write_azcf(doc);
        };

        auto make_ammo = [](bool add_pz6b, bool add_jgdtgr) {
            azcf::Document doc;
            doc.name = "ammo";
            azcf::Block root; root.idx = 0; root.type = 0; root.children = {1};
            azcf::Block v1; v1.idx = 1; v1.name = "pz6h1"; v1.type = 1; v1.children = {2};
            azcf::Block v1d; v1d.idx = 2; v1d.name = "default"; v1d.type = 2; v1d.fmt = "su";
            v1d.rows.push_back({azcf::Cell::make_str("kwk36_ap"), azcf::Cell::make_u32(46)});
            doc.blocks = {root, v1, v1d};

            auto add_veh = [&](const std::string& vname, const std::string& shell, uint32_t cnt) {
                uint32_t bi = static_cast<uint32_t>(doc.blocks.size());
                doc.blocks[0].children.push_back(bi);
                azcf::Block vb; vb.idx = bi; vb.name = vname; vb.type = 1; vb.children = {bi + 1};
                azcf::Block db; db.idx = bi + 1; db.name = "default"; db.type = 2; db.fmt = "su";
                db.rows.push_back({azcf::Cell::make_str(shell), azcf::Cell::make_u32(cnt)});
                doc.blocks.push_back(vb);
                doc.blocks.push_back(db);
            };
            if (add_pz6b)   add_veh("pz6b",   "kwk43_ap", 50);
            if (add_jgdtgr) add_veh("jgdtgr", "pak44_ap", 22);
            return azcf::write_azcf(doc);
        };

        // Write vanilla base tabs.flatdata
        azp3::write_azp3(gd / "data/common/shared/packed_data/tabs.flatdata", {
            {"ui_params", "config", "loc_def", make_ui_params(100.0f, false, false)},
            {"ammo",      "config", "loc_def", make_ammo(false, false)},
        });

        // Build Mod 1 (Tiger II: adds pz6b + tweaks pz6h1 armor to 105)
        fs::path m1_dir = ws.root / "mod_tiger2";
        write_bytes(m1_dir / "desc.addpack", make_desc("Tiger II Mod", "Author A", "tiger2", 100));
        azp3::write_azp3(m1_dir / "shared/packed_data/tabs_tiger2.flatdata", {
            {"ui_params", "config", "loc_def", make_ui_params(105.0f, true, false)},
            {"ammo",      "config", "loc_def", make_ammo(true, false)},
        });

        // Build Mod 2 (Jagdtiger: adds jgdtgr + tweaks pz6h1 armor to 115)
        fs::path m2_dir = ws.root / "mod_jagdtiger";
        write_bytes(m2_dir / "desc.addpack", make_desc("Jagdtiger Mod", "Author B", "jagdtiger", 100));
        azp3::write_azp3(m2_dir / "shared/packed_data/tabs_jgdtgr.flatdata", {
            {"ui_params", "config", "loc_def", make_ui_params(115.0f, false, true)},
            {"ammo",      "config", "loc_def", make_ammo(false, true)},
        });

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );
        auto r1 = mm.import_mod(m1_dir, true);
        auto r2 = mm.import_mod(m2_dir, true);

        // r1 sits at index 0 (higher priority: 6), r2 at index 1 (lower priority: 5), _gtmf_merged at row 0 (priority 7)!
        auto rows = mm.get_registered_addon_paths();
        CHECK(rows.size() >= 3);
        CHECK(rows[0].first == "data\\addons\\_gtmf_merged" && rows[0].second == 7);
        CHECK(rows[1].first == "data\\addons\\tiger2" && rows[1].second == 6);
        CHECK(rows[2].first == "data\\addons\\jagdtiger" && rows[2].second == 5);
        CHECK(mm.scan_unmanaged_mods().empty()); // _gtmf_merged never reported as unmanaged!

        auto mt = mm.merged_tables();
        CHECK(mt.size() == 2 && mt[0] == "ammo" && mt[1] == "ui_params");

        // Verify merged ui_params contains BOTH pz6b AND jgdtgr, and higher-priority r1 (105.0f) won the pz6h1 tie!
        fs::path merged_pack = gd / "data/addons/_gtmf_merged/shared/packed_data/tabs_merged.flatdata";
        std::vector<uint8_t> ui_raw, ammo_raw;
        CHECK(azp3::find_and_extract(merged_pack, "ui_params", "config", "loc_def", ui_raw));
        CHECK(azp3::find_and_extract(merged_pack, "ammo", "config", "loc_def", ammo_raw));

        auto ui_doc = azcf::parse_azcf(ui_raw);
        CHECK(ui_doc.blocks[1].rows.size() == 3); // pz6h1 + jgdtgr + pz6b
        CHECK(ui_doc.blocks[2].rows.size() == 4); // 2 vanilla shared_grp + jgdtgr + pz6b
        float pz6h1_arm = 0.0f;
        bool has_pz6b = false, has_jgdtgr = false;
        for (const auto& r : ui_doc.blocks[1].rows) {
            if (r[0].str_val == "pz6h1") pz6h1_arm = r[1].f_val;
            if (r[0].str_val == "pz6b") has_pz6b = true;
            if (r[0].str_val == "jgdtgr") has_jgdtgr = true;
        }
        CHECK(has_pz6b && has_jgdtgr && pz6h1_arm == 105.0f);

        // Verify merged ammo contains BOTH pz6b AND jgdtgr child subtrees!
        auto ammo_doc = azcf::parse_azcf(ammo_raw);
        bool ammo_pz6b = false, ammo_jgdtgr = false;
        for (uint32_t ci : ammo_doc.blocks[0].children) {
            if (ammo_doc.blocks[ci].name == "pz6b") ammo_pz6b = true;
            if (ammo_doc.blocks[ci].name == "jgdtgr") ammo_jgdtgr = true;
        }
        CHECK(ammo_pz6b && ammo_jgdtgr);

        // Conflict analysis marks them auto_merged == true
        auto conf = mm.analyze_addon_conflicts();
        CHECK(conf.count(r1.id) == 1 && conf[r1.id][0].auto_merged == true);

        // Move jagdtiger ABOVE tiger2 -> tie-break flips to 115.0f while STILL keeping both tanks!
        CHECK(mm.move_mod_before(r2.id, r1.id));
        CHECK(azp3::find_and_extract(merged_pack, "ui_params", "config", "loc_def", ui_raw));
        ui_doc = azcf::parse_azcf(ui_raw);
        for (const auto& r : ui_doc.blocks[1].rows) {
            if (r[0].str_val == "pz6h1") pz6h1_arm = r[1].f_val;
        }
        CHECK(pz6h1_arm == 115.0f && ui_doc.blocks[1].rows.size() == 3);

        // Toggle Auto-Merge OFF -> _gtmf_merged cleanly deleted & removed from paths.cfgpack
        mm.set_auto_merge_enabled(false);
        CHECK(!fs::exists(gd / "data/addons/_gtmf_merged"));
        CHECK(mm.merged_tables().empty());

        // Toggle back ON, then disable one mod -> _gtmf_merged auto-cleaned since no conflict remains
        mm.set_auto_merge_enabled(true);
        CHECK(fs::is_regular_file(merged_pack));
        mm.disable_mod(r2.id);
        CHECK(!fs::exists(gd / "data/addons/_gtmf_merged"));

        std::cout << "  [PASS] 3-Way AZCF Auto-Merger (two vehicle mods merged, priority tie-breaks, clean toggle/cleanup)\n";
    }

    // Test 8: Universal Plugin Loader (dbghelp.dll) auto-deploy, LIVE LoadLibrary + gtmf_plugin_init, and auto-cleanup
    {
        fs::path built_loader = fs::current_path() / "build/dbghelp.dll";
        fs::path dummy_dll = fs::current_path() / "build/tests/dummy_plugin.dll";
        CHECK(fs::is_regular_file(built_loader));
        CHECK(fs::is_regular_file(dummy_dll));
        auto loader_bytes = read_bytes(built_loader);
        auto dummy_bytes = read_bytes(dummy_dll);

        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            [&]() { return loader_bytes; }
        );

        // Package dummy_plugin.dll with gtmf_mod.json kind="plugin"
        fs::path p1_zip = ws.root / "dummy_plugin_mod.zip";
        std::string mf1 = R"({"id":"dummy_plugin","name":"Dummy Gameplay Plugin","author":"Test","version":"v1.0.0","kind":"plugin"})";
        write_zip(p1_zip, {
            {"gtmf_mod.json", std::vector<uint8_t>(mf1.begin(), mf1.end())},
            {"dummy_plugin.dll", dummy_bytes},
            {"dummy_plugin.ini", {'[', 'o', 'p', 't', ']', '\n', 'x', '=', '1', '\n'}},
        });

        // Package a second .asi plugin (auto-detected as kind="plugin" even without gtmf_mod.json!)
        fs::path p2_zip = ws.root / "camera_tweak.zip";
        write_zip(p2_zip, {
            {"camera_tweak.asi", {'N', 'O', 'P', 'E'}},
        });

        auto r1 = mm.import_mod(p1_zip, false);
        auto r2 = mm.import_mod(p2_zip, false);
        CHECK(r1.kind == "plugin" && r2.kind == "plugin");
        CHECK(!fs::exists(gd / "dbghelp.dll")); // Standby until enabled!
        CHECK(!mm.plugin_loader_active());

        // Enable Plugin 1 -> dbghelp.dll auto-deployed!
        mm.enable_mod(r1.id);
        CHECK(mm.plugin_loader_active());
        CHECK(mm.enabled_plugin_count() == 1);
        CHECK(fs::is_regular_file(gd / "dbghelp.dll"));
        CHECK(fs::is_regular_file(gd / "gtmf_plugins/dummy_plugin/dummy_plugin.dll"));
        CHECK(mm.check_mod_health(mm.get_mod(r1.id)) == "ok");

        // LIVE test: load our real compiled dbghelp.dll -> verify it loads dummy_plugin.dll, invokes gtmf_plugin_init, and logs!
        HMODULE hLoader = LoadLibraryW((gd / "dbghelp.dll").c_str());
        CHECK(hLoader != nullptr);
        using FnVer = const char*(__cdecl*)();
        auto fn_ver = reinterpret_cast<FnVer>(GetProcAddress(hLoader, "gtmf_plugin_loader_version"));
        CHECK(fn_ver != nullptr && std::string(fn_ver()) == kAppVersion);

        // Wait up to 3s for background loader thread to invoke dummy_plugin's gtmf_plugin_init
        fs::path marker = gd / "gtmf_plugins/dummy_plugin/init_ok.txt";
        for (int i = 0; i < 60 && !fs::is_regular_file(marker); ++i) Sleep(50);
        CHECK(fs::is_regular_file(marker));
        CHECK(read_text(marker) == std::string("OK:") + kAppVersion);
        CHECK(fs::is_regular_file(gd / "gtmf_plugins/loader.log"));
        CHECK(read_text(gd / "gtmf_plugins/loader.log").find("Hello from dummy_plugin") != std::string::npos);

        // Verify forwarded Win32 dbghelp.dll export works cleanly
        using FnSymSetOptions = DWORD(WINAPI*)(DWORD);
        auto fn_sym = reinterpret_cast<FnSymSetOptions>(GetProcAddress(hLoader, "SymSetOptions"));
        CHECK(fn_sym != nullptr);
        (void)fn_sym(0);

        // Unload both dummy_plugin and dbghelp before cleanup test
        if (HMODULE hPlug = GetModuleHandleW(L"dummy_plugin.dll")) FreeLibrary(hPlug);
        FreeLibrary(hLoader);
        // Remove marker written by dummy_plugin so pruning check is clean
        std::error_code ec;
        fs::remove(marker, ec);

        // Disable Plugin 1 -> dbghelp.dll auto-removed and gtmf_plugins/ cleaned!
        mm.disable_mod(r1.id);
        CHECK(!mm.plugin_loader_active());
        CHECK(!fs::exists(gd / "dbghelp.dll"));
        CHECK(!fs::exists(gd / "gtmf_plugins"));

        std::cout << "  [PASS] Universal Plugin Loader (dbghelp.dll live LoadLibrary, gtmf_plugin_init, Win32 forwarding, auto-cleanup)\n";
    }

    // Test 9: Adopted / desc.addpack legacy version update detection (v1.00 vs GitHub v0.x.y)
    {
        // Adopted addon with desc.addpack placeholder "v1.00" must flag GitHub v0.2.1 as an available update
        CHECK(gtmf::updater::is_untracked_legacy_version("", "v1.00", "Adopted from existing install"));
        CHECK(gtmf::updater::is_mod_update_available("", "v1.00", "Adopted from existing install", "v0.2.1"));
        CHECK(gtmf::updater::is_mod_update_available("", "v1.00", "Adopted from existing install", "v0.1.0"));
        // Manual zip import without gtmf_mod.json (also falls back to desc.addpack "v1.00") must also flag update
        CHECK(gtmf::updater::is_mod_update_available("", "v1.00", "Zip import", "v0.2.1"));
        // Manual zip import WITH real gtmf_mod.json semver compares accurately
        CHECK(!gtmf::updater::is_untracked_legacy_version("", "v0.2.1", "Zip import"));
        CHECK(!gtmf::updater::is_mod_update_available("", "v0.2.1", "Zip import", "v0.2.1"));
        CHECK(gtmf::updater::is_mod_update_available("", "v0.2.0", "Zip import", "v0.2.1"));
        // GitHub-tracked installs compare strictly by installed_tag
        CHECK(!gtmf::updater::is_untracked_legacy_version("v0.2.1", "v1.00", "GitHub: propst-design/gtmf-tiger2"));
        CHECK(!gtmf::updater::is_mod_update_available("v0.2.1", "v1.00", "GitHub: propst-design/gtmf-tiger2", "v0.2.1"));
        CHECK(gtmf::updater::is_mod_update_available("v0.2.0", "v1.00", "GitHub: propst-design/gtmf-tiger2", "v0.2.1"));
        CHECK(!gtmf::updater::is_mod_update_available("v0.2.1", "v1.00", "GitHub: propst-design/gtmf-tiger2", ""));
        std::cout << "  [PASS] Adopted & legacy desc.addpack version update detection\n";
    }

    // Test 10: Update All candidate matching, collection order, and sequential batch update flow
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );

        // 1. Enabled DLL mod (has custom .ini edit)
        fs::path coop_v1 = ws.root / "coop_v1.zip";
        write_zip(coop_v1, {
            {"dinput8.dll", {'C', '1'}},
            {"gtmf_coop.ini", {'[', 'c', ']', '\n', 'i', 'p', '=', '1', '\n'}},
        });
        mm.install_or_update_from_github(coop_v1, "gtmf_coop", "propst-design/gtmf-coop", "v0.1.0", "GTMF Co-op", "propst-design", true);
        write_text(gd / "gtmf_coop.ini", "[c]\nip=9.9.9.9\n");

        // 2. Disabled DLL mod (must stay disabled after batch update)
        fs::path trench_v1 = ws.root / "trench_v1.zip";
        write_zip(trench_v1, {
            {"winmm.dll", {'T', '1'}},
            {"gtmf_trench.ini", {'[', 't', ']', '\n'}},
        });
        mm.install_or_update_from_github(trench_v1, "gtmf_trench_dig", "propst-design/gtmf-trench-dig", "v0.1.0", "Trench Dig", "propst-design", false);

        // 3. Enabled Addon mod (adopted legacy v1.00 version)
        fs::path t2_v1 = ws.root / "t2_v1.zip";
        write_zip(t2_v1, {
            {"data/addons/tiger2/desc.addpack", make_desc("Tiger II Mod", "Author", "tiger2", 100)},
            {"data/addons/tiger2/shared/packed_data/tabs_t2.flatdata", make_flatdata({{"techn_pz6b", "config"}})},
        });
        mm.import_mod(t2_v1, true);

        // 4. Up-to-date mod + 5. Local-only mod not in catalog
        fs::path gore_v1 = ws.root / "gore_v1.zip";
        write_zip(gore_v1, {
            {"data/addons/gore_mod/desc.addpack", make_desc("Gore Mod", "Author", "gore_mod", 100)},
            {"data/addons/gore_mod/shared/packed_data/tabs_g.flatdata", make_flatdata({{"parts", "config"}})},
        });
        mm.install_or_update_from_github(gore_v1, "gore_mod", "propst-design/gtmf-gore-mod", "v1.2.0", "Gore Mod", "propst-design", true);

        fs::path local_v1 = ws.root / "local_mod.zip";
        write_zip(local_v1, {{"local_hook.dll", {'L', '1'}}});
        mm.import_mod(local_v1, false);

        // Build mock catalog
        fs::path coop_v2 = ws.root / "coop_v2.zip";
        write_zip(coop_v2, {
            {"dinput8.dll", {'C', '2'}},
            {"gtmf_coop.ini", {'[', 'c', ']', '\n', 'i', 'p', '=', '0', '\n'}},
        });
        fs::path trench_v2 = ws.root / "trench_v2.zip";
        write_zip(trench_v2, {
            {"winmm.dll", {'T', '2'}},
            {"gtmf_trench.ini", {'[', 't', ']', '\n'}},
        });
        fs::path t2_v2 = ws.root / "t2_v2.zip";
        write_zip(t2_v2, {
            {"data/addons/tiger2/desc.addpack", make_desc("Tiger II Mod", "Author", "tiger2", 100)},
            {"data/addons/tiger2/shared/packed_data/tabs_t2.flatdata", make_flatdata({{"techn_pz6b", "config"}})},
        });

        std::vector<updater::CatalogModEntry> catalog = {
            {"gtmf_coop", "propst-design/gtmf-coop", "GTMF Co-op", "dll", "propst-design", "", true, "v0.2.0", "", "coop_v2.zip", "https://example.invalid/coop_v2.zip", 100, ""},
            {"gtmf_trench_dig", "propst-design/gtmf-trench-dig", "Trench Dig", "dll", "propst-design", "", true, "v0.2.0", "", "trench_v2.zip", "https://example.invalid/trench_v2.zip", 100, ""},
            {"tiger2", "propst-design/gtmf-tiger2", "Tiger II Mod", "addon", "propst-design", "", true, "v0.3.0", "", "t2_v2.zip", "https://example.invalid/t2_v2.zip", 100, ""},
            {"gore_mod", "propst-design/gtmf-gore-mod", "Gore Mod", "addon", "propst-design", "", true, "v1.2.0", "", "gore_v1.zip", "https://example.invalid/gore_v1.zip", 100, ""},
            {"offline_mod", "propst-design/offline-mod", "Offline Mod", "addon", "propst-design", "", true, "v2.0.0", "", "", "", 0, "offline"},
        };

        // Matching helper checks: source_repo (case-insensitive) takes precedence over id, fallback to id, nullptr for unknown
        const auto* matched_repo = updater::find_catalog_entry_for_mod(catalog, "wrong_id", "PROPST-DESIGN/GTMF-COOP");
        CHECK(matched_repo != nullptr && matched_repo->id == "gtmf_coop");
        const auto* matched_id = updater::find_catalog_entry_for_mod(catalog, "TIGER2", "");
        CHECK(matched_id != nullptr && matched_id->repo == "propst-design/gtmf-tiger2");
        CHECK(updater::find_catalog_entry_for_mod(catalog, "local_mod", "") == nullptr);

        auto build_candidates = [&]() {
            std::vector<updater::ModUpdateCandidate> cands;
            for (const auto& m : mm.mods()) {
                cands.push_back({m.id, m.name, m.source_repo, m.installed_tag, m.version, m.source_note});
            }
            return cands;
        };

        auto queue = updater::collect_updatable_mods(build_candidates(), catalog);
        CHECK(queue.size() == 3);
        CHECK(queue[0].mod_id == "gtmf_coop" && queue[0].catalog_entry.latest_tag == "v0.2.0");
        CHECK(queue[1].mod_id == "gtmf_trench_dig" && queue[1].catalog_entry.latest_tag == "v0.2.0");
        CHECK(queue[2].mod_id == "tiger2" && queue[2].catalog_entry.latest_tag == "v0.3.0");

        // Simulate sequential batch execution
        std::unordered_map<std::string, fs::path> mock_downloads = {
            {"propst-design/gtmf-coop", coop_v2},
            {"propst-design/gtmf-trench-dig", trench_v2},
            {"propst-design/gtmf-tiger2", t2_v2},
        };
        for (const auto& item : queue) {
            mm.install_or_update_from_github(
                mock_downloads.at(item.catalog_entry.repo),
                item.mod_id,
                item.catalog_entry.repo,
                item.catalog_entry.latest_tag,
                item.catalog_entry.name,
                item.catalog_entry.author,
                true
            );
        }

        CHECK(mm.mods().size() == 5);
        CHECK(mm.mods()[0].id == "gtmf_coop" && mm.mods()[0].installed_tag == "v0.2.0" && mm.mods()[0].enabled);
        CHECK(mm.mods()[1].id == "gtmf_trench_dig" && mm.mods()[1].installed_tag == "v0.2.0" && !mm.mods()[1].enabled);
        CHECK(mm.mods()[2].id == "tiger2" && mm.mods()[2].installed_tag == "v0.3.0" && mm.mods()[2].enabled);
        CHECK(read_text(gd / "dinput8.dll") == "C2");
        CHECK(read_text(gd / "gtmf_coop.ini").find("9.9.9.9") != std::string::npos);
        CHECK(!fs::exists(gd / "winmm.dll"));
        CHECK(updater::collect_updatable_mods(build_candidates(), catalog).empty());

        std::cout << "  [PASS] Update All candidate matching, order, .ini/disabled preservation, and batch flow\n";
    }

    // Test 11: Privacy scrubber, post-session crash/desync detection, and diagnostic bundle builder
    {
        // 1. Privacy scrubber checks
        std::string dirty =
            "User name:               wrrr0\n"
            "Computer name:           DESKTOP-HIL6JRH\n"
            "Path: C:\\Users\\wrrr0\\Documents\\gtmf_coop\\test.txt\n"
            "Alt: C:/Users/Alice/Desktop/log.txt\n"
            "Peer WAN: 203.0.113.42 LAN: 192.168.1.55 Loopback: 127.0.0.1 Any: 0.0.0.0\n"
            "same Windows C runtime: 10.0.26100.10248 v1.6.0\n"
            "Email: player.one@example.com Steam: 76561198012345678\n";
        std::string clean = crash::scrub_diagnostic_text(dirty, "wrrr0");
        CHECK(clean.find("wrrr0") == std::string::npos);
        CHECK(clean.find("DESKTOP-HIL6JRH") == std::string::npos);
        CHECK(clean.find("Alice") == std::string::npos);
        CHECK(clean.find("203.0.113.42") == std::string::npos);
        CHECK(clean.find("192.168.1.55") == std::string::npos);
        CHECK(clean.find("player.one@example.com") == std::string::npos);
        CHECK(clean.find("76561198012345678") == std::string::npos);
        CHECK(clean.find("127.0.0.1") != std::string::npos);
        CHECK(clean.find("0.0.0.0") != std::string::npos);
        CHECK(clean.find("10.0.26100.10248") != std::string::npos);
        CHECK(clean.find("v1.6.0") != std::string::npos);

        // Names with spaces/apostrophes, bare names, and player names in the co-op and engine logs
        std::string names = crash::scrub_diagnostic_text(
            "C:\\Users\\John Smith\\Documents\\a.txt loaded\r\n"
            "\"C:/Users/Mary O'Brien\" missing\r\n"
            "C:\\\\Users\\\\Anna Maria Lopez\\\\x.log\r\n"
            "cwd C:\\Users\\Jane Doe\r\n"
            "save owner Zelda_99 ok, Zelda_991 kept\r\n"
            "Peer HELLO from 'Bob K' (role=HOST, ver=5)\r\n"
            "Lockstep active changed: 0 -> 1 (role=CLIENT, peer=Carl, step=50ms, delay=4)\r\n"
            "Lockstep active changed: 0 -> 1 (role=CLIENT, peer=Dora)\r\n"
            "spawned: \"x.exe\" --slot 0 --name \"Erik\" --delay 4\r\n"
            "player_name=Fred\r\n"
            "Found cur profile 'Greta' (cloud)!\r\n"
            "last line\r\n", "Zelda_99");
        for (const char* leak : {"John", "Smith", "Mary", "Brien", "Anna", "Lopez", "Jane", "Doe", "Bob", "Carl", "Dora", "Erik", "Fred", "Greta"})
            CHECK(names.find(leak) == std::string::npos);
        CHECK(names.find("Zelda_99 ") == std::string::npos);
        for (const char* keep : {"\\Documents\\a.txt loaded\r\n", "Zelda_991 kept", "(role=HOST, ver=5)", ", step=50ms, delay=4)", "--delay 4", "last line\r\n"})
            CHECK(names.find(keep) != std::string::npos);

        // Non-UTF-8 logs and characters cut at a length limit must not throw or produce bad JSON
        {
            TempWorkspace wsu;
            fs::path gu = wsu.root / "game";
            write_text(gu / "out/crash_info.txt", "old\n");
            auto bu = crash::capture_session_baseline(gu);
            Sleep(25);
            std::string cp1251 = "crash \xCE\xF8\xE8\xE1\xEA\xE0 at 0x10\n";
            write_text(gu / "out/crash_info.txt", cp1251);
            auto iu = crash::detect_session_incident(gu, bu);
            CHECK(iu.detected && !nlohmann::json(iu.headline).dump().empty());
            crash::ReportRequest ru;
            ru.kind = "crash";
            for (int i = 0; i < 1000; ++i) ru.user_note += "\xD0\x96"; // 2000 bytes
            ru.user_note.insert(0, "x"); // forces the 1500 limit into the middle of a character
            ru.mods = {{"m", "bad \xFF name", "dll", "v1", true, 0}};
            auto bu2 = crash::build_crash_report(gu, ru);
            auto pj = nlohmann::json::parse(bu2.payload_json);
            CHECK(pj["user_note"].get<std::string>().size() == 1499);
            CHECK(pj["headline"].get<std::string>().find("at 0x10") != std::string::npos);
            // The log itself keeps its original bytes
            mz_zip_archive zu = {};
            CHECK(mz_zip_reader_init_mem(&zu, bu2.zip_bytes.data(), bu2.zip_bytes.size(), 0) == MZ_TRUE);
            size_t lsz = 0;
            void* lp = mz_zip_reader_extract_file_to_heap(&zu, "game/crash_info.txt", &lsz, 0);
            CHECK(lp && std::string(static_cast<const char*>(lp), lsz) == cp1251);
            mz_free(lp);
            mz_zip_reader_end(&zu);
            if (const char* dir = std::getenv("GTMF_SAMPLE_REPORT_DIR")) { // sample for the worker/reader tests
                std::ofstream(fs::path(dir) / "sample.zip", std::ios::binary).write(reinterpret_cast<const char*>(bu2.zip_bytes.data()), bu2.zip_bytes.size());
                std::ofstream(fs::path(dir) / "sample.json", std::ios::binary) << bu2.payload_json;
            }
        }

        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        write_text(gd / "out/crash_info.txt", "old crash\n");
        write_text(gd / "out/sysinfo.log", "User name: secret\nProcess list:\n1 System\n");
        write_text(gd / "out/render_info.log", "Render : D3D11\n");
        write_text(gd / "gtmf_coop.ini", "[coop]\nhost_ip=198.51.100.77\nport=27055\n");

        // Ensure baseline sees no incident when nothing new was written
        auto base = crash::capture_session_baseline(gd);
        CHECK(!crash::detect_session_incident(gd, base).detected);

        // Simulate new crash + minidump
        Sleep(25);
        write_text(gd / "out/crash_info.txt", "crash: access violation in C:\\Users\\wrrr0\\mod.dll + 0x10\n");
        write_bytes(gd / "out/minidump.dmp", {'M', 'D', 'M', 'P', 1, 2, 3, 4});
        auto inc_crash = crash::detect_session_incident(gd, base);
        CHECK(inc_crash.detected && inc_crash.kind == "crash");
        CHECK(inc_crash.has_minidump && inc_crash.minidump_name == "minidump.dmp");
        CHECK(inc_crash.headline.find("wrrr0") == std::string::npos);

        // Reset baseline & simulate new Co-op desync report
        base = crash::capture_session_baseline(gd);
        Sleep(25);
        write_text(gd / "gtmf_coop/logs/desync_report_slot0.txt",
                   "GTMF Co-op desync report, mod v0.4.4, this PC is the HOST\n"
                   "same Windows C runtime: 10.0.26100.10248\n"
                   "BATTLE turn 1451: first difference in random numbers.\n");
        auto inc_desync = crash::detect_session_incident(gd, base);
        CHECK(inc_desync.detected && inc_desync.kind == "coop_desync");
        CHECK(inc_desync.detected_coop_role == "host");
        CHECK(inc_desync.headline.find("first difference") != std::string::npos);

        // Build bundle without minidump, then with minidump
        crash::ReportRequest req;
        req.kind = "coop_desync";
        req.coop_role = "host";
        req.user_note = "Crashed for user@test.com at 198.51.100.77";
        req.include_minidump = false;
        req.mods = {{"gtmf_coop", "GTMF Co-op", "dll", "v0.4.4", true, 0}};

        auto rep1 = crash::build_crash_report(gd, req);
        CHECK(rep1.report_id.rfind("GTMF-", 0) == 0);
        CHECK(rep1.minidump_available && rep1.minidump_name == "minidump.dmp");

        mz_zip_archive zr = {};
        CHECK(mz_zip_reader_init_mem(&zr, rep1.zip_bytes.data(), rep1.zip_bytes.size(), 0) == MZ_TRUE);
        CHECK(mz_zip_reader_locate_file(&zr, "game/sysinfo.log", nullptr, 0) < 0);
        CHECK(mz_zip_reader_locate_file(&zr, "game/minidump.dmp", nullptr, 0) < 0);
        int ini_idx = mz_zip_reader_locate_file(&zr, "coop/gtmf_coop.ini", nullptr, 0);
        CHECK(ini_idx >= 0);
        size_t ini_sz = 0;
        void* ini_ptr = mz_zip_reader_extract_to_heap(&zr, ini_idx, &ini_sz, 0);
        CHECK(ini_ptr != nullptr);
        std::string ini_txt(static_cast<const char*>(ini_ptr), ini_sz);
        mz_free(ini_ptr);
        CHECK(ini_txt.find("198.51.100.77") == std::string::npos);
        CHECK(ini_txt.find("<REDACTED_IP>") != std::string::npos);
        mz_zip_reader_end(&zr);

        req.include_minidump = true;
        auto rep2 = crash::build_crash_report(gd, req);
        mz_zip_archive zr2 = {};
        CHECK(mz_zip_reader_init_mem(&zr2, rep2.zip_bytes.data(), rep2.zip_bytes.size(), 0) == MZ_TRUE);
        CHECK(mz_zip_reader_locate_file(&zr2, "game/minidump.dmp", nullptr, 0) >= 0);
        mz_zip_reader_end(&zr2);

        // 2. Battle log (mode=TACGAME) vs newer menu log (mode=OPGAME) + stale crash_info.txt filtering
        TempWorkspace ws2;
        fs::path gd2 = ws2.root / "game2";
        write_text(gd2 / "out/crash_info.txt", "stale crash from yesterday\n");
        write_bytes(gd2 / "out/minidump.dmp", {'O', 'L', 'D', 0});
        Sleep(30);

        // Baseline captured before new session
        auto base2 = crash::capture_session_baseline(gd2);
        Sleep(30);

        // New battle writes mode=TACGAME log + hang_minidump.dmp, then a newer menu process writes mode=OPGAME log
        write_text(gd2 / "gtmf_coop/logs/mod_slot0_pid100.log",
                   "[10:00:00.000] [INFO ] Loaded modules: -> mode=TACGAME\n[10:05:00.000] battle tick\n");
        write_bytes(gd2 / "out/hang_minidump.dmp", {'H', 'A', 'N', 'G', 1});
        Sleep(30);
        write_text(gd2 / "gtmf_coop/logs/mod_slot0_pid200.log",
                   "[10:06:00.000] [INFO ] Loaded modules: -> mode=OPGAME\n[10:06:01.000] menu\n");

        auto inc_hang = crash::detect_session_incident(gd2, base2);
        CHECK(inc_hang.detected && inc_hang.kind == "hang");
        CHECK(inc_hang.has_minidump && inc_hang.minidump_name == "hang_minidump.dmp");

        // With live session baseline: stale crash_info.txt must be skipped; coop/mod_latest.log must be mode=TACGAME!
        crash::ReportRequest req_hang;
        req_hang.kind = "hang";
        req_hang.coop_role = "client";
        req_hang.include_minidump = true;
        req_hang.has_session_baseline = true;
        req_hang.session_baseline = base2;
        auto rep_hang = crash::build_crash_report(gd2, req_hang);
        CHECK(rep_hang.headline.find("stale crash") == std::string::npos);
        CHECK(rep_hang.minidump_available && rep_hang.minidump_name == "hang_minidump.dmp");

        mz_zip_archive zr3 = {};
        CHECK(mz_zip_reader_init_mem(&zr3, rep_hang.zip_bytes.data(), rep_hang.zip_bytes.size(), 0) == MZ_TRUE);
        CHECK(mz_zip_reader_locate_file(&zr3, "game/crash_info.txt", nullptr, 0) < 0);
        CHECK(mz_zip_reader_locate_file(&zr3, "game/hang_minidump.dmp", nullptr, 0) >= 0);
        int mod_idx = mz_zip_reader_locate_file(&zr3, "coop/mod_latest.log", nullptr, 0);
        int menu_idx = mz_zip_reader_locate_file(&zr3, "coop/mod_menu_latest.log", nullptr, 0);
        CHECK(mod_idx >= 0 && menu_idx >= 0);
        {
            size_t sz = 0;
            void* p = mz_zip_reader_extract_to_heap(&zr3, mod_idx, &sz, 0);
            std::string txt(static_cast<const char*>(p), sz);
            mz_free(p);
            CHECK(txt.find("mode=TACGAME") != std::string::npos);
            CHECK(txt.find("mode=OPGAME") == std::string::npos);
        }
        {
            size_t sz = 0;
            void* p = mz_zip_reader_extract_to_heap(&zr3, menu_idx, &sz, 0);
            std::string txt(static_cast<const char*>(p), sz);
            mz_free(p);
            CHECK(txt.find("mode=OPGAME") != std::string::npos);
        }
        mz_zip_reader_end(&zr3);

        // Without session baseline (GTMFMM opened after game closed): crash_info.txt older than TACGAME creation is also skipped
        crash::ReportRequest req_post = req_hang;
        req_post.has_session_baseline = false;
        auto rep_post = crash::build_crash_report(gd2, req_post);
        mz_zip_archive zr4 = {};
        CHECK(mz_zip_reader_init_mem(&zr4, rep_post.zip_bytes.data(), rep_post.zip_bytes.size(), 0) == MZ_TRUE);
        CHECK(mz_zip_reader_locate_file(&zr4, "game/crash_info.txt", nullptr, 0) < 0);
        mz_zip_reader_end(&zr4);

        // When crash_info.txt IS updated in the current session, it IS included and populates headline
        Sleep(30);
        write_text(gd2 / "out/crash_info.txt", "crash: fresh session access violation\n");
        crash::ReportRequest req_fresh;
        req_fresh.kind = "crash";
        req_fresh.has_session_baseline = true;
        req_fresh.session_baseline = base2;
        auto rep_fresh = crash::build_crash_report(gd2, req_fresh);
        CHECK(rep_fresh.headline.find("fresh session access violation") != std::string::npos);
        mz_zip_archive zr5 = {};
        CHECK(mz_zip_reader_init_mem(&zr5, rep_fresh.zip_bytes.data(), rep_fresh.zip_bytes.size(), 0) == MZ_TRUE);
        CHECK(mz_zip_reader_locate_file(&zr5, "game/crash_info.txt", nullptr, 0) >= 0);
        mz_zip_reader_end(&zr5);

        std::cout << "  [PASS] Privacy scrubber, post-session crash/desync detection, and diagnostic bundle builder\n";
    }

    // Test 12: Windows UI language detection & preference validation
    {
        CHECK(std::string(lang_from_win32_langid(0x0409)) == "en"); // en-US
        CHECK(std::string(lang_from_win32_langid(0x0419)) == "ru"); // ru-RU
        CHECK(std::string(lang_from_win32_langid(0x0422)) == "uk"); // uk-UA
        CHECK(std::string(lang_from_win32_langid(0x0415)) == "pl"); // pl-PL
        CHECK(std::string(lang_from_win32_langid(0x0407)) == "de"); // de-DE
        CHECK(std::string(lang_from_win32_langid(0x0804)) == "zh"); // zh-CN
        CHECK(std::string(lang_from_win32_langid(0x040C)) == "en"); // fr-FR fallback -> en

        CHECK(is_valid_language_pref("auto"));
        CHECK(is_valid_language_pref("en"));
        CHECK(is_valid_language_pref("ru"));
        CHECK(is_valid_language_pref("uk"));
        CHECK(is_valid_language_pref("pl"));
        CHECK(is_valid_language_pref("de"));
        CHECK(is_valid_language_pref("zh"));
        CHECK(!is_valid_language_pref("fr"));
        CHECK(!is_valid_language_pref(""));

        std::cout << "  [PASS] Windows UI language detection & preference validation\n";
    }

    // Test 13: Replace-on-import, duplicate detection, and preset delete / missing-mod reporting
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");
        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );

        fs::path hook1 = ws.root / "cool_hook_v1.0.zip";
        write_zip(hook1, {{"cool.dll", {'V', '1'}}, {"cool.ini", {'d', 'e', 'f'}}, {"old_only.dll", {'O'}}});
        fs::path hook2 = ws.root / "cool_hook_v1.1.zip";
        write_zip(hook2, {{"cool.dll", {'V', '2'}}, {"cool.ini", {'n', 'e', 'w'}}});
        fs::path other = ws.root / "panzer_3.zip";
        write_zip(other, {{"p3.dll", {'3'}}});
        fs::path other2 = ws.root / "panzer_4.zip";
        write_zip(other2, {{"p4.dll", {'4'}}});

        auto first = mm.import_mod(hook1, true, ImportMode::Ask);
        mm.import_mod(other, false, ImportMode::Ask);
        mm.import_mod(other2, false, ImportMode::Ask); // trailing number alone is not a version
        CHECK(mm.mods().size() == 3);
        write_text(gd / "cool.ini", "user");

        // Ask: reports the match and leaves everything untouched
        bool asked = false;
        try { mm.import_mod(hook2, false, ImportMode::Ask); }
        catch (const DuplicateModError& d) { asked = d.existing_id == first.id; }
        CHECK(asked);
        CHECK(mm.mods().size() == 3);
        CHECK(fs::exists(gd / "old_only.dll"));

        // Replace: same slot, still enabled, user config kept, stale files gone
        auto rep = mm.import_mod(hook2, false, ImportMode::Replace);
        CHECK(rep.id == first.id && rep.enabled);
        CHECK(mm.mods().size() == 3 && mm.mods()[0].id == first.id);
        CHECK(read_bytes(gd / "cool.dll") == (std::vector<uint8_t>{'V', '2'}));
        CHECK(read_bytes(gd / "cool.ini") == (std::vector<uint8_t>{'u', 's', 'e', 'r'}));
        CHECK(!fs::exists(gd / "old_only.dll"));
        CHECK(!fs::exists(mm.mods_dir() / (first.id + ".incoming")));
        CHECK(!fs::exists(mm.mods_dir() / (first.id + ".previous")));

        // Separate: explicit second copy
        auto sep = mm.import_mod(hook2, false, ImportMode::Separate);
        CHECK(sep.id != first.id && mm.mods().size() == 4);

        // Presets report mods that are gone, and can be deleted (case-insensitively)
        mm.save_preset("Hooks");
        CHECK(mm.apply_preset("Hooks").empty());
        mm.remove_mod(first.id);
        auto missing = mm.apply_preset("Hooks");
        CHECK(missing.size() == 1 && missing[0] == first.id);
        mm.delete_preset("HOOKS");
        CHECK(mm.presets().empty());
        ModManager reloaded(gd, st, []() { return std::vector<std::string>{}; });
        CHECK(reloaded.presets().empty());

        std::cout << "  [PASS] Replace-on-import, duplicate detection, and preset management\n";
    }

    // Test 14: Insert-at-position reordering (shifts neighbours instead of swapping)
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");
        std::vector<std::string> running;
        ModManager mm(gd, st, [&]() { return running; });
        auto add = [&](const std::string& id) {
            fs::path z = ws.root / (id + ".zip");
            write_zip(z, {
                {"desc.addpack", make_desc(id, "A", id, 100)},
                {"shared/packed_data/tabs_" + id + ".flatdata", make_flatdata({{"techn_" + id, "config"}})},
            });
            mm.import_mod(z, true);
        };
        add("aa"); add("bb");
        fs::path dll = ws.root / "hook.zip";
        write_zip(dll, {{"hook.dll", {'H'}}});
        mm.import_mod(dll, true);
        add("cc"); add("dd");

        auto order = [&]() {
            std::string s;
            for (const auto& m : mm.mods()) s += m.id + " ";
            return s;
        };
        auto game_order = [&]() { // our addons as written to paths.cfgpack, highest priority first
            std::vector<std::pair<uint32_t, std::string>> rows;
            for (const auto& [path, prio] : mm.get_registered_addon_paths()) {
                for (const char* id : {"aa", "bb", "cc", "dd"}) {
                    std::string tail = std::string("\\") + id;
                    if (path.size() > 3 && path.compare(path.size() - 3, 3, tail) == 0) rows.push_back({prio, id});
                }
            }
            std::sort(rows.rbegin(), rows.rend());
            std::string s;
            for (const auto& r : rows) s += r.second + " ";
            return s;
        };
        CHECK(order() == "aa bb hook cc dd ");
        CHECK(game_order() == "aa bb cc dd ");
        CHECK(mm.move_mod_before("dd", "aa"));
        CHECK(order() == "dd aa bb hook cc ");
        CHECK(game_order() == "dd aa bb cc ");
        CHECK(mm.move_mod_before("dd", ""));
        CHECK(game_order() == "aa bb cc dd ");
        CHECK(mm.move_mod_before("cc", "bb")); // moves past the DLL and one addon
        CHECK(game_order() == "aa cc bb dd ");
        CHECK(!mm.move_mod_before("aa", "aa"));
        CHECK(!mm.move_mod_before("dd", ""));

        std::string saved = order();
        running = {"starter_x64.exe"};
        bool blocked = false;
        try { mm.move_mod_before("dd", "aa"); } catch (const GameRunningError&) { blocked = true; }
        CHECK(blocked && order() == saved);
        running.clear();
        bool unknown = false;
        try { mm.move_mod_before("dd", "nope"); } catch (const ModManagerError&) { unknown = true; }
        CHECK(unknown && order() == saved);
        ModManager reloaded(gd, st, []() { return std::vector<std::string>{}; });
        CHECK(reloaded.mods().front().id == "aa" && reloaded.mods().back().id == "dd");

        std::cout << "  [PASS] Insert-at-position load-order moves\n";
    }

    // Test 15: Mod details (description, file list, settings file lookup)
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");
        auto idle = []() { return std::vector<std::string>{}; };
        ModManager mm(gd, st, idle);
        std::string mf = R"({"id":"info","name":"Info","version":"v1","description":"What it does"})";
        fs::path z = ws.root / "info.zip";
        write_zip(z, {
            {"gtmf_mod.json", std::vector<uint8_t>(mf.begin(), mf.end())},
            {"info.dll", {'D', 'L', 'L'}},
            {"info.ini", {'a'}},
        });
        auto rec = mm.import_mod(z, false);
        CHECK(rec.description == "What it does");
        ModManager reloaded(gd, st, idle);
        CHECK(reloaded.get_mod("info").description == "What it does");

        auto files = mm.list_mod_files("info");
        CHECK(files.size() == 2);
        for (const auto& f : files) {
            CHECK(f.is_config == (f.path == "info.ini"));
            CHECK(f.size == (f.path == "info.ini" ? 1u : 3u));
        }
        CHECK(mm.config_file_path("info", "info.ini") == mm.mod_stage_dir("info") / "root" / "info.ini");
        mm.enable_mod("info");
        CHECK(mm.config_file_path("info", "info.ini") == mm.game_dir() / "info.ini");
        CHECK(fs::equivalent(mm.mod_browse_dir("info"), gd));
        for (const char* bad : {"info.dll", "..\\outside.ini", "other.ini"}) {
            bool refused = false;
            try { mm.config_file_path("info", bad); } catch (const ModManagerError&) { refused = true; }
            CHECK(refused);
        }
        std::cout << "  [PASS] Mod details, file list, and settings file lookup\n";
    }

    CHECK(gtmf::updater::is_catalog_mod("tiger2", ""));
    CHECK(gtmf::updater::is_catalog_mod("x", "propst-design/gtmf-coop"));
    CHECK(gtmf::updater::is_catalog_mod("gtmf_2_player_co_op_mod", ""));
    CHECK(!gtmf::updater::is_catalog_mod("tresk_2", ""));
    CHECK(!gtmf::updater::is_catalog_mod("tiger2", "someone/else"));

    // Test 16: Community package layouts (readme beside core/, nested .gt3ext, several mods, modkit, refusals, repair)
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");
        auto idle = []() { return std::vector<std::string>{}; };
        auto loader = []() { return std::vector<uint8_t>{'L'}; };
        ModManager mm(gd, st, idle, loader);
        const std::vector<uint8_t> txt = {'h', 'i'};
        auto ext = [&](const std::string& file, const std::string& name, const std::string& path_id, bool readme) {
            fs::path z = ws.root / file;
            std::vector<std::pair<std::string, std::vector<uint8_t>>> f = {
                {"core/desc.addpack", make_desc(name, "Author", path_id, 100)},
                {"core/shared/packed_data/ch_sounds.flatdata", txt},
            };
            if (readme) f.push_back({"Readme.txt", txt});
            write_zip(z, f);
            return z;
        };
        auto bytes = [](const fs::path& f) {
            std::ifstream in(f, std::ios::binary);
            return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        auto refused = [&](const fs::path& f, const std::string& part) {
            size_t before = mm.mods().size();
            try { mm.import_mod(f); } catch (const ModManagerError& ex) {
                return std::string(ex.what()).find(part) != std::string::npos && mm.mods().size() == before;
            }
            return false;
        };

        fs::path cfg = ext("Configs.gt3ext", "Configs", "Achtung_Panzer_Ostfront_Mius_Configs", true);
        fs::path db = ext("DataBase.gt3ext", "DataBase", "Achtung_Panzer_Ostfront_Mius_DataBase", true);
        auto rec = mm.import_mod(cfg, true);
        CHECK(rec.kind == "addon" && rec.name == "Configs" && rec.root_files.empty());
        CHECK(fs::is_regular_file(gd / "data/addons" / rec.addon_folder / "desc.addpack"));
        CHECK(!fs::exists(gd / "core"));
        CHECK(mm.missing_requirements(mm.get_mod(rec.id)).size() == 1);
        mm.import_mod(db, true);
        CHECK(mm.missing_requirements(mm.get_mod(rec.id)).empty());

        // A submod reusing the same addon folder is offered as a replacement
        fs::path g41 = ext("G41.gt3ext", "Configs", "Achtung_Panzer_Ostfront_Mius_Configs", true);
        CHECK(mm.import_package(g41, ImportMode::Ask).duplicates.size() == 1);

        // Zip with two .gt3ext files: one is new, one is already installed
        fs::path tresk = ext("tresk.gt3ext", "Tresk", "C566A85C-58C2", false);
        fs::path both = ws.root / "both.zip";
        write_zip(both, {{"pack/readme.txt", txt}, {"pack/tresk.gt3ext", bytes(tresk)}, {"pack/Configs.gt3ext", bytes(cfg)}});
        auto res = mm.import_package(both, ImportMode::Ask);
        CHECK(res.imported.size() == 1 && res.imported[0].name == "Tresk" && res.errors.empty());
        CHECK(res.duplicates.size() == 1);
        size_t count = mm.mods().size();
        CHECK(mm.import_package(both, ImportMode::Replace, res.duplicates[0].package_key).imported.size() == 1);
        CHECK(mm.mods().size() == count);

        // Same mod packed and unpacked in one zip imports once, from the packed copy
        fs::path vap = ext("vap.gt3ext", "VAPOSM", "36B0807C", false);
        fs::path vz = ws.root / "VAPOSM 1.5.zip";
        write_zip(vz, {
            {"V/VAPOSM.gt3ext", bytes(vap)}, {"V/ReadMe.txt", txt},
            {"V/core/desc.addpack", make_desc("VAPOSM", "Author", "36B0807C", 100)},
            {"V/core/shared/packed_data/ch_sounds.flatdata", txt},
            {"V/core/shared/packed_data/raw.loc_def", txt},
        });
        res = mm.import_package(vz, ImportMode::Ask);
        CHECK(res.imported.size() == 1 && res.duplicates.empty());
        CHECK(mm.list_mod_files(res.imported[0].id).size() == 2);

        fs::path two = ws.root / "two.zip";
        write_zip(two, {{"data/addons/mod_a/shared/packed_data/t.flatdata", txt}, {"data/addons/mod_b/shared/packed_data/t.flatdata", txt}});
        res = mm.import_package(two, ImportMode::Ask);
        CHECK(res.imported.size() == 2 && res.imported[0].addon_folder == "mod_a" && res.imported[1].addon_folder == "mod_b");

        // modkit/ keeps its place, and its loader is a requirement
        fs::path dc = ws.root / "direct-control.zip";
        write_zip(dc, {{"modkit/mods/direct-control.dll", txt}, {"modkit/mods/direct-control.ini", txt}});
        rec = mm.import_mod(dc, true);
        CHECK(fs::is_regular_file(gd / "modkit/mods/direct-control.dll") && !fs::exists(gd / "direct-control.dll"));
        CHECK(mm.missing_requirements(mm.get_mod(rec.id)).size() == 1);
        fs::path kit = ws.root / "modkit.zip";
        write_zip(kit, {{"dinput8.dll", txt}, {"dbghelp.dll", txt}});
        std::string kit_id = mm.import_mod(kit, true).id;
        CHECK(mm.missing_requirements(mm.get_mod(rec.id)).empty());

        // The modkit and our plugin loader both need dbghelp.dll: whichever comes second is refused cleanly
        fs::path plug = ws.root / "plug.zip";
        write_zip(plug, {{"gtmf_plugins/p/p.dll", txt}});
        std::string plug_id = mm.import_mod(plug).id;
        auto collides = [&](const std::string& id) {
            try { mm.enable_mod(id); } catch (const FileCollisionError&) { return !mm.get_mod(id).enabled; }
            return false;
        };
        CHECK(collides(plug_id));
        CHECK(bytes(gd / "dbghelp.dll") == txt);
        mm.disable_mod(kit_id);
        mm.enable_mod(plug_id);
        CHECK(collides(kit_id));
        CHECK(bytes(gd / "dbghelp.dll") == std::vector<uint8_t>{'L'});
        CHECK(!fs::exists(gd / "dinput8.dll"));

        // Clear refusals instead of a healthy-looking mod that does nothing
        fs::path loose = ws.root / "loose.zip", sz = ws.root / "old.7z", mp = ws.root / "mp.zip";
        write_zip(loose, {{"sound.flatdata", txt}});
        write_bytes(sz, {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C});
        write_zip(mp, {{"mpmod1/Enable.bat", txt}, {"mpmod1/x.dll", txt}});
        CHECK(refused(loose, "no complete addon"));
        CHECK(refused(sz, "Extract it first"));
        CHECK(refused(mp, "own installer"));

        // Old wrong imports are recognised and repaired in place
        fs::path st2 = ws.root / "store2", gd2 = ws.root / "game2";
        write_bytes(gd2 / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd2 / "starter_x64.exe", "EXE");
        write_bytes(st2 / "mods/old/root/core/desc.addpack", make_desc("Old", "Author", "old_path", 100));
        write_bytes(st2 / "mods/old/root/core/shared/packed_data/a.flatdata", txt);
        write_bytes(gd2 / "core/desc.addpack", txt);
        write_bytes(gd2 / "core/shared/packed_data/a.flatdata", txt);
        write_text(st2 / "state.json", R"({"schema_version":2,"mods":[{"id":"old","name":"Old","kind":"dll","enabled":true,)"
            R"("root_files":["core/desc.addpack","core/shared/packed_data/a.flatdata"],)"
            R"("deployed_root_files":["core/desc.addpack","core/shared/packed_data/a.flatdata"]}],"presets":[]})");
        ModManager mm2(gd2, st2, idle);
        CHECK(mm2.check_mod_health(mm2.get_mod("old")) == "misplaced");
        rec = mm2.repair_mod("old");
        CHECK(rec.kind == "addon" && rec.enabled && mm2.check_mod_health(rec) == "ok");
        CHECK(!fs::exists(gd2 / "core"));
        CHECK(fs::is_regular_file(gd2 / "data/addons/old_path/desc.addpack"));
        std::cout << "  [PASS] Community package layouts, refusals, requirements, and repair of old imports\n";
    }

    // Test 15: Shareable Co-op Loadout export, parse, analyze, and ordered apply
    {
        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );

        // Host installs 2 addons + 1 plugin in order A, B, P
        fs::path az = ws.root / "addon_a.zip";
        write_zip(az, {
            {"desc.addpack", make_desc("Addon A", "Auth", "addon_a", 100)},
            {"shared/packed_data/a.flatdata", make_flatdata({{"ui_params", "config"}})},
        });
        fs::path bz = ws.root / "addon_b.zip";
        write_zip(bz, {
            {"desc.addpack", make_desc("Addon B", "Auth", "addon_b", 100)},
            {"shared/packed_data/b.flatdata", make_flatdata({{"qbattle", "config"}})},
        });
        fs::path pz = ws.root / "plug_p.zip";
        write_zip(pz, {
            {"gtmf_mod.json", {'{','"','i','d','"',':','"','p','l','u','g','_','p','"',',','"','k','i','n','d','"',':','"','p','l','u','g','i','n','"','}'}},
            {"plug_p.dll", {'P'}},
        });

        auto ra = mm.install_or_update_from_github(az, "addon_a", "propst-design/addon-a", "v1.0.0", "Addon A", "Auth", true);
        auto rb = mm.install_or_update_from_github(bz, "addon_b", "propst-design/addon-b", "v1.1.0", "Addon B", "Auth", true);
        auto rp = mm.import_mod(pz, true);
        CHECK(mm.mods().size() == 3);

        std::string code = mm.export_loadout_code("Co-op Night");
        CHECK(code.rfind("GTMF-LOADOUT-v1:", 0) == 0);
        // Must never leak local workspace paths
        CHECK(code.find(ws.root.u8string()) == std::string::npos);

        // Parse with surrounding whitespace/newlines and raw JSON fallback
        auto spec = ModManager::parse_loadout_code("\n  " + code + " \r\n");
        CHECK(spec.name == "Co-op Night");
        CHECK(spec.mods.size() == 3);
        CHECK(spec.mods[0].id == ra.id && spec.mods[0].source_repo == "propst-design/addon-a");

        bool threw_bad = false;
        try { ModManager::parse_loadout_code("GTMF-LOADOUT-v1:!!!bad!!!"); } catch (const ModManagerError&) { threw_bad = true; }
        CHECK(threw_bad);

        // Client has addon_b (under different local id), addon_a via GitHub missing, and plug_p missing manual
        TempWorkspace ws2;
        fs::path gd2 = ws2.root / "game";
        fs::path st2 = ws2.root / "store";
        write_bytes(gd2 / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd2 / "starter_x64.exe", "EXE");
        ModManager mm2(
            gd2, st2,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );
        auto rb2 = mm2.install_or_update_from_github(bz, "custom_b_id", "propst-design/addon-b", "v1.1.0", "Addon B", "Auth", false);

        auto diff = mm2.analyze_loadout(spec);
        CHECK(diff.matched_ids.size() == 1 && diff.matched_ids[0] == rb2.id); // matched by source_repo!
        CHECK(diff.missing_installable.size() == 1 && diff.missing_installable[0].source_repo == "propst-design/addon-a");
        CHECK(diff.missing_manual.size() == 1 && diff.missing_manual[0].id == rp.id);

        // Install missing addon_a, then apply_loadout_order in reverse order (B then A) + save preset
        auto ra2 = mm2.install_or_update_from_github(az, "addon_a", "propst-design/addon-a", "v1.0.0", "Addon A", "Auth", false);
        auto unfound = mm2.apply_loadout_order({rb2.id, ra2.id}, "Synced Co-op");
        CHECK(unfound.empty());
        CHECK(mm2.mods().size() == 2);
        CHECK(mm2.mods()[0].id == rb2.id && mm2.mods()[0].enabled);
        CHECK(mm2.mods()[1].id == ra2.id && mm2.mods()[1].enabled);
        CHECK(mm2.presets().size() == 1 && mm2.presets()[0].name == "Synced Co-op");

        std::cout << "  [PASS] Shareable Co-op Loadout export, parse, analyze, and ordered apply\n";
    }

    // Test 16: Comment-preserving INI parser, writer, and ModManager config updates
    {
        const std::string sample_ini =
            "[general]\r\n"
            "; Master enable switch (1 = active, 0 = disabled)\r\n"
            "enabled=1\r\n"
            "; Saved x position\r\n"
            "toolbar_x=-1\r\n"
            "\r\n"
            "[coop]\r\n"
            "; Host IP address\r\n"
            "host_ip=127.0.0.1\r\n"
            "player_name=\r\n"
            "[rangefinder]\r\n"
            "vehicle_hull_m=1.2\r\n";

        auto doc = ini::parse_ini(sample_ini);
        CHECK(doc.sections.size() == 3);
        CHECK(doc.sections[0].name == "general" && doc.sections[0].fields.size() == 2);
        CHECK(doc.sections[0].fields[0].control_type == "bool");
        CHECK(doc.sections[0].fields[0].comment.find("Master enable switch") != std::string::npos);
        CHECK(doc.sections[0].fields[1].control_type == "number" && doc.sections[0].fields[1].value == "-1");
        CHECK(doc.sections[1].fields[0].control_type == "text" && doc.sections[1].fields[0].value == "127.0.0.1");
        CHECK(doc.sections[1].fields[1].control_type == "text" && doc.sections[1].fields[1].value.empty());
        CHECK(doc.sections[2].fields[0].control_type == "number" && doc.sections[2].fields[0].value == "1.2");

        std::string updated = ini::update_ini_content(sample_ini, {
            {"general", "enabled", "0"},
            {"coop", "host_ip", "10.0.0.5"},
            {"rangefinder", "vehicle_hull_m", "1.45"}
        });
        CHECK(updated.find("\r\n") != std::string::npos);
        CHECK(updated.find("; Master enable switch (1 = active, 0 = disabled)") != std::string::npos);
        CHECK(updated.find("enabled=0\r\n") != std::string::npos);
        CHECK(updated.find("host_ip=10.0.0.5\r\n") != std::string::npos);
        CHECK(updated.find("vehicle_hull_m=1.45\r\n") != std::string::npos);

        TempWorkspace ws;
        fs::path gd = ws.root / "game";
        fs::path st = ws.root / "store";
        write_bytes(gd / "data/paths.cfgpack", make_synthetic_paths());
        write_text(gd / "starter_x64.exe", "EXE");

        ModManager mm(
            gd, st,
            []() { return std::vector<std::string>{}; },
            []() { return std::vector<uint8_t>{'L'}; }
        );
        fs::path pz = ws.root / "sample_plug.zip";
        write_zip(pz, {
            {"gtmf_mod.json", {'{','"','i','d','"',':','"','s','a','m','p','l','e','"',',','"','k','i','n','d','"',':','"','p','l','u','g','i','n','"','}'}},
            {"sample.dll", {'P'}},
            {"sample.ini", std::vector<uint8_t>(sample_ini.begin(), sample_ini.end())},
        });
        auto rec = mm.import_mod(pz, true);
        const std::string ini_rel = "gtmf_plugins/sample/sample.ini";
        mm.save_config_file_updates(rec.id, ini_rel, {{"general", "enabled", "0"}});

        std::string live_txt = read_text(gd / ini_rel);
        std::string staged_txt = read_text(mm.mod_stage_dir(rec.id) / "root" / ini_rel);
        CHECK(live_txt.find("enabled=0") != std::string::npos);
        CHECK(staged_txt.find("enabled=0") != std::string::npos);

        mm.disable_mod(rec.id);
        mm.save_config_file_updates(rec.id, ini_rel, {{"coop", "host_ip", "192.168.50.2"}});
        staged_txt = read_text(mm.mod_stage_dir(rec.id) / "root" / ini_rel);
        CHECK(staged_txt.find("host_ip=192.168.50.2") != std::string::npos);

        bool threw_trav = false;
        try { mm.save_config_file_updates(rec.id, "../evil.ini", {{"general", "enabled", "0"}}); }
        catch (const ModManagerError&) { threw_trav = true; }
        CHECK(threw_trav);

        std::cout << "  [PASS] Comment-preserving INI parser, writer, and ModManager config updates\n";
    }

    std::cout << "ALL NATIVE C++ TESTS PASSED!\n";
    return 0;
    } catch (const std::exception& ex) {
        std::cerr << "UNCAUGHT EXCEPTION: " << ex.what() << "\n";
        return 1;
    }
}
