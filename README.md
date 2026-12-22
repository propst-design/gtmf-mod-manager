# Graviteam Tactics — Mod Manager

A fast, zero-dependency, native Windows mod manager for **Graviteam Tactics: Mius-Front** *(and **Tank Warfare: Tunisia 1943**)*.

Single ~870 KB executable — **no Python, no .NET, no installer, no fuss**. Just drag & drop mods, toggle them **ON / OFF**, and play.

---

## Download & Quick Start

1. Download **`GTMF-Mod-Manager.exe`** from the [Releases](../../releases/latest) page.
2. Put it anywhere you like (Desktop, Downloads, or your game folder) and double-click it.
   - Automatically locates your Steam installation via Registry & `libraryfolders.vdf` (or click the path in the header to pick any folder).
   - Stores staged mods and vanilla backups cleanly in `%LOCALAPPDATA%\GTMF-Mod-Manager\` (create an empty `portable.flag` beside the `.exe` for portable mode).
3. Already have custom mods installed? Click **Track Installed** in the top banner to adopt them in one click.
4. Drag & drop `.gt3ext`, `.gt2extension`, `.zip`, or unpacked mod folders anywhere onto the window — then flip **ON / OFF** and click **PLAY**.

---

## What It Supports

- **Engine Addon Mods (`data/addons/<id>/` + `data/paths.cfgpack`)**
  - Imports standard Graviteam `.gt3ext` / `.gt2extension` (`core/`-wrapped), `.zip`, or unpacked addon folders.
  - Reads `desc.addpack` metadata (mod name, author, version) automatically.
  - Generates GRAVITECH3 binary `data/paths.cfgpack` deterministically from an immutable vanilla backup and round-trip verifies the binary before atomic replacement.
  - **Load Order (`▲` / `▼`)** — top-most enabled addon receives highest override priority.
  - **`.flatdata` (`AZP3`) Conflict Inspector** — scans enabled addons and shows `OVERRIDES` / `OVERRIDDEN` badges (with hover tooltips listing exact shared tables like `ui_params` or `common_res_mod`).
- **Native DLL & Root-Overlay Mods**
  - Full support for DLL mods like [gtmf-coop](https://github.com/propst-design/gtmf-coop) (`dinput8.dll`), Trench Digging (`winmm.dll`), ReShade, and loose `data/` overrides.
  - **Collision guard** — refuses to silently clobber colliding files (e.g. two `dinput8.dll` mods) and names the conflicting mod.
  - **Config preservation** — syncs modified `.ini` / `.cfg` / `.json` / `.toml` files back to staging before disabling so your settings survive toggles.
- **Presets & 1-Click Restore Vanilla**
  - Save named mod presets (e.g. `Co-op Night`, `WW2 Overhaul`) and switch in one click.
  - Click **Vanilla** anytime to cleanly disable all mods and restore your pristine `data/paths.cfgpack`.
- **Safety First**
  - Blocks mod changes while `starter_x64.exe` or `gtmf_coop_bridge.exe` is running.
  - Official Graviteam DLCs (`op_victory`, `stal_donets`, `ma_op_moduler`, etc.) and vanilla game binaries are protected and never deleted.
  - Launches through Steam (`steam://rungameid/312980`) so Steam Overlay and Cloud Saves work normally.
  - **Built-in SHA-256 verified auto-updater** — checks GitHub Releases asynchronously on startup (fails silently offline), shows a 1-click **Update & Restart** banner when a new release is out, verifies `SHA256SUMS.txt` via Windows BCrypt before swapping, and never touches your mod store.

---

## Building from Source

Requires Visual Studio 2019/2022 x64 Build Tools (`cl.exe`) on Windows:

```bat
build.bat
```

`build.bat` automatically fetches the pinned third-party dependencies (`WebView2LoaderStatic.lib`, `nlohmann/json`, `miniz`), compiles **`build\GTMF-Mod-Manager.exe`**, and runs the native C++17 test suite (`build\test_native.exe`).

> **Requirements:** Windows 10/11 x64 (Microsoft Edge WebView2 Runtime is built into Windows 10/11).
