# Graviteam Tactics: Mius-Front — Mod Manager

A simple, robust desktop mod manager for **Graviteam Tactics: Mius-Front** that cleanly moves mods in and out of your game directory and toggles them **ON / OFF** with zero external dependencies (Python 3.10+ stdlib + Tkinter).

Supports both **engine addon mods** (`data/addons/<id>/` + binary `data/paths.cfgpack` registration) and **native DLL / root mods** (such as `dinput8.dll` / [gtmf-coop](https://github.com/propst-design/gtmf-coop), `winmm.dll` / Trench Digging, companion `.exe`/`.ini` files, and loose `data/` overrides).

## Quick Start

1. Clone or extract this repo into your **`Graviteam Tactics Mius-Front`** folder as `gtmf_mod_manager/` (or anywhere else — it will prompt for your game folder if not placed inside it).
2. Double-click **`ModManager.bat`** or **`ModManager.pyw`**.
3. If you already have custom mods installed (e.g. `data/addons/*`, `gtmf-coop`, `winmm.dll`), click **Track Installed** in the top banner to adopt them into the manager immediately.
4. Use **ON / OFF** to toggle mods, **▲ / ▼** to control addon load priority, and **+ Add Archive** / **+ Add Folder** to import `.zip`, `.gt3ext`, `.gt2extension`, or unpacked mod folders.

## Safety & Design

- **Verified binary `data/paths.cfgpack` generation** — includes a self-contained GRAVITECH3 `AZCF` reader/writer (`core/azcf.py`). Saves an immutable vanilla baseline (`data_store/backups/paths.cfgpack.vanilla`), regenerates `data/paths.cfgpack` deterministically from enabled addons in UI load order, and round-trip parses the binary back before atomic `os.replace`.
- **Official DLC & vanilla file protection** — official Graviteam DLCs (`op_victory`, `stal_donets`, `ma_op_moduler`, etc.) and vanilla binaries (`starter_x64.exe`, `steam_api64.dll`, `xaudio2_9redist.dll`) are never deleted. Any overridden vanilla file is backed up and restored on disable.
- **Game-running guard** — detects running `starter_x64.exe` / `gtmf_coop_bridge.exe` via Windows Toolhelp32 API and blocks mutations while files are locked.
- **DLL conflict guard** — refuses to silently overwrite colliding files (e.g. two `dinput8.dll` mods) and names the conflicting mod.
- **Config preservation** — syncs modified `.ini` / `.cfg` / `.json` / `.toml` files back to staging before disabling a root mod so your settings survive toggles.

## Running Tests

```bash
python -m unittest discover -s tests -v
```
