"""Transactional Mod Manager engine for Graviteam Tactics: Mius-Front.

Supports:
  - Engine Addon mods  (data/addons/<name>/ + data/paths.cfgpack AZCF registry)
  - Root / DLL mods    (dinput8.dll, version.dll, winmm.dll, companion exes/inis, loose overrides)
  - Hybrid mods        (both an addon folder and root files)
  - Archive imports    (.zip, .gt3ext, .gt2extension) and folder imports
  - One-click adoption of already-installed mods (e.g. tiger2, gtmf_coop)
"""
from __future__ import annotations

import copy
import json
import os
import re
import shutil
import tempfile
import zipfile
from dataclasses import dataclass, field, asdict
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

from .azcf import get_objman_rows, parse_azcf, read_desc_addpack, write_azcf
from .process_guard import get_running_game_processes

# Official DLC / vanilla addon folder names in data/addons/ that must NEVER be touched or deleted
OFFICIAL_ADDON_FOLDERS = frozenset({
    "typhoon",
    "cold_spr",
    "rage_bridge",
    "pivot",
    "op_victory",
    "predators",
    "bird_grove",
    "count_bl",
    "stal_donets",
    "don_bend",
    "far_esc",
    "gops",
    "trlakes",
})

# Vanilla root files that must NEVER be deleted (if a root mod overrides one, it is backed up & restored)
PROTECTED_ROOT_FILES = frozenset({
    "starter_x64.exe",
    "steam_api64.dll",
    "xaudio2_9redist.dll",
    "modmanager.bat",
    "modmanager.pyw",
})

# Protected top-level directories that must never be pruned when disabling root mods
PROTECTED_TOP_DIRS = frozenset({
    "bin",
    "data",
    "docs",
    "new_updates",
    "out",
    "root",
    "users",
    "gtmf_mod_manager",
    "gtmf-mod-manager",
})

# Common Windows proxy DLL filenames used by native engine mods
KNOWN_PROXY_DLLS = (
    "dinput8.dll",
    "version.dll",
    "winmm.dll",
    "dxgi.dll",
    "d3d11.dll",
    "dsound.dll",
)

# File extensions whose edits in the game root are synced back to staging on disable
USER_CONFIG_EXTENSIONS = frozenset({".ini", ".cfg", ".json", ".toml"})

# Source/dev junk excluded when importing an unpacked folder
IGNORED_IMPORT_NAMES = frozenset({
    ".git",
    ".venv",
    "__pycache__",
    ".ds_store",
    "thumbs.db",
    "desktop.ini",
})


class ModManagerError(Exception):
    """User-facing recoverable error from mod operations."""


class GameRunningError(ModManagerError):
    """Raised when attempting to mutate game files while Graviteam is running."""


class FileCollisionError(ModManagerError):
    """Raised when two enabled mods attempt to own the same deployed file."""


@dataclass
class ModRecord:
    id: str
    name: str
    kind: str  # "addon" | "dll" | "hybrid"
    enabled: bool = False
    addon_folder: str = ""  # folder name under data/addons/<addon_folder>
    authors: str = ""
    version: str = ""
    root_files: list[str] = field(default_factory=list)  # normalized POSIX relpaths under game root
    deployed_root_files: list[str] = field(default_factory=list)
    backed_up_vanilla_files: list[str] = field(default_factory=list)
    added_at: str = ""
    source_note: str = ""

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)

    @classmethod
    def from_dict(cls, raw: dict[str, Any]) -> "ModRecord":
        return cls(
            id=str(raw["id"]),
            name=str(raw.get("name", raw["id"])),
            kind=str(raw.get("kind", "addon")),
            enabled=bool(raw.get("enabled", False)),
            addon_folder=str(raw.get("addon_folder", "")),
            authors=str(raw.get("authors", "")),
            version=str(raw.get("version", "")),
            root_files=list(raw.get("root_files", [])),
            deployed_root_files=list(raw.get("deployed_root_files", [])),
            backed_up_vanilla_files=list(raw.get("backed_up_vanilla_files", [])),
            added_at=str(raw.get("added_at", "")),
            source_note=str(raw.get("source_note", "")),
        )


@dataclass
class DetectedMod:
    """An already-installed mod discovered in the game folder that isn't yet tracked."""
    suggested_id: str
    name: str
    kind: str  # "addon" | "dll"
    addon_folder: str = ""
    root_files: list[str] = field(default_factory=list)
    authors: str = ""
    version: str = ""
    detail: str = ""


def _slugify(text: str, fallback: str = "mod") -> str:
    s = re.sub(r"[^a-zA-Z0-9_]+", "_", text.strip().lower()).strip("_")
    return s[:40] if s else fallback


def _norm_rel(rel: str | Path) -> str:
    p = str(rel).replace("\\", "/").lstrip("/")
    parts = [part for part in p.split("/") if part and part != "."]
    if any(part == ".." for part in parts):
        raise ModManagerError(f"Unsafe relative path detected: {rel!r}")
    return "/".join(parts)


