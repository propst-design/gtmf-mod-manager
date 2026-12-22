"""End-to-end automated tests for GTMF Mod Manager (isolated temp game directory)."""
from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

APP_ROOT = Path(__file__).resolve().parents[1]
GAME_ROOT = Path(__file__).resolve().parents[2]
if str(APP_ROOT) not in sys.path:
    sys.path.insert(0, str(APP_ROOT))

from core.azcf import get_objman_rows, parse_azcf, read_desc_addpack, write_azcf
from core.mod_manager import (
    FileCollisionError,
    GameRunningError,
    ModManager,
    ModManagerError,
)


def _synthetic_vanilla_paths() -> bytes:
    doc = {
        "name": "paths_gtmf",
        "blocks": [
            {"idx": 0, "name": "", "type": 0, "ncols": 0, "nrows": 0, "fmt": "", "children": [1]},
            {
                "idx": 1,
                "name": "i_objman:objman",
                "type": 2,
                "ncols": 2,
                "nrows": 3,
                "fmt": "su",
                "children": [],
                "rows": [
                    ["data\\addons\\op_victory", 4],
                    ["data\\addons\\stal_donets", 4],
                    ["data\\oprum", 3],
                ],
            },
        ],
    }
    return write_azcf(doc)


def _real_vanilla_paths() -> bytes:
    orig = GAME_ROOT / "tiger2_mod" / "backup" / "paths.cfgpack.orig"
    if orig.is_file():
        return orig.read_bytes()
    live = GAME_ROOT / "data" / "paths.cfgpack"
    if live.is_file():
        return live.read_bytes()
    return _synthetic_vanilla_paths()


def _real_desc_addpack(name: str, authors: str = "Test Author", path_id: str = "test_addon", version: int = 120) -> bytes:
    sample = GAME_ROOT / "data" / "addons" / "op_victory" / "desc.addpack"
    if sample.is_file():
        doc = parse_azcf(sample.read_bytes())
        b1 = doc["blocks"][1]
        b1["kv"] = [
            (k, ch, path_id if k == "path" else authors if k == "authors" else version if k == "version" else v)
            for k, ch, v in b1["kv"]
        ]
        doc["blocks"][2]["kv"] = [("desc", "s", name)]
        doc["blocks"][3]["kv"] = [("desc", "s", name)]
        return write_azcf(doc)

    doc = {
        "name": f"{path_id}_desc",
        "blocks": [
            {"idx": 0, "name": "", "type": 0, "ncols": 0, "nrows": 0, "fmt": "", "children": [1, 2, 3]},
            {
                "idx": 1,
                "name": "i_updater:updater",
                "type": 1,
                "ncols": 1,
                "nrows": 4,
                "fmt": "sssu",
                "children": [],
                "kv": [
                    ("path", "s", path_id),
                    ("desc", "s", ""),
                    ("authors", "s", authors),
                    ("version", "u", version),
                ],
            },
            {"idx": 2, "name": "loc_def", "type": 1, "ncols": 1, "nrows": 1, "fmt": "s", "children": [], "kv": [("desc", "s", name)]},
            {"idx": 3, "name": "loc_rus", "type": 1, "ncols": 1, "nrows": 1, "fmt": "s", "children": [], "kv": [("desc", "s", name)]},
        ],
    }
    return write_azcf(doc)


