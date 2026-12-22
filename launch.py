"""Entry point for Graviteam Tactics: Mius-Front Mod Manager."""
from __future__ import annotations

import sys
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox


def _find_game_dir(cli_arg: str | None = None) -> Path | None:
    if cli_arg:
        p = Path(cli_arg).resolve()
        if (p / "data" / "paths.cfgpack").is_file():
            return p

    # Default: parent of gtmf_mod_manager/
    pkg_parent = Path(__file__).resolve().parent.parent
    if (pkg_parent / "data" / "paths.cfgpack").is_file():
        return pkg_parent

    cwd = Path.cwd().resolve()
    if (cwd / "data" / "paths.cfgpack").is_file():
        return cwd

    return None


def main(argv: list[str] | None = None) -> int:
    args = argv if argv is not None else sys.argv[1:]
    cli_dir = args[0] if args else None

    # Support launching regardless of folder name (gtmf_mod_manager or gtmf-mod-manager)
    app_root = str(Path(__file__).resolve().parent)
    if app_root not in sys.path:
        sys.path.insert(0, app_root)

    game_dir = _find_game_dir(cli_dir)
    if game_dir is None:
        tmp_root = tk.Tk()
        tmp_root.withdraw()
        messagebox.showinfo(
            "Select Game Folder",
            "Could not auto-detect Graviteam Tactics: Mius-Front.\n"
            "Please select your game folder (containing starter_x64.exe).",
        )
        chosen = filedialog.askdirectory(title="Select Graviteam Tactics: Mius-Front Folder")
        tmp_root.destroy()
        if not chosen:
            return 1
        game_dir = Path(chosen).resolve()

    from ui.app import ModManagerApp

    try:
        app = ModManagerApp(game_dir)
        app.run()
        return 0
    except Exception as exc:
        err_root = tk.Tk()
        err_root.withdraw()
        messagebox.showerror("GTMF Mod Manager — Startup Error", str(exc))
        err_root.destroy()
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
