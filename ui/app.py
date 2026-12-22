"""Simple, robust, dark-slate tactical GUI for Graviteam Tactics: Mius-Front Mod Manager."""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk
from typing import Callable

try:
    from ..core.mod_manager import (
        DetectedMod,
        FileCollisionError,
        GameRunningError,
        ModManager,
        ModManagerError,
        ModRecord,
    )
except ImportError:
    from core.mod_manager import (
        DetectedMod,
        FileCollisionError,
        GameRunningError,
        ModManager,
        ModManagerError,
        ModRecord,
    )

# Dark Tactical Slate & Olive Palette
C_BG = "#14171a"
C_HEADER = "#101316"
C_SURFACE = "#1c2126"
C_SURFACE_HOVER = "#232930"
C_BORDER = "#2b333b"
C_TEXT = "#e6ebf0"
C_MUTED = "#8b96a3"
C_DIM = "#606a75"

C_ON_BG = "#1f3d2b"
C_ON_FG = "#7be09b"
C_ON_BORDER = "#38754e"
C_ON_HOVER = "#285038"

C_OFF_BG = "#23282e"
C_OFF_FG = "#96a1ad"
C_OFF_BORDER = "#39424c"
C_OFF_HOVER = "#2e353d"

C_PRIMARY_BG = "#3f6a48"
C_PRIMARY_HOVER = "#4d8058"
C_PRIMARY_FG = "#f3f7f4"

C_BTN_BG = "#222830"
C_BTN_HOVER = "#2c343e"
C_BTN_BORDER = "#353f4a"
C_BTN_FG = "#dce3ea"

C_DANGER_BG = "#361e20"
C_DANGER_HOVER = "#4d272a"
C_DANGER_FG = "#ff9494"
C_DANGER_BORDER = "#75383c"

C_WARN_BG = "#2d2517"
C_WARN_BORDER = "#6e5525"
C_WARN_FG = "#f2c66d"

BADGE_STYLES = {
    "addon": ("#1a2b3c", "#7cbdf5", "ADDON"),
    "dll": ("#332817", "#ebb963", "DLL"),
    "hybrid": ("#292038", "#c49ff5", "HYBRID"),
}

FONT_FAMILY = "Segoe UI"
MONO_FAMILY = "Consolas"


def _enable_windows_dpi_awareness() -> None:
    if sys.platform != "win32":
        return
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(1)
    except Exception:
        try:
            ctypes.windll.user32.SetProcessDPIAware()
        except Exception:
            pass


def _apply_windows_dark_titlebar(root: tk.Tk) -> None:
    if sys.platform != "win32":
        return
    try:
        root.update_idletasks()
        hwnd = ctypes.windll.user32.GetParent(root.winfo_id())
        val = ctypes.c_int(1)
        # 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (Win10 2004+ / Win11), fallback 19
        res = ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 20, ctypes.byref(val), ctypes.sizeof(val))
        if res != 0:
            ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 19, ctypes.byref(val), ctypes.sizeof(val))
    except Exception:
        pass


class FlatButton(tk.Label):
    """Crisp, border-styled clickable button with hover & disabled states."""

    def __init__(
        self,
        parent: tk.Widget,
        text: str,
        command: Callable[[], None],
        bg: str = C_BTN_BG,
        hover_bg: str = C_BTN_HOVER,
        fg: str = C_BTN_FG,
        border: str = C_BTN_BORDER,
        font: tuple = (FONT_FAMILY, 9, "bold"),
        padx: int = 12,
        pady: int = 6,
        width: int | None = None,
    ) -> None:
        self._bg = bg
        self._hover_bg = hover_bg
        self._fg = fg
        self._border = border
        self._command = command
        self._disabled = False

        kwargs: dict = dict(
            text=text,
            bg=bg,
            fg=fg,
            font=font,
            padx=padx,
            pady=pady,
            cursor="hand2",
            highlightthickness=1,
            highlightbackground=border,
            highlightcolor=border,
        )
        if width is not None:
            kwargs["width"] = width
        super().__init__(parent, **kwargs)

        self.bind("<Enter>", self._on_enter)
        self.bind("<Leave>", self._on_leave)
        self.bind("<Button-1>", self._on_click)

    def set_disabled(self, disabled: bool) -> None:
        self._disabled = disabled
        if disabled:
            self.configure(bg="#191d21", fg=C_DIM, cursor="arrow", highlightbackground="#252b31")
        else:
            self.configure(bg=self._bg, fg=self._fg, cursor="hand2", highlightbackground=self._border)

    def _on_enter(self, _evt: tk.Event) -> None:
        if not self._disabled:
            self.configure(bg=self._hover_bg)

    def _on_leave(self, _evt: tk.Event) -> None:
        if not self._disabled:
            self.configure(bg=self._bg)

    def _on_click(self, _evt: tk.Event) -> None:
        if not self._disabled and self._command:
            self._command()


