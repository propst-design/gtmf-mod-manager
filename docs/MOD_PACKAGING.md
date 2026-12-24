# Packaging Mods for Graviteam Tactics Mod Manager

Graviteam Tactics: Mius-Front does not have a single rigid mod ecosystem, so **GTMF Mod Manager** automatically recognizes all standard archive/folder layouts — including official `.gt3ext` / `.gt2extension` packs, regular `.zip` files, and native DLL mods.

Players install your mod simply by **dragging and dropping your `.zip` / `.gt3ext` / folder onto the Mod Manager window**.

---

## Supported Archive Formats

- **`.zip`** (recommended — works on every OS without extra tools)
- **`.gt3ext`** / **`.gt2extension`** (standard Graviteam ZIP-based extension packages)
- **Unpacked folders**

*(Note: `.rar` and `.7z` archives are not extracted directly — please distribute `.zip` or `.gt3ext` for 1-step drag-and-drop.)*

---

## Optional `gtmf_mod.json` Manifest (Recommended for DLL & Hybrid Mods)

Drop an optional **`gtmf_mod.json`** at the top level of your `.zip` or folder so the Mod Manager displays your mod's exact name, author, version, and clean folder ID:

```json
{
  "id": "my_awesome_mod",
  "name": "My Awesome Mod",
  "author": "YourName",
  "version": "v1.0.0",
  "description": "One or two sentences shown in the mod's details panel."
}
```

- **100% optional:** Existing `.gt3ext` mods using `desc.addpack` and plain DLL zips work without it.
- **Clean deployment:** `gtmf_mod.json` is automatically stripped when deploying into the player's game directory — it never clutters the game folder.
- **Optional `"addon_folder"` field:** If your mod includes an addon, you can specify the exact folder name under `data/addons/<addon_folder>/` (defaults to `path` in `desc.addpack` or the archive name).

---

## The 3 Mod Package Layouts

### 1. Engine Addon Mod (Tanks, Units, Maps, Campaigns, Sounds, UI)

Use either Graviteam's `core/` wrapper (`.gt3ext` / `.gt2extension`) **or** put the addon contents directly at the root of your `.zip` (a single outer wrapper folder is also unwrapped automatically):

```text
my_tank_mod.zip
├── gtmf_mod.json                (optional — overrides desc.addpack display metadata)
├── desc.addpack                 (GRAVITECH3 addon descriptor)
├── shared/
│   └── packed_data/
│       ├── gos_my_tank.flatdata
│       ├── tex_my_tank.flatdata
│       └── tabs_my_tank.flatdata
└── loc_eng/
    ├── packed_data/
    │   └── text_loc.flatdata
    └── text/
        └── 99_my_tank.textpack
```

Or standard `.gt3ext` layout:

```text
my_tank_mod.gt3ext
└── core/
    ├── desc.addpack
    ├── shared/...
    └── loc_eng/...
```

A readme or outer folder around `core/` is fine, and so is a `.zip` holding one or more `.gt3ext` files (each becomes its own mod). `.7z` and `.rar` are not supported.

**What the manager does automatically:**
- Reads `name`, `authors`, and `version` from `desc.addpack` (or `gtmf_mod.json` if present).
- Deploys to `data/addons/<addon_folder>/` when enabled and removes it cleanly when disabled.
- Registers the addon in `data/paths.cfgpack` with exact priority matching the user's UI load order (top-most enabled addon wins).
- Inspects `.flatdata` (`AZP3`) tables to warn players if two enabled addons both override the same table (e.g. `ui_params`, `common_res_mod`, `qbattle`).

---

### 2. Universal Plugin Mod (`gtmf_plugins/` — Recommended for New Code Mods!)

No proxy-DLL boilerplate needed! Compile a normal x64 `.dll` (or `.asi`), include **`sdk/gtmf_plugin_api.h`**, and declare `"kind": "plugin"` in `gtmf_mod.json` (or put files under `gtmf_plugins/<your_mod>/`):

```text
my_plugin_mod.zip
├── gtmf_mod.json                ("kind": "plugin")
├── my_plugin.dll                (normal DLL — exports optional gtmf_plugin_init)
└── my_plugin.ini                (optional user config — preserved across OFF/ON toggles!)
```