class TestModManager(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="gtmf_mm_test_")
        self.game_dir = Path(self._tmp.name) / "game"
        (self.game_dir / "data" / "addons" / "op_victory").mkdir(parents=True)
        (self.game_dir / "data" / "paths.cfgpack").write_bytes(_real_vanilla_paths())
        (self.game_dir / "data" / "addons" / "op_victory" / "desc.addpack").write_bytes(
            _real_desc_addpack("DLC Operation Victory", "Graviteam", "ma_op_victory", 100)
        )
        (self.game_dir / "starter_x64.exe").write_bytes(b"MZ_VANILLA_EXE")
        (self.game_dir / "steam_api64.dll").write_bytes(b"MZ_STEAM_API")
        self.running_procs: list[str] = []

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _make_manager(self) -> ModManager:
        return ModManager(
            self.game_dir,
            store_dir=self.game_dir / "gtmf_mod_manager" / "data_store",
            process_checker=lambda: list(self.running_procs),
        )

    def test_azcf_round_trip_on_real_game_files(self) -> None:
        for rel in [
            "data/paths.cfgpack",
            "data/addons/op_victory/desc.addpack",
            "data/addons/stal_donets/desc.addpack",
        ]:
            p = GAME_ROOT / rel
            if not p.is_file():
                continue
            raw = p.read_bytes()
            d1 = parse_azcf(raw)
            rebuilt = write_azcf(d1)
            d2 = parse_azcf(rebuilt)
            self.assertEqual(d1["name"], d2["name"])
            self.assertEqual(len(d1["blocks"]), len(d2["blocks"]))
            for b1, b2 in zip(d1["blocks"], d2["blocks"]):
                self.assertEqual(b1["name"], b2["name"])
                self.assertEqual(b1.get("rows"), b2.get("rows"))
                self.assertEqual(b1.get("kv"), b2.get("kv"))

    def test_import_gt3ext_enable_reorder_disable_and_remove(self) -> None:
        mm = self._make_manager()

        # Build two .gt3ext archives (core/ wrapper layout)
        pkg_a = Path(self._tmp.name) / "mod_alpha.gt3ext"
        with zipfile.ZipFile(pkg_a, "w") as zf:
            zf.writestr("core/desc.addpack", _real_desc_addpack("Alpha Tank Mod", "Modder A", "alpha_tank", 105))
            zf.writestr("core/shared/packed_data/tabs_alpha.flatdata", b"AZP3_ALPHA")

        pkg_b = Path(self._tmp.name) / "mod_beta.zip"
        with zipfile.ZipFile(pkg_b, "w") as zf:
            zf.writestr("beta_wrap/desc.addpack", _real_desc_addpack("Beta Sound Mod", "Modder B", "beta_snd", 210))
            zf.writestr("beta_wrap/shared/packed_data/snd_beta.flatdata", b"AZP3_BETA")

        rec_a = mm.import_mod(pkg_a)
        rec_b = mm.import_mod(pkg_b)
        self.assertEqual(rec_a.name, "Alpha Tank Mod")
        self.assertEqual(rec_a.version, "v1.05")
        self.assertEqual(rec_a.kind, "addon")
        self.assertFalse(rec_a.enabled)
        self.assertFalse((self.game_dir / "data" / "addons" / rec_a.addon_folder).exists())

        # Enable both
        mm.enable_mod(rec_a.id)
        mm.enable_mod(rec_b.id)
        self.assertTrue((self.game_dir / "data" / "addons" / "alpha_tank" / "shared" / "packed_data" / "tabs_alpha.flatdata").is_file())
        self.assertTrue((self.game_dir / "data" / "addons" / "beta_snd" / "shared" / "packed_data" / "snd_beta.flatdata").is_file())

        rows = mm.get_registered_addon_paths()
        self.assertEqual(rows[0], ("data\\addons\\alpha_tank", 6))
        self.assertEqual(rows[1], ("data\\addons\\beta_snd", 5))
        # Official DLC still intact
        self.assertTrue(any(p.lower() == "data\\addons\\op_victory" for p, _ in rows))

        # Reorder Beta above Alpha
        moved = mm.move_mod(rec_b.id, -1)
        self.assertTrue(moved)
        rows = mm.get_registered_addon_paths()
        self.assertEqual(rows[0], ("data\\addons\\beta_snd", 6))
        self.assertEqual(rows[1], ("data\\addons\\alpha_tank", 5))

        # Disable Beta -> folder removed, paths updated, staged copy preserved
        mm.disable_mod(rec_b.id)
        self.assertFalse((self.game_dir / "data" / "addons" / "beta_snd").exists())
        self.assertTrue((mm.mod_stage_dir(rec_b.id) / "addon" / "desc.addpack").is_file())
        rows = mm.get_registered_addon_paths()
        self.assertEqual(rows[0], ("data\\addons\\alpha_tank", 5))
        self.assertFalse(any("beta_snd" in p for p, _ in rows))

        # Remove Alpha -> cleanly disabled and deleted from store
        mm.remove_mod(rec_a.id)
        self.assertFalse((self.game_dir / "data" / "addons" / "alpha_tank").exists())
        self.assertFalse(mm.mod_stage_dir(rec_a.id).exists())
        rows = mm.get_registered_addon_paths()
        self.assertTrue(all(prio <= 4 for _, prio in rows))
        # Official DLC folder untouched
        self.assertTrue((self.game_dir / "data" / "addons" / "op_victory" / "desc.addpack").is_file())

    def test_dll_collision_and_ini_config_preservation(self) -> None:
        mm = self._make_manager()

        coop_src = Path(self._tmp.name) / "coop_pkg"
        coop_src.mkdir()
        (coop_src / "dinput8.dll").write_bytes(b"DLL_COOP")
        (coop_src / "gtmf_coop_bridge.exe").write_bytes(b"EXE_BRIDGE")
        (coop_src / "gtmf_coop.ini").write_text("[coop]\nhost_ip=127.0.0.1\n", encoding="utf-8")

        other_dll_src = Path(self._tmp.name) / "reshade_pkg"
        other_dll_src.mkdir()
        (other_dll_src / "dinput8.dll").write_bytes(b"DLL_OTHER")

        coop = mm.import_mod(coop_src)
        other = mm.import_mod(other_dll_src)
        self.assertEqual(coop.kind, "dll")
        self.assertEqual(coop.name, "GTMF 2-Player Co-op Mod")

        mm.enable_mod(coop.id)
        self.assertEqual((self.game_dir / "dinput8.dll").read_bytes(), b"DLL_COOP")

        # Attempting to enable colliding dinput8.dll mod must fail cleanly without overwriting
        with self.assertRaises(FileCollisionError):
            mm.enable_mod(other.id)
        self.assertEqual((self.game_dir / "dinput8.dll").read_bytes(), b"DLL_COOP")
        self.assertFalse(mm.get_mod(other.id).enabled)

        # User edits gtmf_coop.ini in game root while enabled -> disable -> re-enable preserves edit!
        (self.game_dir / "gtmf_coop.ini").write_text("[coop]\nhost_ip=192.168.1.42\n", encoding="utf-8")
        mm.disable_mod(coop.id)
        self.assertFalse((self.game_dir / "dinput8.dll").exists())
        self.assertFalse((self.game_dir / "gtmf_coop_bridge.exe").exists())
        self.assertFalse((self.game_dir / "gtmf_coop.ini").exists())

        mm.enable_mod(coop.id)
        self.assertIn("192.168.1.42", (self.game_dir / "gtmf_coop.ini").read_text(encoding="utf-8"))

    def test_adopt_existing_installed_mods_and_toggle(self) -> None:
        # Simulate pre-existing tiger2 + gtmf_coop installed in game dir
        t2 = self.game_dir / "data" / "addons" / "tiger2"
        (t2 / "shared" / "packed_data").mkdir(parents=True)
        (t2 / "desc.addpack").write_bytes(_real_desc_addpack("Tiger II Mod", "Custom Mod", "tiger2", 100))
        (t2 / "shared" / "packed_data" / "tabs_tiger2.flatdata").write_bytes(b"AZP3_TIGER2")
        (self.game_dir / "dinput8.dll").write_bytes(b"DLL_COOP")
        (self.game_dir / "gtmf_coop_bridge.exe").write_bytes(b"EXE_BRIDGE")
        (self.game_dir / "gtmf_coop.ini").write_text("[coop]\nplayer_name=Jacob\n", encoding="utf-8")
        (self.game_dir / "winmm.dll").write_bytes(b"DLL_TRENCH")
        (self.game_dir / "gtmf_trench.ini").write_text("[trench]\nstage1_sec=25\n", encoding="utf-8")

        mm = self._make_manager()
        detected = mm.scan_unmanaged_mods()
        ids = {d.suggested_id for d in detected}
        self.assertEqual(ids, {"tiger2", "gtmf_coop", "gtmf_trench_dig"})

        for d in detected:
            mm.adopt_detected_mod(d)

        self.assertEqual(mm.scan_unmanaged_mods(), [])

        # Toggle all OFF -> game folder returns cleanly to vanilla
        mm.disable_mod("tiger2")
        mm.disable_mod("gtmf_coop")
        mm.disable_mod("gtmf_trench_dig")
        self.assertFalse(t2.exists())
        self.assertFalse((self.game_dir / "dinput8.dll").exists())
        self.assertFalse((self.game_dir / "winmm.dll").exists())
        self.assertFalse((self.game_dir / "gtmf_trench.ini").exists())
        self.assertTrue((self.game_dir / "starter_x64.exe").is_file())

        # Toggle all back ON -> fully restored!
        mm.enable_mod("tiger2")
        mm.enable_mod("gtmf_coop")
        mm.enable_mod("gtmf_trench_dig")
        self.assertTrue((t2 / "shared" / "packed_data" / "tabs_tiger2.flatdata").is_file())
        self.assertEqual(mm.check_mod_health(mm.get_mod("tiger2")), "ok")
        self.assertEqual(mm.check_mod_health(mm.get_mod("gtmf_coop")), "ok")
        self.assertEqual(mm.check_mod_health(mm.get_mod("gtmf_trench_dig")), "ok")

    def test_game_running_guard_and_repair_and_zipslip(self) -> None:
        mm = self._make_manager()
        bad_zip = Path(self._tmp.name) / "evil.zip"
        with zipfile.ZipFile(bad_zip, "w") as zf:
            zf.writestr("../escape.dll", b"BAD")
        with self.assertRaises(ModManagerError):
            mm.import_mod(bad_zip)

        pkg = Path(self._tmp.name) / "mod_ok.zip"
        with zipfile.ZipFile(pkg, "w") as zf:
            zf.writestr("desc.addpack", _real_desc_addpack("Guard Test", "Author", "guard_test", 100))
            zf.writestr("shared/packed_data/test.flatdata", b"AZP3")
        rec = mm.import_mod(pkg)

        # Block enable while game running
        self.running_procs = ["starter_x64.exe"]
        with self.assertRaises(GameRunningError):
            mm.enable_mod(rec.id)
        self.assertFalse(mm.get_mod(rec.id).enabled)

        # Allow once game closes
        self.running_procs = []
        mm.enable_mod(rec.id)
        self.assertEqual(mm.check_mod_health(mm.get_mod(rec.id)), "ok")

        # Simulate external deletion -> health flags missing_files -> repair restores it
        shutil.rmtree(self.game_dir / "data" / "addons" / "guard_test")
        self.assertEqual(mm.check_mod_health(mm.get_mod(rec.id)), "missing_files")
        mm.repair_mod(rec.id)
        self.assertEqual(mm.check_mod_health(mm.get_mod(rec.id)), "ok")


if __name__ == "__main__":
    unittest.main(verbosity=2)