class ModManagerApp:
    """Main Tkinter desktop window for GTMF Mod Manager."""

    def __init__(self, game_dir: Path | str, root: tk.Tk | None = None) -> None:
        _enable_windows_dpi_awareness()
        self.manager = ModManager(game_dir)
        self.root = root or tk.Tk()
        self.root.title("Graviteam Tactics: Mius-Front — Mod Manager")
        self.root.configure(bg=C_BG)
        self.root.minsize(760, 480)
        self._center_window(900, 600)

        # Reuse official game icon if available
        ico_path = self.manager.game_dir / "data" / "common" / "shared" / "icons" / "gtmf.ico"
        if ico_path.is_file():
            try:
                self.root.iconbitmap(default=str(ico_path))
            except Exception:
                pass

        self._game_running = False
        self._detected_unmanaged: list[DetectedMod] = []
        self._mutating_buttons: list[FlatButton] = []
        self._poll_job: str | None = None

        self._build_layout()
        _apply_windows_dark_titlebar(self.root)
        self.refresh_all(status_msg="Ready. All game files verified.")
        self._schedule_process_poll()

    def _center_window(self, w: int, h: int) -> None:
        sw = self.root.winfo_screenwidth()
        sh = self.root.winfo_screenheight()
        x = max(0, (sw - w) // 2)
        y = max(0, (sh - h) // 2)
        self.root.geometry(f"{w}x{h}+{x}+{y}")

    def _build_layout(self) -> None:
        # 1. Header Bar
        header = tk.Frame(self.root, bg=C_HEADER, padx=18, pady=14)
        header.pack(fill=tk.X)

        title_col = tk.Frame(header, bg=C_HEADER)
        title_col.pack(side=tk.LEFT, fill=tk.X, expand=True)

        tk.Label(
            title_col,
            text="GRAVITEAM TACTICS: MIUS-FRONT",
            bg=C_HEADER,
            fg=C_TEXT,
            font=(FONT_FAMILY, 13, "bold"),
            anchor="w",
        ).pack(anchor="w")

        tk.Label(
            title_col,
            text=f"Mod Manager  •  {self.manager.game_dir}",
            bg=C_HEADER,
            fg=C_MUTED,
            font=(FONT_FAMILY, 9),
            anchor="w",
        ).pack(anchor="w", pady=(2, 0))

        right_hdr = tk.Frame(header, bg=C_HEADER)
        right_hdr.pack(side=tk.RIGHT)

        self.lbl_game_status = tk.Label(
            right_hdr,
            text="● READY",
            bg=C_ON_BG,
            fg=C_ON_FG,
            font=(FONT_FAMILY, 9, "bold"),
            padx=10,
            pady=5,
            highlightthickness=1,
            highlightbackground=C_ON_BORDER,
        )
        self.lbl_game_status.pack(side=tk.LEFT, padx=(0, 10))

        self.btn_launch = FlatButton(
            right_hdr,
            text="▶  LAUNCH GAME",
            command=self._on_launch_game,
            bg=C_PRIMARY_BG,
            hover_bg=C_PRIMARY_HOVER,
            fg=C_PRIMARY_FG,
            border="#578c62",
            font=(FONT_FAMILY, 9, "bold"),
            padx=14,
            pady=6,
        )
        self.btn_launch.pack(side=tk.LEFT)

        tk.Frame(self.root, bg=C_BORDER, height=1).pack(fill=tk.X)

        # 2. Action Toolbar
        toolbar = tk.Frame(self.root, bg=C_BG, padx=18, pady=12)
        toolbar.pack(fill=tk.X)

        self.btn_add_archive = FlatButton(
            toolbar,
            text="+ Add Archive (.zip / .gt3ext)",
            command=self._on_add_archive,
        )
        self.btn_add_archive.pack(side=tk.LEFT, padx=(0, 8))

        self.btn_add_folder = FlatButton(
            toolbar,
            text="+ Add Folder",
            command=self._on_add_folder,
        )
        self.btn_add_folder.pack(side=tk.LEFT, padx=(0, 8))

        self.btn_refresh = FlatButton(
            toolbar,
            text="↻ Refresh",
            command=lambda: self.refresh_all("Refreshed mod state."),
        )
        self.btn_refresh.pack(side=tk.LEFT)

        # Right-aligned utility shortcuts
        FlatButton(
            toolbar,
            text="Game Folder",
            command=lambda: self._open_in_explorer(self.manager.game_dir),
            padx=10,
            pady=6,
            font=(FONT_FAMILY, 9),
        ).pack(side=tk.RIGHT)

        FlatButton(
            toolbar,
            text="Mods Store",
            command=lambda: self._open_in_explorer(self.manager.mods_dir),
            padx=10,
            pady=6,
            font=(FONT_FAMILY, 9),
        ).pack(side=tk.RIGHT, padx=(0, 8))

        # 3. Unmanaged-mods banner container (packed dynamically only when non-empty)
        self.banner_container = tk.Frame(self.root, bg=C_BG, padx=18)

        # 4. Mod list section header
        self.list_hdr = tk.Frame(self.root, bg=C_BG, padx=20, pady=4)
        self.list_hdr.pack(fill=tk.X)
        tk.Label(
            self.list_hdr,
            text="MODS  (TOP = HIGHEST ADDON PRIORITY)",
            bg=C_BG,
            fg=C_DIM,
            font=(FONT_FAMILY, 8, "bold"),
        ).pack(side=tk.LEFT)
        self.lbl_count_top = tk.Label(
            self.list_hdr,
            text="",
            bg=C_BG,
            fg=C_MUTED,
            font=(FONT_FAMILY, 9),
        )
        self.lbl_count_top.pack(side=tk.RIGHT)

        # 5. Scrollable Canvas for Mod Cards (dark-themed ttk scrollbar shown only on overflow)
        style = ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except Exception:
            pass
        style.configure(
            "Dark.Vertical.TScrollbar",
            background=C_BTN_BG,
            troughcolor=C_BG,
            bordercolor=C_BG,
            darkcolor=C_BTN_BG,
            lightcolor=C_BTN_BG,
            arrowcolor=C_MUTED,
            relief="flat",
        )
        style.map(
            "Dark.Vertical.TScrollbar",
            background=[("active", C_BTN_HOVER), ("pressed", C_BORDER)],
        )

        list_outer = tk.Frame(self.root, bg=C_BG, padx=18)
        list_outer.pack(fill=tk.BOTH, expand=True, pady=(0, 8))

        self.canvas = tk.Canvas(
            list_outer,
            bg=C_BG,
            highlightthickness=0,
            bd=0,
        )
        self.scrollbar = ttk.Scrollbar(
            list_outer,
            orient="vertical",
            command=self.canvas.yview,
            style="Dark.Vertical.TScrollbar",
        )
        self.canvas.configure(yscrollcommand=self.scrollbar.set)
        self._scrollbar_visible = False
        self.canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

        self.list_frame = tk.Frame(self.canvas, bg=C_BG)
        self.canvas_window = self.canvas.create_window((0, 0), window=self.list_frame, anchor="nw")

        self.list_frame.bind("<Configure>", self._on_frame_configure)
        self.canvas.bind("<Configure>", self._on_canvas_configure)
        self.root.bind_all("<MouseWheel>", self._on_mousewheel)

        # 6. Footer Status Bar
        tk.Frame(self.root, bg=C_BORDER, height=1).pack(fill=tk.X)
        footer = tk.Frame(self.root, bg=C_HEADER, padx=18, pady=9)
        footer.pack(fill=tk.X)

        self.lbl_status = tk.Label(
            footer,
            text="Ready",
            bg=C_HEADER,
            fg=C_MUTED,
            font=(FONT_FAMILY, 9),
            anchor="w",
        )
        self.lbl_status.pack(side=tk.LEFT, fill=tk.X, expand=True)

        self.lbl_footer_right = tk.Label(
            footer,
            text="",
            bg=C_HEADER,
            fg=C_DIM,
            font=(MONO_FAMILY, 9),
            anchor="e",
        )
        self.lbl_footer_right.pack(side=tk.RIGHT)

    def _update_scrollbar_visibility(self) -> None:
        needs_scroll = self.list_frame.winfo_reqheight() > max(1, self.canvas.winfo_height())
        if needs_scroll and not self._scrollbar_visible:
            self.scrollbar.pack(side=tk.RIGHT, fill=tk.Y, padx=(6, 0))
            self._scrollbar_visible = True
        elif not needs_scroll and self._scrollbar_visible:
            self.scrollbar.pack_forget()
            self._scrollbar_visible = False
            self.canvas.yview_moveto(0.0)

    def _on_frame_configure(self, _evt: tk.Event) -> None:
        self.canvas.configure(scrollregion=self.canvas.bbox("all"))
        self._update_scrollbar_visibility()

    def _on_canvas_configure(self, evt: tk.Event) -> None:
        self.canvas.itemconfigure(self.canvas_window, width=evt.width)
        self._update_scrollbar_visibility()

    def _on_mousewheel(self, evt: tk.Event) -> None:
        if self.list_frame.winfo_reqheight() > self.canvas.winfo_height():
            self.canvas.yview_scroll(int(-1 * (evt.delta / 120)), "units")

    # ------------------------------------------------------------------
    # State rendering & polling
    # ------------------------------------------------------------------

    def set_status(self, message: str, kind: str = "info") -> None:
        color = C_MUTED
        if kind == "ok":
            color = C_ON_FG
        elif kind == "warn":
            color = C_WARN_FG
        elif kind == "error":
            color = C_DANGER_FG
        self.lbl_status.configure(text=message, fg=color)

    def _schedule_process_poll(self) -> None:
        self._update_game_running_state()
        self._poll_job = self.root.after(2000, self._schedule_process_poll)

    def _update_game_running_state(self) -> None:
        running = self.manager.get_running_processes()
        is_running = bool(running)
        if is_running != self._game_running:
            self._game_running = is_running
            self._apply_lock_visuals(running)
        elif is_running:
            self._apply_lock_visuals(running)

    def _apply_lock_visuals(self, running: list[str]) -> None:
        if running:
            self.lbl_game_status.configure(
                text=f"● GAME RUNNING ({running[0]})",
                bg=C_DANGER_BG,
                fg=C_DANGER_FG,
                highlightbackground=C_DANGER_BORDER,
            )
            self.btn_launch.set_disabled(True)
            for btn in self._mutating_buttons:
                btn.set_disabled(True)
        else:
            self.lbl_game_status.configure(
                text="● READY",
                bg=C_ON_BG,
                fg=C_ON_FG,
                highlightbackground=C_ON_BORDER,
            )
            self.btn_launch.set_disabled(False)
            for btn in self._mutating_buttons:
                btn.set_disabled(False)

    def refresh_all(self, status_msg: str | None = None, status_kind: str = "info") -> None:
        self._detected_unmanaged = self.manager.scan_unmanaged_mods()
        self._render_banner()
        self._render_mod_list()
        self._update_counters()
        self._update_game_running_state()
        if status_msg:
            self.set_status(status_msg, status_kind)

    def _update_counters(self) -> None:
        total = len(self.manager.mods)
        enabled = sum(1 for m in self.manager.mods if m.enabled)
        self.lbl_count_top.configure(text=f"{enabled} enabled  /  {total} total")
        self.lbl_footer_right.configure(text=f"{enabled} ON  •  {total - enabled} OFF")

    def _render_banner(self) -> None:
        for child in self.banner_container.winfo_children():
            child.destroy()

        if not self._detected_unmanaged:
            self.banner_container.pack_forget()
            return

        self.banner_container.pack(fill=tk.X, pady=(0, 8), before=self.list_hdr)
        box = tk.Frame(
            self.banner_container,
            bg=C_WARN_BG,
            padx=12,
            pady=10,
            highlightthickness=1,
            highlightbackground=C_WARN_BORDER,
        )
        box.pack(fill=tk.X)

        names = ", ".join(d.name for d in self._detected_unmanaged)
        count = len(self._detected_unmanaged)
        noun = "mod" if count == 1 else "mods"

        FlatButton(
            box,
            text="Track Installed",
            command=self._on_adopt_all,
            bg="#4a391a",
            hover_bg="#5e4922",
            fg="#ffe29e",
            border=C_WARN_BORDER,
            font=(FONT_FAMILY, 9, "bold"),
            padx=12,
            pady=4,
        ).pack(side=tk.RIGHT, padx=(12, 0))

        tk.Label(
            box,
            text=f"Detected {count} already-installed {noun}: {names}",
            bg=C_WARN_BG,
            fg=C_WARN_FG,
            font=(FONT_FAMILY, 9, "bold"),
            anchor="w",
            justify="left",
            wraplength=650,
        ).pack(side=tk.LEFT, fill=tk.X, expand=True)

    def _render_mod_list(self) -> None:
        for child in self.list_frame.winfo_children():
            child.destroy()
        self._mutating_buttons = []

        if not self.manager.mods:
            empty = tk.Frame(
                self.list_frame,
                bg=C_SURFACE,
                padx=24,
                pady=44,
                highlightthickness=1,
                highlightbackground=C_BORDER,
            )
            empty.pack(fill=tk.X, pady=(6, 0))
            tk.Label(
                empty,
                text="No mods tracked yet",
                bg=C_SURFACE,
                fg=C_TEXT,
                font=(FONT_FAMILY, 11, "bold"),
            ).pack()
            hint = (
                "Click 'Track Installed' above to manage mods already in your game folder,\n"
                "or use '+ Add Archive' / '+ Add Folder' to import new mods."
                if self._detected_unmanaged
                else "Click '+ Add Archive' (.zip / .gt3ext / .gt2extension) or '+ Add Folder' to add your first mod."
            )
            tk.Label(
                empty,
                text=hint,
                bg=C_SURFACE,
                fg=C_MUTED,
                font=(FONT_FAMILY, 9),
                justify="center",
            ).pack(pady=(6, 0))
            return

        # Compute addon load order numbers for enabled addons
        addon_rank: dict[str, int] = {}
        rank = 1
        for m in self.manager.mods:
            if m.enabled and m.kind in ("addon", "hybrid"):
                addon_rank[m.id] = rank
                rank += 1

        total = len(self.manager.mods)
        for idx, mod in enumerate(self.manager.mods):
            self._build_mod_card(mod, idx, total, addon_rank.get(mod.id))

        if self._game_running:
            for btn in self._mutating_buttons:
                btn.set_disabled(True)

    def _build_mod_card(self, mod: ModRecord, idx: int, total: int, prio_rank: int | None) -> None:
        health = self.manager.check_mod_health(mod)
        card_border = C_ON_BORDER if (mod.enabled and health == "ok") else (
            C_WARN_BORDER if mod.enabled and health != "ok" else C_BORDER
        )

        card = tk.Frame(
            self.list_frame,
            bg=C_SURFACE,
            padx=12,
            pady=10,
            highlightthickness=1,
            highlightbackground=card_border,
        )
        card.pack(fill=tk.X, pady=(0, 8))

        # Left: Big unambiguous ON / OFF toggle button
        toggle_btn = FlatButton(
            card,
            text="ON" if mod.enabled else "OFF",
            command=lambda mid=mod.id: self._on_toggle(mid),
            bg=C_ON_BG if mod.enabled else C_OFF_BG,
            hover_bg=C_ON_HOVER if mod.enabled else C_OFF_HOVER,
            fg=C_ON_FG if mod.enabled else C_OFF_FG,
            border=C_ON_BORDER if mod.enabled else C_OFF_BORDER,
            font=(FONT_FAMILY, 10, "bold"),
            padx=10,
            pady=6,
            width=5,
        )
        toggle_btn.pack(side=tk.LEFT, padx=(0, 14))
        self._mutating_buttons.append(toggle_btn)

        # Right: Reorder ▲ ▼ and Remove ✕ controls (packed before center so center expands cleanly)
        actions = tk.Frame(card, bg=C_SURFACE)
        actions.pack(side=tk.RIGHT, padx=(10, 0))

        if mod.enabled and health != "ok":
            repair_btn = FlatButton(
                actions,
                text="Repair",
                command=lambda mid=mod.id: self._on_repair(mid),
                bg="#4a391a",
                hover_bg="#5e4922",
                fg=C_WARN_FG,
                border=C_WARN_BORDER,
                font=(FONT_FAMILY, 9, "bold"),
                padx=8,
                pady=4,
            )
            repair_btn.pack(side=tk.LEFT, padx=(0, 6))
            self._mutating_buttons.append(repair_btn)

        up_btn = FlatButton(
            actions,
            text="▲",
            command=lambda mid=mod.id: self._on_move(mid, -1),
            padx=7,
            pady=4,
            font=(FONT_FAMILY, 8),
        )
        up_btn.pack(side=tk.LEFT, padx=(0, 4))
        if idx == 0:
            up_btn.set_disabled(True)
        else:
            self._mutating_buttons.append(up_btn)

        down_btn = FlatButton(
            actions,
            text="▼",
            command=lambda mid=mod.id: self._on_move(mid, 1),
            padx=7,
            pady=4,
            font=(FONT_FAMILY, 8),
        )
        down_btn.pack(side=tk.LEFT, padx=(0, 8))
        if idx == total - 1:
            down_btn.set_disabled(True)
        else:
            self._mutating_buttons.append(down_btn)

        del_btn = FlatButton(
            actions,
            text="Remove",
            command=lambda mid=mod.id: self._on_remove(mid),
            bg=C_DANGER_BG,
            hover_bg=C_DANGER_HOVER,
            fg=C_DANGER_FG,
            border=C_DANGER_BORDER,
            font=(FONT_FAMILY, 9),
            padx=9,
            pady=4,
        )
        del_btn.pack(side=tk.LEFT)
        self._mutating_buttons.append(del_btn)

        # Center: Title, Type Badge, Health Badge, and Metadata line
        info = tk.Frame(card, bg=C_SURFACE)
        info.pack(side=tk.LEFT, fill=tk.X, expand=True)

        top_row = tk.Frame(info, bg=C_SURFACE)
        top_row.pack(fill=tk.X, anchor="w")

        tk.Label(
            top_row,
            text=mod.name,
            bg=C_SURFACE,
            fg=C_TEXT if mod.enabled else "#b4bec8",
            font=(FONT_FAMILY, 11, "bold"),
            anchor="w",
        ).pack(side=tk.LEFT)

        badge_bg, badge_fg, badge_text = BADGE_STYLES.get(mod.kind, ("#242a30", C_MUTED, mod.kind.upper()))
        tk.Label(
            top_row,
            text=badge_text,
            bg=badge_bg,
            fg=badge_fg,
            font=(FONT_FAMILY, 8, "bold"),
            padx=6,
            pady=1,
        ).pack(side=tk.LEFT, padx=(8, 0))

        if prio_rank is not None:
            tk.Label(
                top_row,
                text=f"LOAD #{prio_rank}",
                bg="#1d272e",
                fg="#8bb4d4",
                font=(MONO_FAMILY, 8, "bold"),
                padx=6,
                pady=1,
            ).pack(side=tk.LEFT, padx=(6, 0))

        if mod.enabled and health != "ok":
            warn_lbl = "MISSING FILES" if health == "missing_files" else "NOT IN PATHS.CFGPACK"
            tk.Label(
                top_row,
                text=warn_lbl,
                bg=C_WARN_BG,
                fg=C_WARN_FG,
                font=(FONT_FAMILY, 8, "bold"),
                padx=6,
                pady=1,
            ).pack(side=tk.LEFT, padx=(6, 0))

        # Subtitle metadata
        parts: list[str] = []
        if mod.addon_folder:
            parts.append(f"data/addons/{mod.addon_folder}")
        if mod.root_files:
            preview = ", ".join(mod.root_files[:3])
            if len(mod.root_files) > 3:
                preview += f" (+{len(mod.root_files) - 3} more)"
            parts.append(preview)
        if mod.authors:
            parts.append(mod.authors)
        if mod.version:
            parts.append(mod.version)

        tk.Label(
            info,
            text="  •  ".join(parts) if parts else mod.id,
            bg=C_SURFACE,
            fg=C_MUTED,
            font=(MONO_FAMILY, 9),
            anchor="w",
        ).pack(anchor="w", pady=(3, 0))

    # ------------------------------------------------------------------
    # User actions
    # ------------------------------------------------------------------

    def _run_action(self, action: Callable[[], str]) -> None:
        try:
            msg = action()
            self.refresh_all(msg, status_kind="ok")
        except GameRunningError as exc:
            self.set_status(str(exc), kind="error")
            messagebox.showwarning("Game Running", str(exc), parent=self.root)
        except FileCollisionError as exc:
            self.set_status(str(exc), kind="error")
            messagebox.showwarning("Mod Conflict", str(exc), parent=self.root)
        except ModManagerError as exc:
            self.set_status(str(exc), kind="error")
            messagebox.showerror("Mod Manager Error", str(exc), parent=self.root)
        except Exception as exc:
            self.set_status(f"Unexpected error: {exc}", kind="error")
            messagebox.showerror("Unexpected Error", str(exc), parent=self.root)

    def _on_toggle(self, mod_id: str) -> None:
        def do() -> str:
            mod = self.manager.toggle_mod(mod_id)
            if mod.enabled:
                return f"Enabled '{mod.name}'."
            return f"Disabled '{mod.name}' (cleanly removed from game folder)."

        self._run_action(do)

    def _on_repair(self, mod_id: str) -> None:
        def do() -> str:
            mod = self.manager.repair_mod(mod_id)
            return f"Repaired & synced '{mod.name}'."

        self._run_action(do)

    def _on_move(self, mod_id: str, delta: int) -> None:
        def do() -> str:
            moved = self.manager.move_mod(mod_id, delta)
            mod = self.manager.get_mod(mod_id)
            if moved:
                return f"Updated load order for '{mod.name}'."
            return "Already at edge of list."

        self._run_action(do)

    def _on_remove(self, mod_id: str) -> None:
        mod = self.manager.get_mod(mod_id)
        confirm = messagebox.askyesno(
            "Remove Mod",
            f"Remove '{mod.name}' from the Mod Manager?\n\n"
            "If enabled, its files will be cleanly removed from the game folder first, "
            "and its staged copy in the Mod Manager will be deleted.",
            parent=self.root,
        )
        if not confirm:
            return

        def do() -> str:
            self.manager.remove_mod(mod_id)
            return f"Removed '{mod.name}'."

        self._run_action(do)

    def _on_adopt_all(self) -> None:
        items = list(self._detected_unmanaged)
        if not items:
            return

        def do() -> str:
            adopted_names = []
            for item in items:
                rec = self.manager.adopt_detected_mod(item)
                adopted_names.append(rec.name)
            return f"Now tracking {len(adopted_names)} installed mod(s): {', '.join(adopted_names)}."

        self._run_action(do)

    def _on_add_archive(self) -> None:
        path = filedialog.askopenfilename(
            parent=self.root,
            title="Select Mod Archive (.zip, .gt3ext, .gt2extension)",
            filetypes=[
                ("Graviteam Mod Archives", "*.zip *.gt3ext *.gt2extension"),
                ("All Files", "*.*"),
            ],
        )
        if not path:
            return

        def do() -> str:
            rec = self.manager.import_mod(path, enable_after=False)
            return f"Imported '{rec.name}' ({rec.kind.upper()}) — click OFF to enable."

        self._run_action(do)

    def _on_add_folder(self) -> None:
        path = filedialog.askdirectory(
            parent=self.root,
            title="Select Mod Folder",
        )
        if not path:
            return

        def do() -> str:
            rec = self.manager.import_mod(path, enable_after=False)
            return f"Imported '{rec.name}' ({rec.kind.upper()}) — click OFF to enable."

        self._run_action(do)

    def _on_launch_game(self) -> None:
        exe = self.manager.game_dir / "starter_x64.exe"
        if not exe.is_file():
            self.set_status("starter_x64.exe not found in game folder.", kind="error")
            messagebox.showerror("Cannot Launch", f"Missing executable: {exe}", parent=self.root)
            return
        try:
            subprocess.Popen([str(exe)], cwd=str(self.manager.game_dir))
            self.set_status("Launched Graviteam Tactics: Mius-Front.", kind="ok")
            self.root.after(1000, self._update_game_running_state)
        except Exception as exc:
            self.set_status(f"Failed to launch game: {exc}", kind="error")
            messagebox.showerror("Launch Failed", str(exc), parent=self.root)

    def _open_in_explorer(self, folder: Path) -> None:
        folder.mkdir(parents=True, exist_ok=True)
        try:
            if sys.platform == "win32":
                os.startfile(str(folder))  # type: ignore[attr-defined]
            else:
                subprocess.Popen(["xdg-open", str(folder)])
        except Exception as exc:
            self.set_status(f"Could not open folder: {exc}", kind="error")

    def run(self) -> None:
        self.root.mainloop()
