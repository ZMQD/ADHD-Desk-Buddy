#!/usr/bin/env python3
"""Desk Buddy desktop companion for Linux (Python standard library only).

Creates and organises dated tasks locally, offers a dense month calendar, and
syncs up to 24 tasks to an ESP32 Desk Buddy on the same Wi-Fi network.
"""
from __future__ import annotations

import json
import os
import queue
import sqlite3
import threading
import tkinter as tk
from tkinter import ttk, messagebox
from datetime import date, datetime, timedelta
from pathlib import Path
from urllib.request import Request, urlopen
from urllib.error import URLError, HTTPError
from urllib.parse import quote
import unicodedata

APP_NAME = "Desk Buddy"
MAX_DEVICE_TASKS = 32
BASE_DIR = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local" / "share")) / "deskbuddy"
DB_PATH = BASE_DIR / "deskbuddy.sqlite3"
SETTINGS_PATH = BASE_DIR / "settings.json"

THEMES = {
    "dark": {
        "bg": "#101722", "sidebar": "#131e2d", "surface": "#192638",
        "card": "#1e2c40", "card2": "#24344b", "border": "#30445d",
        "text": "#edf2fa", "muted": "#9eacc0", "accent": "#b5a4ff",
        "accent2": "#7868d9", "accent_soft": "#302d4d", "mint": "#78d9c0",
        "gold": "#f0c36c", "red": "#f08c97", "white": "#ffffff",
        "field": "#121d2b", "selected": "#2b3550", "shadow": "#0a1018",
    },
    "light": {
        "bg": "#f2f4f8", "sidebar": "#ffffff", "surface": "#ffffff",
        "card": "#ffffff", "card2": "#f4f6fa", "border": "#dfe4ed",
        "text": "#202a3b", "muted": "#748198", "accent": "#7665c6",
        "accent2": "#6654b6", "accent_soft": "#eeebff", "mint": "#329b83",
        "gold": "#bd842c", "red": "#cc5967", "white": "#ffffff",
        "field": "#f7f8fb", "selected": "#eeeaff", "shadow": "#dfe4ed",
    },
}


def ensure_data_dir() -> None:
    BASE_DIR.mkdir(parents=True, exist_ok=True)


def open_database() -> sqlite3.Connection:
    ensure_data_dir()
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    conn.execute("""CREATE TABLE IF NOT EXISTS tasks (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        title TEXT NOT NULL,
        due_date TEXT NOT NULL,
        priority TEXT NOT NULL DEFAULT 'Normal',
        completed INTEGER NOT NULL DEFAULT 0,
        created_at TEXT NOT NULL
    )""")
    conn.commit()
    return conn


class TaskStore:
    def __init__(self) -> None:
        self.conn = open_database()

    def all(self) -> list[sqlite3.Row]:
        return list(self.conn.execute(
            "SELECT * FROM tasks ORDER BY completed ASC, due_date ASC, "
            "CASE priority WHEN 'High' THEN 0 WHEN 'Normal' THEN 1 ELSE 2 END, id DESC"
        ))

    def filtered(self, filter_name: str, search: str = "") -> list[sqlite3.Row]:
        today = date.today().isoformat()
        clauses: list[str] = []
        args: list[object] = []
        if filter_name == "Today":
            clauses.append("due_date = ? AND completed = 0")
            args.append(today)
        elif filter_name == "Upcoming":
            clauses.append("due_date > ? AND completed = 0")
            args.append(today)
        elif filter_name == "Overdue":
            clauses.append("due_date < ? AND completed = 0")
            args.append(today)
        elif filter_name == "Completed":
            clauses.append("completed = 1")
        if search.strip():
            clauses.append("title LIKE ?")
            args.append(f"%{search.strip()}%")
        sql = "SELECT * FROM tasks"
        if clauses:
            sql += " WHERE " + " AND ".join(clauses)
        sql += " ORDER BY completed ASC, due_date ASC, " \
               "CASE priority WHEN 'High' THEN 0 WHEN 'Normal' THEN 1 ELSE 2 END, id DESC"
        return list(self.conn.execute(sql, args))

    def for_day(self, day: date) -> list[sqlite3.Row]:
        return list(self.conn.execute(
            "SELECT * FROM tasks WHERE due_date = ? ORDER BY completed ASC, "
            "CASE priority WHEN 'High' THEN 0 WHEN 'Normal' THEN 1 ELSE 2 END, id DESC",
            (day.isoformat(),)))

    def for_month(self, year: int, month: int) -> list[sqlite3.Row]:
        prefix = f"{year:04d}-{month:02d}-%"
        return list(self.conn.execute(
            "SELECT * FROM tasks WHERE due_date LIKE ? ORDER BY due_date ASC, completed ASC, id DESC",
            (prefix,)))

    def add(self, title: str, due_date: date, priority: str) -> None:
        self.conn.execute(
            "INSERT INTO tasks(title, due_date, priority, completed, created_at) VALUES(?,?,?,?,?)",
            (title, due_date.isoformat(), priority, 0, datetime.now().isoformat(timespec="seconds")))
        self.conn.commit()

    def update(self, task_id: int, title: str, due_date: date, priority: str, completed: bool) -> None:
        self.conn.execute(
            "UPDATE tasks SET title=?, due_date=?, priority=?, completed=? WHERE id=?",
            (title, due_date.isoformat(), priority, int(completed), task_id))
        self.conn.commit()

    def set_completed(self, task_id: int, completed: bool) -> None:
        self.conn.execute("UPDATE tasks SET completed=? WHERE id=?", (int(completed), task_id))
        self.conn.commit()

    def delete(self, task_id: int) -> None:
        self.conn.execute("DELETE FROM tasks WHERE id=?", (task_id,))
        self.conn.commit()

    def close(self) -> None:
        self.conn.close()


