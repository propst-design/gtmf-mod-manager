# Graviteam Tactics — Mod Manager

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE) ![Status: Early WIP](https://img.shields.io/badge/Status-Early%20WIP-orange.svg)

> [!WARNING]
> **Early Work-in-Progress (WIP):** Both GTMF Mod Manager and the mods in its catalog are in active early development. Expect rough edges, bugs, and frequent updates as features are tested and refined. Please report issues on the [Issues](https://github.com/propst-design/gtmf-mod-manager/issues) page.

A fast, zero-dependency, native Windows mod manager for **Graviteam Tactics: Mius-Front** *(and **Tank Warfare: Tunisia 1943**)*.

Single ~1 MB executable — **no Python, no .NET, no installer, no fuss**. Just drag & drop mods (or install in 1 click from GitHub), toggle them **ON / OFF**, and play.

![Graviteam Tactics Mod Manager](docs/screenshot.png)

---

## Download & Quick Start

1. Download **`GTMF-Mod-Manager.exe`** from the [Releases](../../releases/latest) page.
2. Put it anywhere you like (Desktop, Downloads, or your game folder) and double-click it.
   - Automatically locates your Steam installation via Registry & `libraryfolders.vdf` (or click the path in the header to pick any folder).
   - Stores staged mods and vanilla backups cleanly in `%LOCALAPPDATA%\GTMF-Mod-Manager\` — or click **Settings** to move your Mod Storage folder to another drive (e.g. `D:` / `E:`). *(Create an empty `portable.flag` beside the `.exe` for portable mode.)*
3. Already have custom mods installed? Click **Track Installed** in the top banner to adopt them in one click.
4. Drag & drop `.gt3ext`, `.gt2extension`, `.zip`, or unpacked mod folders anywhere onto the window — then flip **ON / OFF** and click **PLAY**.

---

## What It Supports

- **1-Click GitHub Mod Installer & Updater (`Get mods`)**
  - Browse curated mods (`gtmf-coop`, `gtmf-trench-dig`, `gtmf-tiger2`, `gtmf-gore-mod`, `gtmf-tactical-qol`, `gtmf-battlefield-fx` via `catalog.json`) or paste any GitHub `owner/repo` to install straight from GitHub Releases.
  - Updates existing mods in place while keeping your exact load order and preserving your edited `.ini` configs.
  - Shows live download progress, with **Cancel** at any time.
- **Engine Addon Mods (`data/addons/<id>/` + `data/paths.cfgpack`)**
  - Imports standard Graviteam `.gt3ext` / `.gt2extension` (`core/`-wrapped), `.zip` (including zips that hold one or more `.gt3ext` files), or unpacked addon folders.
  - Refuses packages it cannot place, with the reason, and flags mods whose required partner mod is missing.
  - Reads `desc.addpack` metadata (mod name, author, version) automatically.
  - Generates GRAVITECH3 binary `data/paths.cfgpack` deterministically from an immutable vanilla backup and round-trip verifies the binary before atomic replacement.
  - **Load Order** — drag addons by their grip, or use `▲` / `▼`; top-most enabled addon receives highest override priority.
  - **Automatic 3-Way Table Auto-Merger (`_gtmf_merged`)** — when 2+ enabled addons edit the same GRAVITECH3 binary config table (`ui_params`, `qbattle`, `common_res_mod`, `ammo`, `ostovs`, `div_units_*`, `parts`, `sfx`), automatically performs a 3-way merge against vanilla into a virtual top-priority compatibility patch so multiple custom tank & unit mods work together out of the box (with higher load order winning tie-breaks).
  - **`.flatdata` (`AZP3`) Conflict Inspector** — each mod's line says "merged with", "overrides" or "overridden by", with hover tooltips listing exact shared tables.
- **Universal Plugin Loader (`gtmf_plugins/` + `sdk/gtmf_plugin_api.h`)**
  - Run unlimited native code/plugin mods (plugins) simultaneously with zero proxy-DLL slot collisions.
  - Automatically deploys an embedded, engine-hook-free `dbghelp.dll` loader whenever any plugin mod is enabled, and removes it automatically when none are active (100% compatible alongside `gtmf-coop` and `gtmf-trench-dig`).
- **Native DLL & Root-Overlay Mods**
  - Full support for DLL mods like [gtmf-coop](https://github.com/propst-design/gtmf-coop) (`dinput8.dll`), Trench Digging (`winmm.dll`), ReShade, and loose `data/` overrides.
  - **Collision guard** — refuses to silently clobber colliding files (e.g. two `dinput8.dll` mods) and names the conflicting mod.
  - **Config preservation** — syncs modified `.ini` / `.cfg` / `.json` / `.toml` files back to staging before disabling so your settings survive toggles.
- **Safe manual updates** — importing a newer copy of a mod you already have asks whether to **replace** it (keeps load order and `.ini` settings) or install it separately.
- **Co-op disclaimer** — mods from outside our catalog have not been tested in co-op and may cause desyncs. The Mod Manager says so in their details, and in a notice while the co-op mod is on. Both players need the same mods in the same load order.
- **Mod details & Visual INI Settings Editor** — click a mod to see its description, conflicts in plain language, latest release notes, and files, or configure `.ini`/`.cfg` mod settings visually with toggles and descriptions (all comments preserved) without opening Notepad.
- **Presets, Co-op Loadout Sharing & Search**
  - Dark and light appearance, chosen in **Settings**.
  - Search and filter your mod list by name or type (`All`, `Enabled`, `Addons`, `Plugins & DLLs`).
  - Save named mod presets (e.g. `Co-op Night`, `WW2 Overhaul`) and switch in one click. The toolbar shows the active preset; delete presets with **✕** in the menu.
  - **Shareable Co-op Loadouts (`GTMF-LOADOUT-v1:...`)** — copy your exact enabled mod list & load order to the clipboard in one click, and let your co-op partner paste it to auto-install missing GitHub mods and match your load order.
  - Choose **⋯ → Turn off all mods (vanilla)** anytime to cleanly disable all mods and restore your pristine `data/paths.cfgpack`.
- **Settings & Custom Mod Storage**
  - Click **Settings** to inspect disk usage, open folders, or safely move your Mod Storage / Staging folder across drives (`C:` -> `D:`/`E:`) with verified copy-and-verify migration.
- **Safety First**
  - Blocks mod changes while `starter_x64.exe` or `gtmf_coop_bridge.exe` is running.
  - Official Graviteam DLCs (`op_victory`, `stal_donets`, `ma_op_moduler`, etc.) and vanilla game binaries are protected and never deleted.
  - Launches through Steam (`steam://rungameid/312980`) so Steam Overlay and Cloud Saves work normally.
  - **Built-in SHA-256 verified auto-updater** — checks GitHub Releases asynchronously on startup (fails silently offline), shows an **Update** menu when a new release is out (open the download page, or update automatically), verifies `SHA256SUMS.txt` via Windows BCrypt before swapping, and never touches your mod store. Antivirus software may mistake the automatic update for malware and quarantine the app; if that happens, download it again from [Releases](../../releases/latest).

---

## For Mod Makers: Packaging Your Mod

Because Mius-Front has no rigid mod standard, **GTMF Mod Manager** auto-detects all 3 packaging layouts out of the box when a player drags and drops your `.zip`, `.gt3ext`, `.gt2extension`, or folder onto the window:

1. **Engine Addon Mod:** `.gt3ext` / `.gt2extension` (`core/desc.addpack` + `core/shared/...`) **or** a `.zip` with `desc.addpack` / `shared/packed_data/*.flatdata` at the root.
2. **Native DLL / Root Mod:** `.zip` containing `.dll`, `.exe`, `.ini`, or loose `data/...` overrides at the root.
3. **Hybrid Mod:** `.zip` shaped like the game root (`data/addons/<your_mod>/...` + root `.dll`/`.ini`).

You can also drop an optional **`gtmf_mod.json`** at the root of your zip to set clean metadata (automatically stripped before deploying to the game folder):

```json
{
  "id": "my_mod",
  "name": "My Awesome Mod",
  "author": "YourName",
  "version": "v1.0.0"
}
```

> **Rule of thumb:** Never ship a modified `data/paths.cfgpack` — the manager generates and verifies it automatically for every player's enabled load order.
>
> See the full copy-paste templates & checklist in **[docs/MOD_PACKAGING.md](docs/MOD_PACKAGING.md)**.

---

## Building from Source

Requires Visual Studio 2019/2022 x64 Build Tools (`cl.exe`) on Windows:

```bat
build.bat
```

`build.bat` automatically fetches the pinned third-party dependencies (`WebView2LoaderStatic.lib`, `nlohmann/json`, `miniz`), compiles **`build\GTMF-Mod-Manager.exe`**, and runs the native C++17 test suite (`build\test_native.exe`).

> **Requirements:** Windows 10/11 x64 (Microsoft Edge WebView2 Runtime is built into Windows 10/11).

---

## License

This project is open source under the [MIT License](LICENSE). Third-party build dependencies (`Microsoft.Web.WebView2`, `nlohmann/json`, `miniz`) remain under their respective licenses. Community tool, not affiliated with Graviteam.