def _now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _safe_copy_tree(src: Path, dst: Path) -> None:
    """Copy a directory tree cleanly into dst (creating parents as needed)."""
    for dirpath, dirnames, filenames in os.walk(src):
        dirnames[:] = [d for d in dirnames if d.lower() not in IGNORED_IMPORT_NAMES]
        rel_dir = Path(dirpath).relative_to(src)
        target_dir = dst / rel_dir
        target_dir.mkdir(parents=True, exist_ok=True)
        for fname in filenames:
            if fname.lower() in IGNORED_IMPORT_NAMES:
                continue
            shutil.copy2(Path(dirpath) / fname, target_dir / fname)


def _iter_files_rel(root: Path) -> list[str]:
    """Return sorted normalized POSIX relative paths for all files under root."""
    out: list[str] = []
    if not root.exists():
        return out
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames if d.lower() not in IGNORED_IMPORT_NAMES)
        for fname in sorted(filenames):
            if fname.lower() in IGNORED_IMPORT_NAMES:
                continue
            rel = (Path(dirpath) / fname).relative_to(root)
            out.append(_norm_rel(rel))
    return out


def _atomic_write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _atomic_write_json(path: Path, payload: dict[str, Any]) -> None:
    raw = json.dumps(payload, indent=2, ensure_ascii=False).encode("utf-8")
    _atomic_write_bytes(path, raw)