def priority_number(value: str) -> int:
    return {"Low": 0, "Normal": 1, "High": 2}.get(value, 1)


def day_number(iso_date: str) -> int:
    return (date.fromisoformat(iso_date) - date(1970, 1, 1)).days


def buddy_ascii_title(value: str) -> str:
    value = unicodedata.normalize("NFKD", value).encode("ascii", "ignore").decode("ascii")
    value = " ".join(value.replace("|", " ").replace("\n", " ").replace("\r", " ").split())
    value = value[:39].strip()
    return value or "Untitled task"


class DeskBuddyApp:
    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.store = TaskStore()
        self.settings = self.load_settings()
        self.theme_name = self.settings.get("theme", "dark")
        self.palette = THEMES.get(self.theme_name, THEMES["dark"])
        self.current_view = "Overview"
        self.selected_date = date.today()
        self.month_cursor = date.today().replace(day=1)
        self.task_filter = tk.StringVar(value="All tasks")
        self.search_var = tk.StringVar()
        self.ip_var = tk.StringVar(value=self.settings.get("buddy_ip", ""))
        self.connection_var = tk.StringVar(value="Not connected")
        self.device_info: dict = {}
        self.worker_queue: queue.Queue = queue.Queue()
        self.view_frame: tk.Frame | None = None
        self.configure_ttk_styles()

        self.root.title("Desk Buddy  ·  Desktop Companion")
        screen_w = self.root.winfo_screenwidth()
        screen_h = self.root.winfo_screenheight()
        window_w = min(1420, max(1080, screen_w - 60))
        window_h = min(900, max(680, screen_h - 80))
        self.root.geometry(f"{window_w}x{window_h}")
        self.root.minsize(1080, 680)
        self.root.configure(bg=self.palette["bg"])
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.build_shell()
        self.show_view("Overview")
        self.root.after(120, self.poll_workers)
        self.root.after(700, self.check_buddy_connection, False)

    def load_settings(self) -> dict:
        ensure_data_dir()
        try:
            return json.loads(SETTINGS_PATH.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return {}

    def save_settings(self) -> None:
        ensure_data_dir()
        self.settings.update({"theme": self.theme_name, "buddy_ip": self.ip_var.get().strip()})
        SETTINGS_PATH.write_text(json.dumps(self.settings, indent=2), encoding="utf-8")

    def c(self, key: str) -> str:
        return self.palette[key]

    def styled_button(self, parent, text, command, kind="secondary", width=None):
        bg = self.c("accent") if kind == "primary" else self.c("card2")
        fg = self.c("white") if kind == "primary" else self.c("text")
        if kind == "danger":
            bg, fg = self.c("accent_soft"), self.c("red")
        btn = tk.Button(parent, text=text, command=command, bg=bg, fg=fg,
                        activebackground=self.c("accent2"), activeforeground=self.c("white"),
                        relief="flat", bd=0, padx=14, pady=8, cursor="hand2",
                        font=("Inter", 10, "bold"), width=width)
        return btn

    def configure_ttk_styles(self) -> None:
        style = ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass
        style.configure("TCombobox", fieldbackground=self.c("field"), background=self.c("card2"),
                        foreground=self.c("text"), arrowcolor=self.c("text"),
                        bordercolor=self.c("border"), lightcolor=self.c("border"),
                        darkcolor=self.c("border"), padding=7)
        style.map("TCombobox", fieldbackground=[("readonly", self.c("field"))],
                  foreground=[("readonly", self.c("text"))],
                  selectbackground=[("readonly", self.c("field"))],
                  selectforeground=[("readonly", self.c("text"))])
        style.configure("Vertical.TScrollbar", background=self.c("card2"), troughcolor=self.c("surface"),
                        bordercolor=self.c("surface"), arrowcolor=self.c("muted"))

    def build_shell(self) -> None:
        self.shell = tk.Frame(self.root, bg=self.c("bg"))
        self.shell.pack(fill="both", expand=True)
        self.sidebar = tk.Frame(self.shell, bg=self.c("sidebar"), width=218)
        self.sidebar.pack(side="left", fill="y")
        self.sidebar.pack_propagate(False)
        self.work_area = tk.Frame(self.shell, bg=self.c("bg"))
        self.work_area.pack(side="left", fill="both", expand=True)
        self.build_sidebar()
        self.build_topbar()
        self.content = tk.Frame(self.work_area, bg=self.c("bg"))
        self.content.pack(fill="both", expand=True, padx=24, pady=(12, 12))
        self.statusbar = tk.Frame(self.work_area, bg=self.c("surface"), height=30)
        self.statusbar.pack(fill="x", side="bottom")
        self.status_label = tk.Label(self.statusbar, text="Local workspace · Tasks are saved on this PC",
                                     bg=self.c("surface"), fg=self.c("muted"),
                                     font=("Inter", 9), anchor="w", padx=18)
        self.status_label.pack(fill="both", expand=True)

    def build_sidebar(self) -> None:
        for child in self.sidebar.winfo_children():
            child.destroy()
        logo = tk.Frame(self.sidebar, bg=self.c("sidebar"))
        logo.pack(fill="x", padx=20, pady=(26, 30))
        tk.Label(logo, text="◈  DESK BUDDY", bg=self.c("sidebar"), fg=self.c("accent"),
                 font=("Inter", 15, "bold")).pack(anchor="w")
        tk.Label(logo, text="Your calm productivity space", bg=self.c("sidebar"), fg=self.c("muted"),
                 font=("Inter", 9)).pack(anchor="w", pady=(6, 0))

        tk.Label(self.sidebar, text="WORKSPACE", bg=self.c("sidebar"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(anchor="w", padx=22, pady=(0, 10))
        for name, glyph in (("Overview", "⌂"), ("Tasks", "☷"), ("Calendar", "▦")):
            active = name == self.current_view
            btn = tk.Button(self.sidebar, text=f"  {glyph}    {name}", anchor="w",
                            command=lambda n=name: self.show_view(n),
                            bg=self.c("selected") if active else self.c("sidebar"),
                            fg=self.c("accent") if active else self.c("text"),
                            activebackground=self.c("selected"), activeforeground=self.c("accent"),
                            relief="flat", bd=0, padx=14, pady=12, cursor="hand2",
                            font=("Inter", 10, "bold" if active else "normal"))
            btn.pack(fill="x", padx=12, pady=2)

        bottom = tk.Frame(self.sidebar, bg=self.c("sidebar"))
        bottom.pack(side="bottom", fill="x", padx=14, pady=18)
        tk.Frame(bottom, bg=self.c("border"), height=1).pack(fill="x", pady=(0, 14))
        tk.Label(bottom, text="APPEARANCE", bg=self.c("sidebar"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(anchor="w", padx=8, pady=(0, 7))
        theme_text = "☀  Switch to light" if self.theme_name == "dark" else "☾  Switch to dark"
        self.styled_button(bottom, theme_text, self.toggle_theme).pack(fill="x")
        tk.Label(bottom, text="DESK BUDDY  ·  LOCAL APP", bg=self.c("sidebar"), fg=self.c("muted"),
                 font=("Inter", 8)).pack(anchor="w", padx=8, pady=(18, 0))

    def build_topbar(self) -> None:
        self.topbar = tk.Frame(self.work_area, bg=self.c("surface"), height=76)
        self.topbar.pack(fill="x")
        self.topbar.pack_propagate(False)
        left = tk.Frame(self.topbar, bg=self.c("surface"))
        left.pack(side="left", padx=26, pady=12)
        self.view_title = tk.Label(left, text="Overview", bg=self.c("surface"), fg=self.c("text"),
                                   font=("Inter", 18, "bold"))
        self.view_title.pack(anchor="w")
        self.view_subtitle = tk.Label(left, text=date.today().strftime("%A, %d %B %Y"),
                                      bg=self.c("surface"), fg=self.c("muted"), font=("Inter", 9))
        self.view_subtitle.pack(anchor="w", pady=(2, 0))

        right = tk.Frame(self.topbar, bg=self.c("surface"))
        right.pack(side="right", padx=18, pady=16)
        tk.Label(right, text="BUDDY IP", bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(side="left", padx=(0, 7))
        self.ip_entry = tk.Entry(right, textvariable=self.ip_var, width=16,
                                 bg=self.c("field"), fg=self.c("text"), insertbackground=self.c("text"),
                                 relief="flat", bd=0, font=("Inter", 10))
        self.ip_entry.pack(side="left", ipady=8, padx=(0, 8))
        tk.Label(right, textvariable=self.connection_var, bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 8)).pack(side="left", padx=(0, 9))
        self.styled_button(right, "Connect", lambda: self.check_buddy_connection(True)).pack(side="left", padx=(0, 7))
        self.styled_button(right, "↑  Sync to Buddy", self.sync_to_buddy, "primary").pack(side="left")

    def recreate_theme(self) -> None:
        for widget in self.root.winfo_children():
            widget.destroy()
        self.root.configure(bg=self.c("bg"))
        self.build_shell()
        self.show_view(self.current_view)

    def toggle_theme(self) -> None:
        self.theme_name = "light" if self.theme_name == "dark" else "dark"
        self.palette = THEMES[self.theme_name]
        self.save_settings()
        self.configure_ttk_styles()
        self.recreate_theme()

    def show_view(self, view: str) -> None:
        self.current_view = view
        if self.view_frame:
            self.view_frame.destroy()
        self.view_title.configure(text=view)
        self.view_subtitle.configure(text={
            "Overview": "A clear view of what needs your attention.",
            "Tasks": "Every task has a date, so it always belongs somewhere on your calendar.",
            "Calendar": "A spacious month view with task previews and a full agenda for each day.",
        }.get(view, ""))
        self.build_sidebar()
        self.view_frame = tk.Frame(self.content, bg=self.c("bg"))
        self.view_frame.pack(fill="both", expand=True)
        if view == "Overview":
            self.render_overview()
        elif view == "Tasks":
            self.render_tasks()
        else:
            self.render_calendar()

    def set_status(self, text: str, color: str | None = None) -> None:
        if hasattr(self, "status_label") and self.status_label.winfo_exists():
            self.status_label.configure(text=text, fg=color or self.c("muted"))

    def add_worker(self, fn, on_success, on_error) -> None:
        def worker():
            try:
                result = fn()
                self.worker_queue.put((on_success, result, None))
            except Exception as exc:  # network errors and malformed replies
                self.worker_queue.put((on_error, None, str(exc)))
        threading.Thread(target=worker, daemon=True).start()

    def poll_workers(self) -> None:
        try:
            while True:
                callback, result, error = self.worker_queue.get_nowait()
                callback(result if error is None else error)
        except queue.Empty:
            pass
        if self.root.winfo_exists():
            self.root.after(120, self.poll_workers)

    def buddy_base_url(self) -> str:
        ip = self.ip_var.get().strip()
        if not ip:
            raise ValueError("Enter the ESP32 IP address shown in its serial monitor.")
        if "://" in ip:
            return ip.rstrip("/")
        return f"http://{ip}:80"

    def check_buddy_connection(self, show_dialog: bool = True) -> None:
        try:
            base = self.buddy_base_url()
        except ValueError as exc:
            if show_dialog:
                messagebox.showwarning("Buddy address required", str(exc))
            return
        self.connection_var.set("Connecting…")
        self.set_status("Checking Desk Buddy on your local Wi-Fi…", self.c("gold"))

        def request_status():
            req = Request(base + "/api/status", headers={"Accept": "application/json"})
            with urlopen(req, timeout=3.5) as response:
                return json.loads(response.read().decode("utf-8"))

        def success(info):
            self.device_info = info
            self.connection_var.set(f"Connected · {info.get('ip', self.ip_var.get())}")
            self.save_settings()
            self.set_status(f"Desk Buddy connected · {info.get('tasks', 0)}/{info.get('max_tasks', MAX_DEVICE_TASKS)} tasks on device", self.c("mint"))

        def error(message):
            self.connection_var.set("Offline")
            self.set_status("Buddy not reachable · check the IP and make sure PC and ESP32 share the same Wi-Fi", self.c("red"))
            if show_dialog:
                messagebox.showerror("Couldn't reach Desk Buddy", f"{message}\n\nCheck that the ESP32 is connected to Wi-Fi and that its API is running.")

        self.add_worker(request_status, success, error)

    def sync_to_buddy(self) -> None:
        tasks = self.store.all()
        if len(tasks) > MAX_DEVICE_TASKS:
            messagebox.showwarning(
                "Device task limit",
                f"The current Buddy firmware stores up to {MAX_DEVICE_TASKS} tasks at once.\n\n"
                f"You have {len(tasks)} tasks in the desktop app. They are all safe locally, "
                f"but reduce the list to {MAX_DEVICE_TASKS} before syncing, or increase MAX_SYNC_TASKS in firmware.")
            return
        try:
            base = self.buddy_base_url()
        except ValueError as exc:
            messagebox.showwarning("Buddy address required", str(exc))
            return

        lines = ["DBTASKS1"]
        for task in tasks:
            safe_title = buddy_ascii_title(task["title"])
            encoded_title = quote(safe_title, safe="")
            row = "|".join((str(task["id"]), str(int(task["completed"])),
                            str(priority_number(task["priority"])), str(day_number(task["due_date"])), encoded_title))
            lines.append(row)
        payload = ("\n".join(lines) + "\n").encode("ascii")
        if len(payload) > 6144:
            messagebox.showerror("Sync payload too large", "Shorten some task titles before syncing.")
            return

        self.set_status("Sending dated tasks to Desk Buddy…", self.c("gold"))

        def send_tasks():
            req = Request(base + "/api/tasks", data=payload, method="POST",
                          headers={"Content-Type": "text/plain; charset=utf-8", "Accept": "application/json"})
            with urlopen(req, timeout=6) as response:
                return json.loads(response.read().decode("utf-8"))

        def success(result):
            received = result.get("received", len(tasks))
            self.connection_var.set(f"Synced · {received} tasks")
            self.set_status(f"Successfully sent {received} dated task(s) to Desk Buddy.", self.c("mint"))
            if self.current_view == "Overview":
                self.show_view("Overview")

        def error(message):
            self.connection_var.set("Sync failed")
            self.set_status("Task sync failed · check Wi-Fi and the ESP32 IP", self.c("red"))
            messagebox.showerror("Sync failed", str(message))

        self.add_worker(send_tasks, success, error)

    def section_heading(self, parent, title: str, subtitle: str | None = None) -> tk.Frame:
        frame = tk.Frame(parent, bg=self.c("bg"))
        tk.Label(frame, text=title, bg=self.c("bg"), fg=self.c("text"),
                 font=("Inter", 15, "bold")).pack(anchor="w")
        if subtitle:
            tk.Label(frame, text=subtitle, bg=self.c("bg"), fg=self.c("muted"),
                     font=("Inter", 9)).pack(anchor="w", pady=(3, 0))
        return frame

    def metric_card(self, parent, label: str, value: str, note: str, accent: str) -> tk.Frame:
        card = tk.Frame(parent, bg=self.c("card"), highlightbackground=self.c("border"), highlightthickness=1)
        tk.Label(card, text=label.upper(), bg=self.c("card"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(anchor="w", padx=16, pady=(14, 4))
        tk.Label(card, text=value, bg=self.c("card"), fg=accent,
                 font=("Inter", 23, "bold")).pack(anchor="w", padx=16)
        tk.Label(card, text=note, bg=self.c("card"), fg=self.c("muted"),
                 font=("Inter", 9)).pack(anchor="w", padx=16, pady=(3, 13))
        return card

    def render_overview(self) -> None:
        tasks = self.store.all()
        today = date.today()
        today_tasks = [t for t in tasks if t["due_date"] == today.isoformat()]
        open_today = sum(not t["completed"] for t in today_tasks)
        overdue = sum(not t["completed"] and t["due_date"] < today.isoformat() for t in tasks)
        completed = sum(bool(t["completed"]) for t in tasks)

        cards = tk.Frame(self.view_frame, bg=self.c("bg"))
        cards.pack(fill="x", pady=(8, 18))
        for i, card in enumerate((
            self.metric_card(cards, "Due today", str(open_today), f"{len(today_tasks)} scheduled today", self.c("accent")),
            self.metric_card(cards, "Overdue", str(overdue), "Needs a new date or completion", self.c("red")),
            self.metric_card(cards, "Completed", str(completed), "Tasks finished in your workspace", self.c("mint")),
        )):
            card.grid(row=0, column=i, sticky="nsew", padx=(0 if i == 0 else 12, 0))
            cards.grid_columnconfigure(i, weight=1)

        body = tk.Frame(self.view_frame, bg=self.c("bg"))
        body.pack(fill="both", expand=True)
        left = tk.Frame(body, bg=self.c("surface"), highlightbackground=self.c("border"), highlightthickness=1)
        left.pack(side="left", fill="both", expand=True, padx=(0, 12))
        right = tk.Frame(body, bg=self.c("surface"), width=330, highlightbackground=self.c("border"), highlightthickness=1)
        right.pack(side="left", fill="y")
        right.pack_propagate(False)

        head = tk.Frame(left, bg=self.c("surface"))
        head.pack(fill="x", padx=18, pady=(18, 12))
        tk.Label(head, text="Today's plan", bg=self.c("surface"), fg=self.c("text"),
                 font=("Inter", 13, "bold")).pack(side="left")
        self.styled_button(head, "+ Add task", lambda: self.open_task_dialog(None, today), "primary").pack(side="right")
        todays = [t for t in today_tasks]
        if not todays:
            tk.Label(left, text="Nothing scheduled for today. Add a task and give it a date to see it here.",
                     bg=self.c("surface"), fg=self.c("muted"), font=("Inter", 10),
                     wraplength=650, justify="left").pack(anchor="w", padx=20, pady=26)
        else:
            for task in todays[:8]:
                self.compact_task_row(left, task, padx=18)

        rhead = tk.Frame(right, bg=self.c("surface"))
        rhead.pack(fill="x", padx=18, pady=(18, 8))
        tk.Label(rhead, text="Upcoming", bg=self.c("surface"), fg=self.c("text"),
                 font=("Inter", 13, "bold")).pack(anchor="w")
        upcoming = [t for t in tasks if not t["completed"] and t["due_date"] >= today.isoformat()][:7]
        if not upcoming:
            tk.Label(right, text="You're all clear.", bg=self.c("surface"), fg=self.c("muted"),
                     font=("Inter", 10)).pack(anchor="w", padx=18, pady=18)
        else:
            for task in upcoming:
                due = date.fromisoformat(task["due_date"]).strftime("%d %b")
                tk.Label(right, text=due, bg=self.c("surface"), fg=self.c("accent"),
                         font=("Inter", 8, "bold")).pack(anchor="w", padx=18, pady=(8, 0))
                tk.Label(right, text=task["title"], bg=self.c("surface"), fg=self.c("text"),
                         font=("Inter", 9), anchor="w", wraplength=270, justify="left").pack(anchor="w", padx=18, pady=(2, 3))

    def compact_task_row(self, parent, task, padx=0) -> None:
        row = tk.Frame(parent, bg=self.c("surface"))
        row.pack(fill="x", padx=padx, pady=5)
        color = self.priority_color(task["priority"])
        tk.Label(row, text="●", bg=self.c("surface"), fg=color, font=("Inter", 10)).pack(side="left", padx=(0, 8))
        var = tk.BooleanVar(value=bool(task["completed"]))
        cb = tk.Checkbutton(row, variable=var, command=lambda: self.toggle_task(task["id"], var.get()),
                            bg=self.c("surface"), activebackground=self.c("surface"),
                            selectcolor=self.c("card2"), fg=self.c("text"), relief="flat")
        cb.pack(side="left")
        title = tk.Label(row, text=task["title"], bg=self.c("surface"),
                         fg=self.c("muted") if task["completed"] else self.c("text"),
                         font=("Inter", 10, "overstrike" if task["completed"] else "normal"), anchor="w")
        title.pack(side="left", fill="x", expand=True, padx=6)
        tk.Label(row, text=task["due_date"], bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 8)).pack(side="right")

    def priority_color(self, priority: str) -> str:
        return {"High": self.c("red"), "Normal": self.c("gold"), "Low": self.c("muted")}.get(priority, self.c("muted"))

    def render_tasks(self) -> None:
        toolbar = tk.Frame(self.view_frame, bg=self.c("bg"))
        toolbar.pack(fill="x", pady=(0, 14))
        search = tk.Entry(toolbar, textvariable=self.search_var, bg=self.c("field"), fg=self.c("muted"),
                          insertbackground=self.c("text"), relief="flat", bd=0, font=("Inter", 10), width=36)
        search.pack(side="left", ipady=10, padx=(0, 10))
        if not self.search_var.get():
            self.search_var.set("Search tasks...")
        search.bind("<FocusIn>", lambda _e: self.clear_search_placeholder(search))
        search.bind("<FocusOut>", lambda _e: self.restore_search_placeholder(search))
        search.bind("<KeyRelease>", lambda _e: self.refresh_task_list())
        filter_box = ttk.Combobox(toolbar, textvariable=self.task_filter,
                                  values=("All tasks", "Today", "Upcoming", "Overdue", "Completed"),
                                  state="readonly", width=15)
        filter_box.pack(side="left", ipady=5, padx=(0, 10))
        filter_box.bind("<<ComboboxSelected>>", lambda _e: self.refresh_task_list())
        self.styled_button(toolbar, "+  New task", lambda: self.open_task_dialog(None, self.selected_date), "primary").pack(side="right")

        panel = tk.Frame(self.view_frame, bg=self.c("surface"), highlightbackground=self.c("border"), highlightthickness=1)
        panel.pack(fill="both", expand=True)
        head = tk.Frame(panel, bg=self.c("surface"))
        head.pack(fill="x", padx=20, pady=(15, 9))
        tk.Label(head, text="TASK", bg=self.c("surface"), fg=self.c("muted"), font=("Inter", 8, "bold")).pack(side="left")
        tk.Label(head, text="DUE DATE", bg=self.c("surface"), fg=self.c("muted"), font=("Inter", 8, "bold")).pack(side="right", padx=(0, 220))
        self.task_canvas = tk.Canvas(panel, bg=self.c("surface"), highlightthickness=0, bd=0)
        self.task_scroll = ttk.Scrollbar(panel, orient="vertical", command=self.task_canvas.yview)
        self.task_canvas.configure(yscrollcommand=self.task_scroll.set)
        self.task_scroll.pack(side="right", fill="y")
        self.task_canvas.pack(side="left", fill="both", expand=True)
        self.task_list_frame = tk.Frame(self.task_canvas, bg=self.c("surface"))
        self.task_window = self.task_canvas.create_window((0, 0), window=self.task_list_frame, anchor="nw")
        self.task_list_frame.bind("<Configure>", lambda _e: self.task_canvas.configure(scrollregion=self.task_canvas.bbox("all")))
        self.task_canvas.bind("<Configure>", lambda e: self.task_canvas.itemconfigure(self.task_window, width=e.width))
        self.refresh_task_list()

    def clear_search_placeholder(self, entry) -> None:
        if self.search_var.get() == "Search tasks...":
            self.search_var.set("")
            entry.configure(fg=self.c("text"))

    def restore_search_placeholder(self, entry) -> None:
        if not self.search_var.get().strip():
            self.search_var.set("Search tasks...")
            entry.configure(fg=self.c("muted"))

    def refresh_task_list(self) -> None:
        if not hasattr(self, "task_list_frame") or not self.task_list_frame.winfo_exists():
            return
        for child in self.task_list_frame.winfo_children():
            child.destroy()
        name = self.task_filter.get()
        search_text = "" if self.search_var.get() == "Search tasks..." else self.search_var.get()
        tasks = self.store.filtered(name, search_text)
        if not tasks:
            tk.Label(self.task_list_frame, text="No matching tasks. Add one and assign it a calendar date.",
                     bg=self.c("surface"), fg=self.c("muted"), font=("Inter", 10)).pack(anchor="w", padx=22, pady=30)
            return
        for task in tasks:
            self.task_card(self.task_list_frame, task)

    def task_card(self, parent, task) -> None:
        row = tk.Frame(parent, bg=self.c("card"), highlightbackground=self.c("border"), highlightthickness=1)
        row.pack(fill="x", padx=14, pady=5)
        row.grid_columnconfigure(2, weight=1)
        done = tk.BooleanVar(value=bool(task["completed"]))
        cb = tk.Checkbutton(row, variable=done, command=lambda: self.toggle_task(task["id"], done.get()),
                            bg=self.c("card"), activebackground=self.c("card"), selectcolor=self.c("card2"),
                            fg=self.c("mint"), relief="flat", padx=12)
        cb.grid(row=0, column=0, rowspan=2, sticky="ns")
        tk.Label(row, text="●", bg=self.c("card"), fg=self.priority_color(task["priority"]),
                 font=("Inter", 11)).grid(row=0, column=1, rowspan=2, padx=(0, 9))
        title = tk.Label(row, text=task["title"], bg=self.c("card"), fg=self.c("muted") if task["completed"] else self.c("text"),
                         font=("Inter", 11, "overstrike" if task["completed"] else "bold"), anchor="w")
        title.grid(row=0, column=2, sticky="ew", pady=(13, 1))
        subtitle = f"{task['priority']} priority  ·  Added {task['created_at'][:10]}"
        tk.Label(row, text=subtitle, bg=self.c("card"), fg=self.c("muted"),
                 font=("Inter", 8), anchor="w").grid(row=1, column=2, sticky="ew", pady=(0, 12))
        due = date.fromisoformat(task["due_date"])
        due_text = due.strftime("%a, %d %b %Y")
        due_color = self.c("red") if not task["completed"] and due < date.today() else self.c("accent")
        tk.Label(row, text=due_text, bg=self.c("card2"), fg=due_color,
                 font=("Inter", 9, "bold"), padx=12, pady=8).grid(row=0, column=3, rowspan=2, padx=8)
        self.styled_button(row, "Edit", lambda t=task: self.open_task_dialog(t), width=6).grid(row=0, column=4, rowspan=2, padx=5)
        self.styled_button(row, "×", lambda tid=task["id"]: self.delete_task(tid), "danger", width=3).grid(row=0, column=5, rowspan=2, padx=(2, 12))

    def toggle_task(self, task_id: int, completed: bool) -> None:
        self.store.set_completed(task_id, completed)
        self.show_view(self.current_view)

    def delete_task(self, task_id: int) -> None:
        if messagebox.askyesno("Delete task", "Delete this task from your desktop workspace?"):
            self.store.delete(task_id)
            self.show_view(self.current_view)

    def open_task_dialog(self, task=None, default_date: date | None = None) -> None:
        editing = task is not None
        dialog = tk.Toplevel(self.root)
        dialog.title("Edit task" if editing else "New task")
        dialog.configure(bg=self.c("surface"))
        dialog.transient(self.root)
        dialog.grab_set()
        dialog.resizable(False, False)
        dialog.geometry("480x370")
        padx = 24
        tk.Label(dialog, text="Task details", bg=self.c("surface"), fg=self.c("text"),
                 font=("Inter", 16, "bold")).pack(anchor="w", padx=padx, pady=(22, 3))
        tk.Label(dialog, text="Every task is linked to a calendar date.", bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 9)).pack(anchor="w", padx=padx, pady=(0, 18))

        tk.Label(dialog, text="TASK NAME", bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(anchor="w", padx=padx)
        title_var = tk.StringVar(value=task["title"] if editing else "")
        title_entry = tk.Entry(dialog, textvariable=title_var, bg=self.c("field"), fg=self.c("text"),
                               insertbackground=self.c("text"), relief="flat", font=("Inter", 11))
        title_entry.pack(fill="x", padx=padx, ipady=10, pady=(5, 14))

        fields = tk.Frame(dialog, bg=self.c("surface"))
        fields.pack(fill="x", padx=padx)
        left = tk.Frame(fields, bg=self.c("surface")); left.pack(side="left", fill="x", expand=True, padx=(0, 10))
        right = tk.Frame(fields, bg=self.c("surface")); right.pack(side="left", fill="x", expand=True)
        tk.Label(left, text="CALENDAR DATE  (YYYY-MM-DD)", bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(anchor="w")
        date_var = tk.StringVar(value=task["due_date"] if editing else (default_date or date.today()).isoformat())
        date_entry = tk.Entry(left, textvariable=date_var, bg=self.c("field"), fg=self.c("text"),
                              insertbackground=self.c("text"), relief="flat", font=("Inter", 10))
        date_entry.pack(fill="x", ipady=9, pady=(5, 0))
        tk.Label(right, text="PRIORITY", bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 8, "bold")).pack(anchor="w")
        priority_var = tk.StringVar(value=task["priority"] if editing else "Normal")
        priority_box = ttk.Combobox(right, textvariable=priority_var,
                                    values=("Low", "Normal", "High"), state="readonly")
        priority_box.pack(fill="x", ipady=5, pady=(5, 0))

        completed_var = tk.BooleanVar(value=bool(task["completed"]) if editing else False)
        tk.Checkbutton(dialog, text="Mark as completed", variable=completed_var,
                       bg=self.c("surface"), fg=self.c("text"), activebackground=self.c("surface"),
                       selectcolor=self.c("card2"), font=("Inter", 9)).pack(anchor="w", padx=padx, pady=16)

        buttons = tk.Frame(dialog, bg=self.c("surface")); buttons.pack(fill="x", padx=padx, pady=(2, 22))
        def save():
            title = " ".join(title_var.get().strip().split())
            if not title:
                messagebox.showwarning("Task name required", "Enter a task name.", parent=dialog)
                return
            if len(title) > 120:
                messagebox.showwarning("Task name too long", "Keep task names to 120 characters or fewer.", parent=dialog)
                return
            try:
                due = date.fromisoformat(date_var.get().strip())
                if due.year < 2000 or due.year > 2099:
                    raise ValueError
            except ValueError:
                messagebox.showwarning("Invalid date", "Enter a valid date in YYYY-MM-DD format (year 2000–2099).", parent=dialog)
                return
            if editing:
                self.store.update(task["id"], title, due, priority_var.get(), completed_var.get())
            else:
                self.store.add(title, due, priority_var.get())
                if completed_var.get():
                    latest = self.store.conn.execute("SELECT last_insert_rowid()").fetchone()[0]
                    self.store.set_completed(latest, True)
            dialog.destroy()
            self.selected_date = due
            self.month_cursor = due.replace(day=1)
            self.show_view(self.current_view)
        self.styled_button(buttons, "Cancel", dialog.destroy).pack(side="right", padx=(8, 0))
        self.styled_button(buttons, "Save task", save, "primary").pack(side="right")
        title_entry.focus_set()

    def render_calendar(self) -> None:
        toolbar = tk.Frame(self.view_frame, bg=self.c("bg"))
        toolbar.pack(fill="x", pady=(0, 12))
        month_title = self.month_cursor.strftime("%B %Y")
        tk.Label(toolbar, text=month_title, bg=self.c("bg"), fg=self.c("text"),
                 font=("Inter", 19, "bold")).pack(side="left")
        self.styled_button(toolbar, "‹", lambda: self.shift_month(-1), width=3).pack(side="left", padx=(18, 4))
        self.styled_button(toolbar, "›", lambda: self.shift_month(1), width=3).pack(side="left", padx=4)
        self.styled_button(toolbar, "Today", self.go_today).pack(side="left", padx=8)
        self.styled_button(toolbar, "+  Add task", lambda: self.open_task_dialog(None, self.selected_date), "primary").pack(side="right")

        body = tk.Frame(self.view_frame, bg=self.c("bg"))
        body.pack(fill="both", expand=True)
        calendar_panel = tk.Frame(body, bg=self.c("surface"), highlightbackground=self.c("border"), highlightthickness=1)
        agenda_panel = tk.Frame(body, bg=self.c("surface"), width=350, highlightbackground=self.c("border"), highlightthickness=1)
        agenda_panel.pack(side="right", fill="y")
        agenda_panel.pack_propagate(False)
        calendar_panel.pack(side="left", fill="both", expand=True, padx=(0, 14))

        grid = tk.Frame(calendar_panel, bg=self.c("surface"))
        grid.pack(fill="both", expand=True, padx=12, pady=12)
        for col, day_name in enumerate(("MON", "TUE", "WED", "THU", "FRI", "SAT", "SUN")):
            tk.Label(grid, text=day_name, bg=self.c("surface"), fg=self.c("muted"),
                     font=("Inter", 8, "bold")).grid(row=0, column=col, sticky="nsew", padx=3, pady=(0, 8))
            grid.grid_columnconfigure(col, weight=1, uniform="weekday")
        for row in range(1, 7):
            grid.grid_rowconfigure(row, weight=1, uniform="week")

        month_tasks = self.store.for_month(self.month_cursor.year, self.month_cursor.month)
        by_day: dict[str, list[sqlite3.Row]] = {}
        for task in month_tasks:
            by_day.setdefault(task["due_date"], []).append(task)
        first = self.month_cursor
        monday_offset = first.weekday()
        start_day = first - timedelta(days=monday_offset)
        today = date.today()
        for cell in range(42):
            day = start_day + timedelta(days=cell)
            row, col = divmod(cell, 7)
            in_month = day.month == self.month_cursor.month
            is_selected = day == self.selected_date
            is_today = day == today
            bg = self.c("selected") if is_selected else self.c("card") if in_month else self.c("surface")
            border = self.c("accent") if is_selected else self.c("mint") if is_today else self.c("border")
            card = tk.Frame(grid, bg=bg, highlightbackground=border, highlightthickness=1, cursor="hand2")
            card.grid(row=row + 1, column=col, sticky="nsew", padx=3, pady=3)
            card.bind("<Button-1>", lambda _e, d=day: self.select_date(d))
            label_color = self.c("text") if in_month else self.c("muted")
            day_label = tk.Label(card, text=str(day.day), bg=bg, fg=self.c("accent") if is_selected else label_color,
                                 font=("Inter", 9, "bold"), anchor="w")
            day_label.pack(anchor="w", padx=7, pady=(5, 3))
            day_label.bind("<Button-1>", lambda _e, d=day: self.select_date(d))
            items = by_day.get(day.isoformat(), [])
            for task in items[:3]:
                dot = "✓" if task["completed"] else "•"
                snippet = (task["title"][:19] + "…") if len(task["title"]) > 20 else task["title"]
                fg = self.c("muted") if task["completed"] else self.priority_color(task["priority"])
                line = tk.Label(card, text=f"{dot} {snippet}", bg=bg, fg=fg,
                                font=("Inter", 7), anchor="w")
                line.pack(fill="x", padx=5, pady=1)
                line.bind("<Button-1>", lambda _e, d=day: self.select_date(d))
            if len(items) > 3:
                more = tk.Label(card, text=f"+{len(items)-3} more tasks", bg=bg, fg=self.c("accent"),
                                font=("Inter", 7, "bold"), anchor="w")
                more.pack(fill="x", padx=5, pady=(1, 2))
                more.bind("<Button-1>", lambda _e, d=day: self.select_date(d))
            elif not items and in_month:
                spacer = tk.Label(card, text="", bg=bg)
                spacer.pack(fill="x", expand=True)

        self.render_agenda(agenda_panel)

    def render_agenda(self, parent) -> None:
        tasks = self.store.for_day(self.selected_date)
        tk.Label(parent, text=self.selected_date.strftime("%A"), bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 9, "bold")).pack(anchor="w", padx=18, pady=(18, 0))
        tk.Label(parent, text=self.selected_date.strftime("%d %B %Y"), bg=self.c("surface"), fg=self.c("text"),
                 font=("Inter", 16, "bold")).pack(anchor="w", padx=18, pady=(3, 2))
        tk.Label(parent, text=f"{len(tasks)} task(s) scheduled", bg=self.c("surface"), fg=self.c("muted"),
                 font=("Inter", 9)).pack(anchor="w", padx=18, pady=(0, 13))
        self.styled_button(parent, "+  Add to this day", lambda: self.open_task_dialog(None, self.selected_date), "primary").pack(fill="x", padx=16, pady=(0, 12))
        agenda_canvas = tk.Canvas(parent, bg=self.c("surface"), highlightthickness=0, bd=0)
        agenda_scroll = ttk.Scrollbar(parent, orient="vertical", command=agenda_canvas.yview)
        agenda_canvas.configure(yscrollcommand=agenda_scroll.set)
        agenda_scroll.pack(side="right", fill="y", padx=(0, 5), pady=(0, 8))
        agenda_canvas.pack(side="left", fill="both", expand=True, padx=(14, 0), pady=(0, 8))
        list_frame = tk.Frame(agenda_canvas, bg=self.c("surface"))
        agenda_window = agenda_canvas.create_window((0, 0), window=list_frame, anchor="nw")
        list_frame.bind("<Configure>", lambda _e: agenda_canvas.configure(scrollregion=agenda_canvas.bbox("all")))
        agenda_canvas.bind("<Configure>", lambda e: agenda_canvas.itemconfigure(agenda_window, width=e.width))
        if not tasks:
            tk.Label(list_frame, text="No tasks for this date yet.\nAdd one to place it on the calendar.",
                     bg=self.c("surface"), fg=self.c("muted"), font=("Inter", 9),
                     justify="left", wraplength=270).pack(anchor="w", pady=12)
        for task in tasks:
            row = tk.Frame(list_frame, bg=self.c("card"), highlightbackground=self.c("border"), highlightthickness=1)
            row.pack(fill="x", pady=4)
            tk.Label(row, text="●", bg=self.c("card"), fg=self.priority_color(task["priority"]),
                     font=("Inter", 10)).pack(side="left", padx=(9, 5), pady=10)
            title = tk.Label(row, text=task["title"], bg=self.c("card"), fg=self.c("muted") if task["completed"] else self.c("text"),
                             font=("Inter", 9, "overstrike" if task["completed"] else "normal"),
                             wraplength=190, justify="left", anchor="w")
            title.pack(side="left", fill="x", expand=True, padx=3, pady=9)
            edit = tk.Button(row, text="✎", command=lambda t=task: self.open_task_dialog(t),
                             bg=self.c("card2"), fg=self.c("muted"), relief="flat", bd=0, cursor="hand2")
            edit.pack(side="right", padx=7, pady=7)
            for widget in (row, title):
                widget.bind("<Double-Button-1>", lambda _e, t=task: self.open_task_dialog(t))

    def select_date(self, day: date) -> None:
        self.selected_date = day
        self.month_cursor = day.replace(day=1)
        self.show_view("Calendar")

    def shift_month(self, direction: int) -> None:
        index = self.month_cursor.year * 12 + self.month_cursor.month - 1 + direction
        year, month0 = divmod(index, 12)
        self.month_cursor = date(year, month0 + 1, 1)
        self.selected_date = self.month_cursor
        self.show_view("Calendar")

    def go_today(self) -> None:
        self.selected_date = date.today()
        self.month_cursor = self.selected_date.replace(day=1)
        self.show_view("Calendar")

    def close(self) -> None:
        self.save_settings()
        self.store.close()
        self.root.destroy()


def main() -> None:
    root = tk.Tk()
    try:
        ttk_style = ttk.Style(root)
        ttk_style.theme_use("clam")
    except tk.TclError:
        pass
    app = DeskBuddyApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