Example `gtmf_mod.json`:

```json
{
  "id": "my_plugin",
  "name": "My Gameplay Plugin",
  "author": "YourName",
  "version": "v1.0.0",
  "kind": "plugin"
}
```

**What the manager does automatically:**
- Deploys your files cleanly into `gtmf_plugins/<id>/` so unlimited plugins can run side-by-side with zero DLL slot collisions.
- Automatically deploys the built-in `dbghelp.dll` Universal Plugin Loader (zero engine hooks, zero conflict with `dinput8.dll` / `winmm.dll`) whenever 1+ plugin mods are enabled, and removes it cleanly when all plugin mods are disabled.
- Logs loaded plugins and errors to `gtmf_plugins/loader.log`, and plugins can attach to `gtmf_try_get_coop_api()` from `sdk/gtmf_plugin_api.h` when Co-op is enabled.

---

### 3. Legacy Native Proxy-DLL / Root-Overlay Mod (Co-op, ReShade, Loose Overrides)

Put your runtime files directly at the top level of your `.zip` (or inside one wrapper folder):

```text
my_dll_mod.zip
├── gtmf_mod.json                (optional, recommended!)
├── winmm.dll                    (or dinput8.dll, version.dll, etc.)
├── my_mod.ini                   (user-editable config — preserved across OFF/ON toggles!)
└── data/                        (optional loose overrides under data/)
    └── ...
```

**What the manager does automatically:**
- Copies files to the game root on enable and removes them cleanly on disable.
- **Collision protection:** Refuses to silently overwrite another enabled mod's DLL (e.g. two `dinput8.dll` mods) and tells the player which mod conflicts.
- **Config preservation:** Before disabling, any modified `.ini`, `.cfg`, `.json`, or `.toml` files in the game root are synced back to staging so user settings survive toggles.
- **Vanilla safety:** If a mod overrides an existing vanilla file, the original is backed up automatically and restored on disable.

---

### 3. Hybrid Mod (Addon + Native DLL Together)

Shape your `.zip` like the game root:

```text
my_hybrid_mod.zip
├── gtmf_mod.json                (optional)
├── winmm.dll
├── my_hybrid.ini
└── data/
    └── addons/
        └── my_hybrid/
            ├── desc.addpack
            └── shared/packed_data/tabs_my_hybrid.flatdata
```

The manager detects it as a **`HYBRID`** mod and manages both the `data/addons/my_hybrid/` registration and the root DLL/INI files together under a single **ON / OFF** toggle.

---

## Important Rules (What NOT to Include)

1. **Do NOT include `data/paths.cfgpack`.** The manager generates `data/paths.cfgpack` dynamically from each player's immutable vanilla baseline + enabled addons. If a zip includes `data/paths.cfgpack`, the manager automatically ignores it.
2. **Do NOT reuse official DLC folder names** (`op_victory`, `stal_donets`, `typhoon`, `cold_spr`, `rage_bridge`, `pivot`, `predators`, `bird_grove`, `count_bl`, `don_bend`, `far_esc`, `gops`, `trlakes`). Choose a unique lowercase slug for your addon folder.
3. **Avoid colliding on `dinput8.dll` if possible** when writing a new DLL mod — `gtmf-coop` uses `dinput8.dll` (and exposes a plugin ABI), while `gtmf-trench-dig` uses `winmm.dll`. Using a non-colliding proxy DLL (or attaching to an existing host) lets players enable multiple DLL mods together.
4. **Do NOT include build artifacts or source folders** (`.obj`, `.pdb`, `.git`, etc.) inside your release `.zip`.

---

## Quick Pre-Release Test Checklist

1. Drag your finished `.zip` or `.gt3ext` onto `GTMF-Mod-Manager.exe`.
2. Confirm the **Name**, **Badge** (`ADDON` / `DLL` / `HYBRID`), **Author**, and **Version** look right.
3. Toggle **ON** -> click **PLAY** -> verify your mod works in-game.
4. Close the game, toggle **OFF**, and confirm your game folder returns cleanly to vanilla.