class ModManager:
    """Manages Graviteam Tactics: Mius-Front mods with atomic, reversible operations."""

    def __init__(
        self,
        game_dir: Path | str,
        store_dir: Path | str | None = None,
        process_checker: Callable[[], list[str]] = get_running_game_processes,
    ) -> None:
        self.game_dir = Path(game_dir).resolve()
        default_store = Path(__file__).resolve().parent.parent / "data_store"
        self.store_dir = Path(store_dir).resolve() if store_dir else default_store
        self.mods_dir = self.store_dir / "mods"
        self.backups_dir = self.store_dir / "backups"
        self.vanilla_files_dir = self.backups_dir / "vanilla_files"
        self.vanilla_paths_backup = self.backups_dir / "paths.cfgpack.vanilla"
        self.state_path = self.store_dir / "state.json"
        self._process_checker = process_checker

        self.mods: list[ModRecord] = []
        self._validate_game_dir()
        self._ensure_store_dirs()
        self._load_state()
        self._ensure_vanilla_paths_backup()

    @property
    def paths_cfgpack(self) -> Path:
        return self.game_dir / "data" / "paths.cfgpack"

    @property
    def addons_dir(self) -> Path:
        return self.game_dir / "data" / "addons"

    def _validate_game_dir(self) -> None:
        if not self.paths_cfgpack.is_file():
            raise ModManagerError(
                f"Not a valid Graviteam Tactics: Mius-Front folder (missing data/paths.cfgpack): {self.game_dir}"
            )

    def _ensure_store_dirs(self) -> None:
        self.mods_dir.mkdir(parents=True, exist_ok=True)
        self.backups_dir.mkdir(parents=True, exist_ok=True)
        self.vanilla_files_dir.mkdir(parents=True, exist_ok=True)

    def _ensure_vanilla_paths_backup(self) -> None:
        """Create an immutable vanilla paths.cfgpack baseline if one doesn't exist yet."""
        if self.vanilla_paths_backup.is_file():
            # Verify integrity
            parse_azcf(self.vanilla_paths_backup.read_bytes())
            return

        # Prefer known pristine backup from tiger2_mod if available & valid
        candidate_orig = self.game_dir / "tiger2_mod" / "backup" / "paths.cfgpack.orig"
        if candidate_orig.is_file():
            try:
                raw = candidate_orig.read_bytes()
                doc = parse_azcf(raw)
                rows = get_objman_rows(doc)
                if all(int(r[1]) <= 4 for r in rows):
                    _atomic_write_bytes(self.vanilla_paths_backup, raw)
                    return
            except Exception:
                pass

        # Otherwise derive clean vanilla baseline by stripping custom priority >= 5 addon rows
        doc = parse_azcf(self.paths_cfgpack.read_bytes())
        rows = get_objman_rows(doc)
        clean_rows = []
        for row in rows:
            rel_path, prio = str(row[0]), int(row[1])
            norm = rel_path.replace("/", "\\").lower()
            if norm.startswith("data\\addons\\"):
                folder = norm.split("\\")[-1]
                if prio >= 5 and folder not in OFFICIAL_ADDON_FOLDERS:
                    continue
            clean_rows.append(row)
        for blk in doc["blocks"]:
            if blk.get("name") == "i_objman:objman" and blk.get("type") == 2:
                blk["rows"] = clean_rows
                break
        rebuilt = write_azcf(doc)
        # Round-trip verify before storing
        parse_azcf(rebuilt)
        _atomic_write_bytes(self.vanilla_paths_backup, rebuilt)

    def _load_state(self) -> None:
        if not self.state_path.is_file():
            self.mods = []
            return
        try:
            raw = json.loads(self.state_path.read_text(encoding="utf-8"))
            self.mods = [ModRecord.from_dict(item) for item in raw.get("mods", [])]
        except Exception as exc:
            raise ModManagerError(f"Failed to read {self.state_path}: {exc}") from exc

    def _save_state(self) -> None:
        payload = {
            "schema_version": 1,
            "updated_at": _now_iso(),
            "mods": [m.to_dict() for m in self.mods],
        }
        _atomic_write_json(self.state_path, payload)

    def _require_game_closed(self) -> None:
        running = self._process_checker()
        if running:
            joined = ", ".join(running)
            raise GameRunningError(
                f"Close Graviteam Tactics first ({joined} is running) before changing mods."
            )

    def get_running_processes(self) -> list[str]:
        return self._process_checker()

    def get_mod(self, mod_id: str) -> ModRecord:
        for mod in self.mods:
            if mod.id == mod_id:
                return mod
        raise ModManagerError(f"Mod not found: {mod_id}")

    def mod_stage_dir(self, mod_id: str) -> Path:
        return self.mods_dir / mod_id

    # ------------------------------------------------------------------
    # Health & unmanaged-mod detection
    # ------------------------------------------------------------------

    def get_registered_addon_paths(self) -> list[tuple[str, int]]:
        doc = parse_azcf(self.paths_cfgpack.read_bytes())
        return [(str(r[0]), int(r[1])) for r in get_objman_rows(doc)]

    def check_mod_health(self, mod: ModRecord) -> str:
        """Return 'ok', 'disabled', 'missing_files', or 'not_in_paths'."""
        if not mod.enabled:
            return "disabled"

        if mod.kind in ("addon", "hybrid"):
            if not mod.addon_folder:
                return "missing_files"
            deployed_addon = self.addons_dir / mod.addon_folder
            if not deployed_addon.is_dir():
                return "missing_files"
            expected_entry = f"data\\addons\\{mod.addon_folder}".lower()
            registered = {p.replace("/", "\\").lower() for p, _ in self.get_registered_addon_paths()}
            if expected_entry not in registered:
                return "not_in_paths"

        if mod.kind in ("dll", "hybrid"):
            expected = mod.deployed_root_files or mod.root_files
            for rel in expected:
                if not (self.game_dir / rel).is_file():
                    return "missing_files"

        return "ok"

    def scan_unmanaged_mods(self) -> list[DetectedMod]:
        """Find already-installed custom addons or root DLL mods not yet tracked in state.json."""
        detected: list[DetectedMod] = []
        tracked_addons = {m.addon_folder.lower() for m in self.mods if m.addon_folder}
        tracked_root_files = {
            f.lower()
            for m in self.mods
            for f in (m.deployed_root_files if m.enabled else [])
        }
        # Also ignore root files belonging to a tracked-but-disabled mod if user only wants new stuff?
        # No: if a file is currently live on disk and no ENABLED mod owns it, report it only if not owned by any tracked mod with same ID.
        tracked_ids = {m.id.lower() for m in self.mods}

        # 1. Scan data/addons/ for custom addon directories
        if self.addons_dir.is_dir():
            for child in sorted(self.addons_dir.iterdir(), key=lambda p: p.name.lower()):
                if not child.is_dir():
                    continue
                lname = child.name.lower()
                if lname in OFFICIAL_ADDON_FOLDERS or lname in tracked_addons:
                    continue
                desc_file = child / "desc.addpack"
                meta = read_desc_addpack(desc_file) if desc_file.is_file() else {}
                if meta.get("is_official"):
                    continue
                # Verify it looks like an addon (has desc.addpack or shared/ or loc_*)
                if not (desc_file.is_file() or (child / "shared").is_dir()):
                    continue
                mod_id = _slugify(child.name, "addon")
                if mod_id in tracked_ids:
                    continue
                detected.append(
                    DetectedMod(
                        suggested_id=mod_id,
                        name=meta.get("name") or child.name,
                        kind="addon",
                        addon_folder=child.name,
                        authors=meta.get("authors", ""),
                        version=meta.get("version", ""),
                        detail=f"data/addons/{child.name}",
                    )
                )

        # 2. Scan game root for known native DLL mods
        claimed_root: set[str] = set(tracked_root_files)

        # Recognize GTMF Co-op bundle specifically when dinput8.dll + gtmf_coop_bridge.exe exist
        if (
            (self.game_dir / "dinput8.dll").is_file()
            and (self.game_dir / "gtmf_coop_bridge.exe").is_file()
            and "dinput8.dll" not in claimed_root
            and "gtmf_coop" not in tracked_ids
        ):
            coop_files = ["dinput8.dll", "gtmf_coop_bridge.exe"]
            if (self.game_dir / "gtmf_coop.ini").is_file():
                coop_files.append("gtmf_coop.ini")
            claimed_root.update(f.lower() for f in coop_files)
            detected.append(
                DetectedMod(
                    suggested_id="gtmf_coop",
                    name="GTMF 2-Player Co-op Mod",
                    kind="dll",
                    root_files=coop_files,
                    authors="Custom Mod",
                    version="",
                    detail=", ".join(coop_files),
                )
            )

        # Recognize GTMF Trench Digging Mod bundle when winmm.dll + gtmf_trench.ini exist
        if (
            (self.game_dir / "winmm.dll").is_file()
            and (self.game_dir / "gtmf_trench.ini").is_file()
            and "winmm.dll" not in claimed_root
            and "gtmf_trench_dig" not in tracked_ids
        ):
            trench_files = ["winmm.dll", "gtmf_trench.ini"]
            claimed_root.update(f.lower() for f in trench_files)
            detected.append(
                DetectedMod(
                    suggested_id="gtmf_trench_dig",
                    name="GTMF Trench Digging Mod",
                    kind="dll",
                    root_files=trench_files,
                    authors="Custom Mod",
                    version="",
                    detail=", ".join(trench_files),
                )
            )

        # Generic standalone proxy DLLs in game root
        for dll_name in KNOWN_PROXY_DLLS:
            if dll_name in claimed_root:
                continue
            dll_path = self.game_dir / dll_name
            if not dll_path.is_file():
                continue
            stem = dll_path.stem.lower()
            mod_id = _slugify(f"dll_{stem}", "dll_mod")
            if mod_id in tracked_ids:
                continue
            files = [dll_name]
            # Include matching <stem>.ini if present
            ini_name = f"{stem}.ini"
            if (self.game_dir / ini_name).is_file() and ini_name not in claimed_root:
                files.append(ini_name)
            claimed_root.update(f.lower() for f in files)
            detected.append(
                DetectedMod(
                    suggested_id=mod_id,
                    name=f"{dll_name} Native Mod",
                    kind="dll",
                    root_files=files,
                    detail=", ".join(files),
                )
            )

        return detected

    def adopt_detected_mod(self, detected: DetectedMod) -> ModRecord:
        """Snapshot an already-installed mod into the manager store and track it as ENABLED."""
        mod_id = self._unique_id(detected.suggested_id)
        stage = self.mod_stage_dir(mod_id)
        if stage.exists():
            shutil.rmtree(stage)
        stage.mkdir(parents=True, exist_ok=True)

        try:
            deployed_root: list[str] = []
            if detected.kind in ("addon", "hybrid"):
                src_addon = self.addons_dir / detected.addon_folder
                if not src_addon.is_dir():
                    raise ModManagerError(f"Addon folder no longer exists: {src_addon}")
                _safe_copy_tree(src_addon, stage / "addon")

            if detected.kind in ("dll", "hybrid"):
                root_stage = stage / "root"
                root_stage.mkdir(parents=True, exist_ok=True)
                for rel in detected.root_files:
                    norm = _norm_rel(rel)
                    src_file = self.game_dir / norm
                    if not src_file.is_file():
                        raise ModManagerError(f"Expected file no longer exists: {norm}")
                    dst_file = root_stage / norm
                    dst_file.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(src_file, dst_file)
                    deployed_root.append(norm)

            rec = ModRecord(
                id=mod_id,
                name=detected.name,
                kind=detected.kind,
                enabled=True,
                addon_folder=detected.addon_folder,
                authors=detected.authors,
                version=detected.version,
                root_files=list(deployed_root),
                deployed_root_files=list(deployed_root),
                backed_up_vanilla_files=[],
                added_at=_now_iso(),
                source_note="Adopted from existing install",
            )
            self.mods.append(rec)
            self._save_state()
            return rec
        except Exception:
            if stage.exists():
                shutil.rmtree(stage, ignore_errors=True)
            raise

    # ------------------------------------------------------------------
    # Importing new mods (Archive or Folder)
    # ------------------------------------------------------------------

    def _unique_id(self, base: str) -> str:
        slug = _slugify(base, "mod")
        existing = {m.id.lower() for m in self.mods}
        if slug not in existing:
            return slug
        n = 2
        while f"{slug}_{n}" in existing:
            n += 1
        return f"{slug}_{n}"

    def _unique_addon_folder(self, base: str, ignore_mod_id: str | None = None) -> str:
        slug = _slugify(base, "custom_mod")
        used = set(OFFICIAL_ADDON_FOLDERS)
        for m in self.mods:
            if m.id != ignore_mod_id and m.addon_folder:
                used.add(m.addon_folder.lower())
        if slug not in used:
            return slug
        n = 2
        while f"{slug}_{n}" in used:
            n += 1
        return f"{slug}_{n}"

    def import_mod(self, source_path: Path | str, enable_after: bool = False) -> ModRecord:
        """Import a mod from a .zip/.gt3ext/.gt2extension archive or an unpacked directory."""
        src = Path(source_path).resolve()
        if not src.exists():
            raise ModManagerError(f"Source path does not exist: {src}")

        with tempfile.TemporaryDirectory(prefix="gtmf_mm_import_") as tmp_str:
            tmp_dir = Path(tmp_str)
            if src.is_file():
                if not zipfile.is_zipfile(src):
                    raise ModManagerError(
                        f"Unsupported file format '{src.suffix}'. Use a .zip, .gt3ext, .gt2extension, or folder."
                    )
                self._extract_zip_safely(src, tmp_dir)
                default_name = src.stem
            elif src.is_dir():
                _safe_copy_tree(src, tmp_dir)
                default_name = src.name
            else:
                raise ModManagerError(f"Unsupported source: {src}")

            classified = self._classify_extracted_tree(tmp_dir, default_name)
            mod_id = self._unique_id(classified["suggested_id"])
            stage = self.mod_stage_dir(mod_id)
            if stage.exists():
                shutil.rmtree(stage)
            stage.mkdir(parents=True, exist_ok=True)

            try:
                addon_folder = ""
                if classified["addon_src"] is not None:
                    addon_folder = self._unique_addon_folder(classified["addon_folder_hint"])
                    _safe_copy_tree(classified["addon_src"], stage / "addon")

                root_files: list[str] = []
                if classified["root_files_map"]:
                    root_stage = stage / "root"
                    root_stage.mkdir(parents=True, exist_ok=True)
                    for rel, abs_file in sorted(classified["root_files_map"].items()):
                        norm = _norm_rel(rel)
                        if norm.lower() == "data/paths.cfgpack":
                            # Never import a mod's raw paths.cfgpack directly; manager generates it cleanly
                            continue
                        dst_file = root_stage / norm
                        dst_file.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(abs_file, dst_file)
                        root_files.append(norm)

                kind = classified["kind"]
                if kind == "hybrid" and not root_files:
                    kind = "addon"
                if kind == "dll" and not root_files:
                    raise ModManagerError("No deployable mod files were found in this package.")

                rec = ModRecord(
                    id=mod_id,
                    name=classified["name"],
                    kind=kind,
                    enabled=False,
                    addon_folder=addon_folder,
                    authors=classified["authors"],
                    version=classified["version"],
                    root_files=root_files,
                    deployed_root_files=[],
                    backed_up_vanilla_files=[],
                    added_at=_now_iso(),
                    source_note=src.name,
                )
                self.mods.append(rec)
                self._save_state()
            except Exception:
                if stage.exists():
                    shutil.rmtree(stage, ignore_errors=True)
                raise

        if enable_after:
            self.enable_mod(rec.id)
            rec = self.get_mod(rec.id)
        return rec

    @staticmethod
    def _extract_zip_safely(zip_path: Path, target_dir: Path) -> None:
        target_resolved = target_dir.resolve()
        with zipfile.ZipFile(zip_path, "r") as zf:
            for member in zf.infolist():
                if member.is_dir():
                    continue
                norm = _norm_rel(member.filename)
                if not norm:
                    continue
                dest = (target_dir / norm).resolve()
                if not str(dest).startswith(str(target_resolved)):
                    raise ModManagerError(f"Blocked unsafe archive path: {member.filename!r}")
                dest.parent.mkdir(parents=True, exist_ok=True)
                with zf.open(member, "r") as src_f, open(dest, "wb") as dst_f:
                    shutil.copyfileobj(src_f, dst_f)

    def _classify_extracted_tree(self, root: Path, default_name: str) -> dict[str, Any]:
        """Unwrap single-folder wrappers and classify as addon, dll, or hybrid."""
        cur = root
        # Unwrap single top-level wrapper folder unless it's 'data' or 'core' or 'shared'
        for _ in range(3):
            entries = [p for p in cur.iterdir() if p.name.lower() not in IGNORED_IMPORT_NAMES]
            if len(entries) == 1 and entries[0].is_dir():
                only_name = entries[0].name.lower()
                if only_name not in ("data", "shared", "loc_eng", "loc_rus", "loc_pol"):
                    if only_name == "core":
                        # Standard .gt3ext / .gt2extension layout -> unwrap core/
                        cur = entries[0]
                        break
                    cur = entries[0]
                    continue
            break

        addon_src: Path | None = None
        addon_folder_hint = _slugify(default_name, "custom_mod")
        root_files_map: dict[str, Path] = {}
        meta: dict[str, Any] = {"name": "", "authors": "", "version": "", "path_id": ""}

        # Case 1: Direct addon directory (has desc.addpack or shared/packed_data/*.flatdata)
        has_desc = (cur / "desc.addpack").is_file()
        has_shared_packed = (cur / "shared" / "packed_data").is_dir() or any(
            (cur / "shared").rglob("*.flatdata")
        ) if (cur / "shared").is_dir() else False

        if has_desc or has_shared_packed:
            addon_src = cur
            if has_desc:
                meta = read_desc_addpack(cur / "desc.addpack")
                if meta.get("path_id"):
                    addon_folder_hint = _slugify(meta["path_id"], addon_folder_hint)
            if addon_folder_hint in ("core", "mod", "staged", "out", "build"):
                addon_folder_hint = _slugify(default_name, "custom_mod")
            return {
                "kind": "addon",
                "suggested_id": addon_folder_hint,
                "addon_folder_hint": addon_folder_hint,
                "name": meta.get("name") or default_name,
                "authors": meta.get("authors", ""),
                "version": meta.get("version", ""),
                "addon_src": addon_src,
                "root_files_map": {},
            }

        # Case 2: Game-root shaped package (contains data/addons/<x> and/or root DLLs/exes/inis/data overrides)
        data_addons = cur / "data" / "addons"
        addon_dir_rel_prefix: str | None = None
        if data_addons.is_dir():
            sub_addons = [
                p for p in sorted(data_addons.iterdir())
                if p.is_dir() and p.name.lower() not in OFFICIAL_ADDON_FOLDERS
            ]
            if len(sub_addons) == 1:
                addon_src = sub_addons[0]
                addon_folder_hint = _slugify(addon_src.name, addon_folder_hint)
                addon_dir_rel_prefix = f"data/addons/{addon_src.name}/".lower()
                if (addon_src / "desc.addpack").is_file():
                    meta = read_desc_addpack(addon_src / "desc.addpack")

        # Collect any remaining files as root-overlay / DLL files
        for rel in _iter_files_rel(cur):
            low = rel.lower()
            if addon_dir_rel_prefix and low.startswith(addon_dir_rel_prefix):
                continue
            if low == "data/paths.cfgpack":
                continue
            # Skip pure documentation/source junk if there are actual payload files alongside
            root_files_map[rel] = cur / rel

        # If we found an addon inside data/addons/ AND only non-functional readme files outside it, keep it clean as pure addon
        if addon_src is not None and root_files_map:
            has_functional_root = any(
                Path(r).suffix.lower() in (".dll", ".exe", ".ini", ".cfg", ".asi", ".flatdata", ".cfgpack", ".textpack")
                or r.lower().startswith("data/")
                for r in root_files_map
            )
            if not has_functional_root:
                root_files_map.clear()

        if addon_src is not None and root_files_map:
            kind = "hybrid"
        elif addon_src is not None:
            kind = "addon"
        elif root_files_map:
            # Verify it actually contains something mod-like (dll, exe, ini, flatdata, cfgpack, textpack, data/)
            has_valid_payload = any(
                Path(r).suffix.lower() in (".dll", ".exe", ".ini", ".cfg", ".asi", ".flatdata", ".cfgpack", ".textpack", ".addpack")
                or r.lower().startswith("data/")
                for r in root_files_map
            )
            if not has_valid_payload:
                raise ModManagerError(
                    "Could not find Graviteam mod files (desc.addpack, .flatdata, .dll, or data/ files) in the selected source."
                )
            kind = "dll"
        else:
            raise ModManagerError("Selected archive or folder is empty.")

        # Friendly name fallback for known root mod bundles
        display_name = meta.get("name") or default_name
        lower_root_keys = {k.lower() for k in root_files_map}
        if kind == "dll" and "dinput8.dll" in lower_root_keys and "gtmf_coop_bridge.exe" in lower_root_keys:
            display_name = "GTMF 2-Player Co-op Mod"
            addon_folder_hint = "gtmf_coop"
        elif kind == "dll" and "winmm.dll" in lower_root_keys and "gtmf_trench.ini" in lower_root_keys:
            display_name = "GTMF Trench Digging Mod"
            addon_folder_hint = "gtmf_trench_dig"

        return {
            "kind": kind,
            "suggested_id": _slugify(addon_folder_hint if addon_src else display_name, "mod"),
            "addon_folder_hint": addon_folder_hint,
            "name": display_name,
            "authors": meta.get("authors", ""),
            "version": meta.get("version", ""),
            "addon_src": addon_src,
            "root_files_map": root_files_map,
        }

    # ------------------------------------------------------------------
    # Enable / Disable / Reorder / Remove / Repair
    # ------------------------------------------------------------------

    def enable_mod(self, mod_id: str) -> ModRecord:
        self._require_game_closed()
        mod = self.get_mod(mod_id)
        if mod.enabled and self.check_mod_health(mod) == "ok":
            return mod

        stage = self.mod_stage_dir(mod.id)
        if not stage.is_dir():
            raise ModManagerError(f"Staging files missing for '{mod.name}' ({stage}).")

        # 1. Pre-flight collision check for root/DLL files
        if mod.kind in ("dll", "hybrid"):
            root_stage = stage / "root"
            files_to_deploy = _iter_files_rel(root_stage)
            self._check_root_collisions(mod.id, files_to_deploy)
        else:
            files_to_deploy = []

        # 2. Pre-flight check for addon folder safety
        if mod.kind in ("addon", "hybrid"):
            if not mod.addon_folder or mod.addon_folder.lower() in OFFICIAL_ADDON_FOLDERS:
                raise ModManagerError(f"Refusing to write to protected official addon folder: {mod.addon_folder!r}")
            if not (stage / "addon").is_dir():
                raise ModManagerError(f"Staged addon files missing for '{mod.name}'.")

        copied_root: list[str] = []
        backed_up_vanilla: list[str] = list(mod.backed_up_vanilla_files)
        addon_deployed = False

        try:
            # 3. Deploy addon directory
            if mod.kind in ("addon", "hybrid"):
                dst_addon = self.addons_dir / mod.addon_folder
                if dst_addon.exists():
                    shutil.rmtree(dst_addon)
                _safe_copy_tree(stage / "addon", dst_addon)
                addon_deployed = True

            # 4. Deploy root / DLL files with vanilla backup
            if files_to_deploy:
                root_stage = stage / "root"
                for rel in files_to_deploy:
                    dst_file = self.game_dir / rel
                    if dst_file.exists() and rel not in mod.deployed_root_files:
                        # Existing file not currently owned by this mod -> back it up before overwriting
                        if rel not in backed_up_vanilla:
                            backup_dst = self.vanilla_files_dir / rel
                            if not backup_dst.exists():
                                backup_dst.parent.mkdir(parents=True, exist_ok=True)
                                shutil.copy2(dst_file, backup_dst)
                            backed_up_vanilla.append(rel)
                    dst_file.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(root_stage / rel, dst_file)
                    copied_root.append(rel)

            # 5. Mark enabled & rebuild paths.cfgpack atomically
            mod.enabled = True
            mod.root_files = list(files_to_deploy)
            mod.deployed_root_files = list(copied_root)
            mod.backed_up_vanilla_files = list(backed_up_vanilla)
            if mod.kind in ("addon", "hybrid"):
                self.rebuild_paths_cfgpack()
            self._save_state()
            return mod

        except Exception as exc:
            # Roll back partial deployment cleanly
            for rel in reversed(copied_root):
                dst_file = self.game_dir / rel
                backup_src = self.vanilla_files_dir / rel
                if rel in backed_up_vanilla and backup_src.is_file():
                    shutil.copy2(backup_src, dst_file)
                elif dst_file.is_file() and rel.lower() not in PROTECTED_ROOT_FILES:
                    try:
                        dst_file.unlink()
                    except OSError:
                        pass
            if addon_deployed and mod.addon_folder:
                dst_addon = self.addons_dir / mod.addon_folder
                if dst_addon.exists():
                    shutil.rmtree(dst_addon, ignore_errors=True)
            mod.enabled = False
            self._save_state()
            if isinstance(exc, ModManagerError):
                raise
            raise ModManagerError(f"Failed to enable '{mod.name}': {exc}") from exc

    def disable_mod(self, mod_id: str) -> ModRecord:
        self._require_game_closed()
        mod = self.get_mod(mod_id)
        if not mod.enabled:
            return mod

        stage = self.mod_stage_dir(mod.id)

        # 1. Remove root / DLL files (syncing user configs back to staging first!)
        if mod.kind in ("dll", "hybrid"):
            root_stage = stage / "root"
            files_to_remove = list(mod.deployed_root_files or mod.root_files)
            for rel in files_to_remove:
                live_file = self.game_dir / rel
                if live_file.is_file():
                    # Sync modified user configs (e.g. gtmf_coop.ini) back to staging before removing
                    if live_file.suffix.lower() in USER_CONFIG_EXTENSIONS and root_stage.is_dir():
                        stage_file = root_stage / rel
                        stage_file.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(live_file, stage_file)

                    # Restore vanilla backup if one was saved; otherwise remove file safely
                    backup_src = self.vanilla_files_dir / rel
                    if rel in mod.backed_up_vanilla_files and backup_src.is_file():
                        shutil.copy2(backup_src, live_file)
                        try:
                            backup_src.unlink()
                        except OSError:
                            pass
                    elif rel.lower() not in PROTECTED_ROOT_FILES:
                        live_file.unlink()
                        self._prune_empty_parents(live_file.parent)

        # 2. Remove addon folder from data/addons/
        if mod.kind in ("addon", "hybrid") and mod.addon_folder:
            if mod.addon_folder.lower() not in OFFICIAL_ADDON_FOLDERS:
                dst_addon = self.addons_dir / mod.addon_folder
                if dst_addon.is_dir():
                    shutil.rmtree(dst_addon)

        # 3. Update state & rebuild paths.cfgpack atomically
        mod.enabled = False
        mod.deployed_root_files = []
        mod.backed_up_vanilla_files = []
        if mod.kind in ("addon", "hybrid"):
            self.rebuild_paths_cfgpack()
        self._save_state()
        return mod

    def toggle_mod(self, mod_id: str) -> ModRecord:
        mod = self.get_mod(mod_id)
        if mod.enabled:
            return self.disable_mod(mod_id)
        return self.enable_mod(mod_id)

    def repair_mod(self, mod_id: str) -> ModRecord:
        """Re-deploy an enabled mod cleanly if its live files or paths.cfgpack went out of sync."""
        self._require_game_closed()
        mod = self.get_mod(mod_id)
        if not mod.enabled:
            return mod
        return self.enable_mod(mod_id)

    def remove_mod(self, mod_id: str) -> None:
        """Disable (if enabled) and permanently delete a mod from the manager store."""
        self._require_game_closed()
        mod = self.get_mod(mod_id)
        if mod.enabled:
            self.disable_mod(mod_id)
        stage = self.mod_stage_dir(mod.id)
        if stage.exists():
            shutil.rmtree(stage)
        self.mods = [m for m in self.mods if m.id != mod_id]
        self._save_state()

    def move_mod(self, mod_id: str, delta: int) -> bool:
        """Move mod up (delta < 0) or down (delta > 0) in load order. Returns True if moved."""
        self._require_game_closed()
        idx = next((i for i, m in enumerate(self.mods) if m.id == mod_id), -1)
        if idx == -1:
            raise ModManagerError(f"Mod not found: {mod_id}")
        new_idx = idx + delta
        if new_idx < 0 or new_idx >= len(self.mods):
            return False
        mod = self.mods[idx]
        self.mods[idx], self.mods[new_idx] = self.mods[new_idx], self.mods[idx]
        if mod.enabled and mod.kind in ("addon", "hybrid"):
            self.rebuild_paths_cfgpack()
        self._save_state()
        return True

    def rebuild_paths_cfgpack(self) -> None:
        """Deterministically regenerate data/paths.cfgpack from vanilla baseline + enabled addons.

        Top-most enabled addon in self.mods gets highest priority (>= 5) and row index 0.
        Always verifies the serialized binary parses back identically before atomic replace.
        """
        self._ensure_vanilla_paths_backup()
        doc = parse_azcf(self.vanilla_paths_backup.read_bytes())
        base_rows = copy.deepcopy(get_objman_rows(doc))

        enabled_addons = [
            m for m in self.mods if m.enabled and m.kind in ("addon", "hybrid") and m.addon_folder
        ]

        # Strip any duplicates of enabled addon folders from base_rows
        enabled_paths_lower = {f"data\\addons\\{m.addon_folder}".lower() for m in enabled_addons}
        filtered_base = [
            r for r in base_rows if str(r[0]).replace("/", "\\").lower() not in enabled_paths_lower
        ]

        # Build custom addon rows: top of UI list = highest priority (5 + N - 1 down to 5)
        custom_rows: list[list[Any]] = []
        total = len(enabled_addons)
        for i, mod in enumerate(enabled_addons):
            prio = 5 + (total - 1 - i)
            custom_rows.append([f"data\\addons\\{mod.addon_folder}", prio])

        new_rows = custom_rows + filtered_base
        for blk in doc["blocks"]:
            if blk.get("name") == "i_objman:objman" and blk.get("type") == 2:
                blk["rows"] = new_rows
                break

        rebuilt = write_azcf(doc)

        # Round-trip verification before touching the real game file
        verified = parse_azcf(rebuilt)
        verified_rows = get_objman_rows(verified)
        if verified_rows != new_rows:
            raise ModManagerError("Internal AZCF verification failed while building data/paths.cfgpack.")

        _atomic_write_bytes(self.paths_cfgpack, rebuilt)

    def _check_root_collisions(self, mod_id: str, files: list[str]) -> None:
        wanted = {f.lower(): f for f in files}
        for other in self.mods:
            if other.id == mod_id or not other.enabled:
                continue
            for rel in other.deployed_root_files or other.root_files:
                if rel.lower() in wanted:
                    raise FileCollisionError(
                        f"Conflict on '{wanted[rel.lower()]}': already used by enabled mod '{other.name}'. "
                        f"Disable '{other.name}' first."
                    )

    def _prune_empty_parents(self, directory: Path) -> None:
        cur = directory
        while cur != self.game_dir and str(cur).startswith(str(self.game_dir)):
            rel = cur.relative_to(self.game_dir)
            if len(rel.parts) == 1 and rel.parts[0].lower() in PROTECTED_TOP_DIRS:
                break
            try:
                if any(cur.iterdir()):
                    break
                cur.rmdir()
            except OSError:
                break
            cur = cur.parent
