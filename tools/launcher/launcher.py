"""Level Die launcher: every option in settings.json, then start the game.

Settings are written to build/port/bin/leveldie.ini the way the game's F10 screen writes them (comments and order stay).
Cheats that only change game data go to build/port/bin/cheats.pnach. Standard library only, so it runs with the Python
that builds the game.
"""
import hashlib
import json
import os
import queue
import re
import shutil
import zipfile
import socket
import subprocess
import sys
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, font as tkfont, messagebox, simpledialog, ttk

HERE = Path(__file__).resolve().parent
EXE_NAME = "Level Die.exe"
# A finished build has this file in <game folder>/launcher; the source tree has it in tools/launcher and the game in
# build/port/bin. LEVELDIE_BIN or GODHAND_LAUNCHER_BIN (tests): another game folder, so a test never writes real settings.
PACKAGED = (HERE.parent / EXE_NAME).exists()
ROOT = HERE.parent if PACKAGED else HERE.parents[1]
_other = os.environ.get("GODHAND_LAUNCHER_BIN")
BIN = Path(_other) if _other else ROOT if PACKAGED else ROOT / "build" / "port" / "bin"
EXE = BIN / EXE_NAME
INI = BIN / "leveldie.ini"
PNACH = BIN / "cheats.pnach"
SCHEMA = next((f for f in (BIN / "settings.json", HERE / "settings.json") if f.exists()), HERE / "settings.json")
ART = HERE if (HERE / "level_die.ico").exists() else ROOT / "build" / "menu_art"
BOOT_FILE = "SLUS_215.03"
BOOT_SHA256 = "1742f95bef65bdb2aa57b7a77df4ac7619a092e9646e1ea325bc32ec8a64f3cd"  # the one version this program is made from
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
PNACH_HEADER = "gametitle=SLUS-21503"
MODS = BIN / "mods"
SETUP = BIN / "setup" / "setup_game.py"  # the public download: makes game.dll from the player's own disc
GAME_CODE = BIN / "game.dll"
PROFILES = BIN / "profiles"        # launch profiles other than Standard: settings.json and memcards each
STANDARD = "Standard"
PROFILE_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9 -]{0,30}$")


def active_profile():
    """The profile Play starts ([Launcher] Profile in leveldie.ini; the game does not read that section)."""
    name = get_setting(read_lines(), "Launcher", "Profile", STANDARD) if INI.exists() else STANDARD
    return name if name == STANDARD or (PROFILES / name).is_dir() else STANDARD


def profile_home(name=None):
    """Where a profile keeps its saves and backups: beside the game for Standard, its own folder for the others."""
    name = name or active_profile()
    return BIN if name == STANDARD else PROFILES / name


def saves_dir():
    return profile_home() / "memcards"      # the game's memory cards (its saves are folders in mc0)


def backups_dir():
    return profile_home() / "save_backups"  # one folder per backup, named by its time
KEEP_AUTO_BACKUPS = 10
LOGS = BIN / "logs"                 # play_last.log (the last session), play_<time>.log (the ones before)
CONTROLS = BIN / "controls.ini"     # the game's controls, in PCSX2's syntax (the game's F1 screen edits it too)
# Built-in mods: features of this port shown on the Mods page next to installed ones. Each turns settings items on
# (the same switches the other pages have), so the two pages always agree.
BUILT_IN_MODS = [
    {"id": "builtin-coop", "name": "Two players (local co-op)", "author": "Level Die", "version": "built in",
     "description": "A second Gene for controller 2, in every room. Friendly fire and online play are on the Gameplay page.",
     "items": {"coop": "1"}},
    {"id": "builtin-boss-rush", "name": "Boss Rush unlocked", "author": "Level Die", "version": "built in",
     "description": "Boss Rush on the title menu without finishing the game first.", "items": {"boss_rush_unlock": "1"}},
]

# The score of the 2018 six-core laptop (i7-8750H) this was tuned on, which holds 60 FPS at 2x in heavy fights.
REFERENCE_SCORE = 8.0
SIXTY_FPS_FACTOR = 0.85
THREE_X_FACTOR = 1.5
# The settings "Use recommended" changes. The look of the game (widescreen, HD pack, costume, cheats) stays your choice.
RECOMMENDED = {"renderer": "pcsx2", "vu_thread": "1", "catch_up": "12", "vsync": "1", "tear_fix": "1", "physics_60": "1",
               "effects_60": "1", "progressive_60": "1", "idle_skip": "1", "vsync_lock": "1", "blending": "1", "music_fix": "1"}

BG = "#0F0C0C"
SIDEBAR = "#151010"
PANEL = "#1E1717"
PANEL_HOVER = "#2C1F1D"
LINE = "#42302D"
TEXT = "#F0E2D0"
DIM = "#A4968A"
FAINT = "#6B5F58"
ACCENT = "#D62014"
ACCENT_HOT = "#F03A22"
EMBER = "#5C0E0A"
TRACK_OFF = "#423634"
ON_ACCENT = "#FFFFFF"
WARM = "#FF8430"


def read_lines():
    return INI.read_text(encoding="utf-8").splitlines()


def get_setting(lines, section, key, default=""):
    current = ""
    for line in lines:
        if line.startswith("["):
            current = line.strip()
        elif current == f"[{section}]" and line.startswith(key + "="):
            return line[len(key) + 1:].strip()
    return default


def has_setting(lines, section, key):
    return get_setting(lines, section, key, None) is not None


def set_setting(lines, section, key, value):
    current = ""
    header_at = None
    for index, line in enumerate(lines):
        if line.startswith("["):
            current = line.strip()
            if current == f"[{section}]":
                header_at = index
        elif current == f"[{section}]" and line.startswith(key + "="):
            lines[index] = f"{key}={value}"
            return
    if header_at is None:
        lines += [f"[{section}]", f"{key}={value}"]
    else:
        lines.insert(header_at + 1, f"{key}={value}")


def write_lines(lines):
    temporary = INI.with_suffix(".ini.tmp")
    temporary.write_text("\r\n".join(lines) + "\r\n", encoding="utf-8", newline="")
    os.replace(temporary, INI)


class Settings:
    """The values of every item in settings.json, read from and written to the settings files. No user interface."""

    def __init__(self, schema):
        self.pages = schema["pages"]
        self.items = {item["id"]: item for page in self.pages for item in page["items"]}
        self.values = {}
        self.extra_patches = []
        self.load()

    def load(self):
        lines = read_lines()
        enabled = []
        if PNACH.exists():
            enabled = [line.strip() for line in PNACH.read_text(encoding="utf-8").splitlines() if line.strip()]
        known = set()
        for item in self.items.values():
            if item["type"] == "pnach":
                known.update(item["patches"])
                self.values[item["id"]] = "1" if all(p in enabled for p in item["patches"]) else "0"
            else:
                self.values[item["id"]] = get_setting(lines, item.get("section", "Runtime"), item["key"], item["default"])
        # Lines this launcher doesn't know, such as hand-written cheats, are kept.
        self.extra_patches = [line for line in enabled if line not in known and not line.startswith("gametitle=")]
        self.saved = dict(self.values)

    def options(self, item_id):
        """The item's options, plus the current value if it isn't one of them, so saving never changes it silently."""
        item = self.items[item_id]
        options = list(item["options"])
        current = self.values[item_id]
        if not any(option["value"] == current for option in options):
            options.append({"label": f"Custom ({current})", "value": current})
        return options

    def enabled(self, item_id):
        need = self.items[item_id].get("requires")
        if not need:
            return True
        value = self.values[need["item"]]
        allowed = value != need["not"] if "not" in need else value == need["value"]
        return allowed and self.enabled(need["item"])

    def dirty(self):
        return self.values != self.saved

    def save(self):
        lines = read_lines()
        patches = []
        for item_id, item in self.items.items():
            value = self.values[item_id]
            if item["type"] == "pnach":
                if value == "1":
                    patches += item["patches"]
                continue
            section = item.get("section", "Runtime")
            # A key the file doesn't have stays out while it has the value the game uses anyway.
            if has_setting(lines, section, item["key"]) or value != item["default"]:
                set_setting(lines, section, item["key"], value)
            for option in item.get("options", []):
                if option["value"] == value:
                    for key, extra in option.get("set", {}).items():
                        if has_setting(lines, section, key) or extra:
                            set_setting(lines, section, key, extra)
        patches += self.extra_patches
        PNACH.write_text(PNACH_HEADER + "\n" + "\n".join(patches) + "\n", encoding="utf-8")
        set_setting(lines, "Runtime", "PS2X_PNACH", "cheats.pnach" if patches else "none")
        write_lines(lines)
        self.saved = dict(self.values)


def mod_id(name):
    """A folder name for a mod: letters, digits and dashes."""
    return re.sub(r"[^A-Za-z0-9]+", "-", name).strip("-").lower() or "mod"


class Mods:
    """Installed mods (a folder each in the game's mods folder, with a mod.json) and the built-in ones, in load order,
    each on or off. Saved in leveldie.ini [Mods]: Order, one key per mod, and for the game GODHAND_MODS_PNACH (the
    enabled patch files) and GODHAND_MODS_TEXTURES (the enabled texture folders, the first the highest)."""

    def __init__(self, settings):
        self.settings = settings
        self.load()

    def load(self):
        lines = read_lines()
        found = {}
        if MODS.is_dir():
            for folder in sorted(MODS.iterdir()):
                manifest = folder / "mod.json"
                if not (folder.is_dir() and manifest.is_file()):
                    continue
                try:
                    info = json.loads(manifest.read_text(encoding="utf-8"))
                except (OSError, ValueError):
                    continue
                if isinstance(info, dict) and info.get("type") in ("patch", "textures", "script"):
                    info.update(id=folder.name, folder=folder)
                    found[folder.name] = info
        order = [i for i in get_setting(lines, "Mods", "Order").split(",") if i in found]
        self.list = [found[i] for i in order] + [found[i] for i in found if i not in order]
        self.enabled = {i: get_setting(lines, "Mods", i, "0") == "1" for i in found}
        self.saved = self.state()

    def state(self):
        return [m["id"] for m in self.list], dict(self.enabled)

    def dirty(self):
        return self.state() != self.saved

    def built_in_on(self, mod):
        return all(self.settings.values.get(k) == v for k, v in mod["items"].items())

    def set_built_in(self, mod, on):
        for item_id, value in mod["items"].items():
            self.settings.values[item_id] = value if on else self.settings.items[item_id]["default"]

    def move(self, mod_id_, step):
        index = next(i for i, m in enumerate(self.list) if m["id"] == mod_id_)
        other = index + step
        if 0 <= other < len(self.list):
            self.list[index], self.list[other] = self.list[other], self.list[index]

    def files(self):
        """The enabled mods' patch files, texture folders and Lua scripts ("id|file"), in load order."""
        patches, textures, scripts = [], [], []
        lines = read_lines()
        for mod in self.list:
            if not self.enabled.get(mod["id"]):
                continue
            if mod["type"] == "patch":
                patches += [str(mod["folder"] / name) for name in mod.get("patches", [])]
            elif mod["type"] == "script":
                scripts += [f'{mod["id"]}|{mod["folder"] / name}' for name in mod.get("scripts", [])]
            elif mod.get("path"):
                textures.append(mod["path"])
            else:
                textures.append(str(mod["folder"] / mod.get("textures", "textures")))
            # Options (mod.json "options"): extra patch files, each switched on in the game's Mods tab (<id>.option<N>).
            patches += [str(mod["folder"] / option["patch"]) for n, option in enumerate(mod.get("options", []), 1)
                        if isinstance(option, dict) and option.get("patch") and get_setting(lines, "Mods", f"{mod['id']}.option{n}", "0") == "1"]
        return patches, textures, scripts

    def save(self):
        lines = read_lines()
        set_setting(lines, "Mods", "Order", ",".join(m["id"] for m in self.list))
        for mod in self.list:
            set_setting(lines, "Mods", mod["id"], "1" if self.enabled.get(mod["id"]) else "0")
        patches, textures, scripts = self.files()
        set_setting(lines, "Mods", "GODHAND_MODS_PNACH", ";".join(patches))
        set_setting(lines, "Mods", "GODHAND_MODS_TEXTURES", ";".join(textures))
        set_setting(lines, "Mods", "GODHAND_MODS_LUA", ";".join(scripts))
        write_lines(lines)
        self.saved = self.state()

    def free_id(self, name):
        base = mod_id(name)
        candidate, n = base, 2
        while (MODS / candidate).exists():
            candidate, n = f"{base}-{n}", n + 1
        return candidate

    def add_patch(self, path):
        """A .pnach file becomes a mod: copied into a folder of its own."""
        path = Path(path)
        folder = MODS / self.free_id(path.stem)
        folder.mkdir(parents=True)
        shutil.copyfile(path, folder / path.name)
        first = next((line.strip().lstrip("/ ").strip() for line in path.read_text(encoding="utf-8", errors="replace").splitlines()
                      if line.strip().startswith("//")), "")
        info = {"name": path.stem, "version": "", "author": "", "description": first or "PCSX2 patch codes.", "type": "patch",
                "patches": [path.name]}
        (folder / "mod.json").write_text(json.dumps(info, indent=1), encoding="utf-8")
        return folder.name

    def add_textures(self, path):
        """A texture pack folder becomes a mod. It stays where it is (packs are gigabytes); the mod points at it."""
        path = Path(path)
        folder = MODS / self.free_id(path.name)
        folder.mkdir(parents=True)
        info = {"name": path.name, "version": "", "author": "", "description": f"Replacement textures from {path}.",
                "type": "textures", "path": str(path)}
        (folder / "mod.json").write_text(json.dumps(info, indent=1), encoding="utf-8")
        return folder.name

    def add_bundle(self, path):
        """A .zip with a mod.json (at its top or in one folder) is unpacked into a folder of its own. Names that would
        land outside that folder are refused, so a bundle cannot write anywhere else."""
        with zipfile.ZipFile(path) as bundle:
            names = bundle.namelist()
            manifest = next((n for n in names if n.count("/") <= 1 and n.endswith("mod.json")), None)
            if not manifest:
                raise ValueError("The bundle has no mod.json.")
            info = json.loads(bundle.read(manifest).decode("utf-8"))
            if not isinstance(info, dict) or info.get("type") not in ("patch", "textures", "script"):
                raise ValueError('mod.json needs "type": "patch", "textures" or "script".')
            prefix = manifest[: -len("mod.json")]
            folder = MODS / self.free_id(str(info.get("name") or Path(path).stem))
            root = folder.resolve()
            folder.mkdir(parents=True)
            for name in names:
                if not name.startswith(prefix) or name.endswith("/"):
                    continue
                target = (folder / name[len(prefix):]).resolve()
                if root not in target.parents:
                    shutil.rmtree(folder, ignore_errors=True)
                    raise ValueError(f"The bundle has a file outside its folder: {name}")
                target.parent.mkdir(parents=True, exist_ok=True)
                with bundle.open(name) as source, open(target, "wb") as out:
                    shutil.copyfileobj(source, out)
        return folder.name

    def remove(self, mod_id_):
        """Deletes the mod's own folder (a texture pack it points at stays where it is)."""
        folder = (MODS / mod_id_).resolve()
        if folder.parent == MODS.resolve() and folder.is_dir():
            shutil.rmtree(folder)
        self.list = [m for m in self.list if m["id"] != mod_id_]
        self.enabled.pop(mod_id_, None)


class Saves:
    """The game's saves (the memcards folder) and their backups: a copy of the whole folder each, in save_backups. A
    restore or an import first backs up the saves there are, so nothing is ever lost by one."""

    @staticmethod
    def list_saves():
        """What is on the cards, newest first: (name, last changed). The game's saves are a card image (Mcd001.ps2, as
        the owner's game has them) or folders on the cards mc0 and mc1."""
        if not saves_dir().is_dir():
            return []
        # A card image (Mcd001.ps2) left from another setup is listed so it is not a surprise; the game does not read it.
        found = [(f"{entry.name} (card image, not used)", entry.stat().st_mtime) for entry in saves_dir().iterdir()
                 if entry.is_file() and entry.suffix.lower() == ".ps2"]
        for card in ("mc0", "mc1"):
            if (saves_dir() / card).is_dir():
                found += [(f"{card}/{entry.name}", entry.stat().st_mtime) for entry in (saves_dir() / card).iterdir() if entry.is_dir()]
        return sorted(found, key=lambda item: -item[1])

    @staticmethod
    def backups():
        """Backups, newest first: (folder, label)."""
        if not backups_dir().is_dir():
            return []
        return [(folder, folder.name) for folder in sorted(backups_dir().iterdir(), reverse=True) if (folder / "memcards").is_dir()]

    @staticmethod
    def back_up(reason):
        """Copies the saves into a new backup folder; returns it, or None when there are no saves yet."""
        if not saves_dir().is_dir():
            return None
        stamp = time.strftime("%Y-%m-%d %H-%M-%S")
        folder = backups_dir() / f"{stamp} {reason}"
        n = 2
        while folder.exists():  # the number before the reason: prune finds a backup by the reason at the end
            folder, n = backups_dir() / f"{stamp}-{n} {reason}", n + 1
        shutil.copytree(saves_dir(), folder / "memcards")
        return folder

    @staticmethod
    def prune(reason, keep):
        """Keeps the newest `keep` backups made for that reason (the automatic ones), deletes older ones."""
        mine = [folder for folder, label in Saves.backups() if label.endswith(" " + reason)]
        for folder in mine[keep:]:
            shutil.rmtree(folder, ignore_errors=True)

    @staticmethod
    def replace_with(source):
        """The saves become a copy of `source` (a memcards folder), after a backup of the ones there are."""
        Saves.back_up("before restore")
        staging = BIN / "memcards.new"
        if staging.exists():
            shutil.rmtree(staging)
        shutil.copytree(source, staging)
        if saves_dir().exists():
            shutil.rmtree(saves_dir())
        os.replace(staging, saves_dir())

    @staticmethod
    def export(path):
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as bundle:
            for file in saves_dir().rglob("*"):
                if file.is_file():
                    bundle.write(file, Path("memcards") / file.relative_to(saves_dir()))

    @staticmethod
    def import_zip(path):
        """Saves from a .zip made by export (a memcards folder at its top). A file that would land outside is refused."""
        staging = BIN / "memcards.import"
        if staging.exists():
            shutil.rmtree(staging)
        staging.mkdir(parents=True)
        root = staging.resolve()
        try:
            with zipfile.ZipFile(path) as bundle:
                names = [n for n in bundle.namelist() if not n.endswith("/")]
                if not any(n.startswith("memcards/") for n in names):
                    raise ValueError("This .zip has no memcards folder (make one with Export).")
                for name in names:
                    if not name.startswith("memcards/"):
                        continue
                    target = (staging / name).resolve()
                    if root not in target.parents:
                        raise ValueError(f"The .zip has a file outside its folder: {name}")
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with bundle.open(name) as source, open(target, "wb") as out:
                        shutil.copyfileobj(source, out)
            Saves.replace_with(staging / "memcards")
        finally:
            shutil.rmtree(staging, ignore_errors=True)


# The PS2 buttons in controls.ini, in the order the game writes them, with what the page calls them.
PAD_KEYS = [("Up", "D-pad up"), ("Right", "D-pad right"), ("Down", "D-pad down"), ("Left", "D-pad left"), ("Triangle", "Triangle"),
            ("Circle", "Circle"), ("Cross", "Cross"), ("Square", "Square"), ("Select", "Select"), ("Start", "Start"), ("L1", "L1"),
            ("L2", "L2"), ("R1", "R1"), ("R2", "R2"), ("L3", "L3 (left stick click)"), ("R3", "R3 (right stick click)"),
            ("LUp", "Left stick up"), ("LRight", "Left stick right"), ("LDown", "Left stick down"), ("LLeft", "Left stick left"),
            ("RUp", "Right stick up"), ("RRight", "Right stick right"), ("RDown", "Right stick down"), ("RLeft", "Right stick left")]
# Tk's key names -> the names the game reads (ps2_host_input.cpp, keyCode). Letters, digits and F2-F12 are made below.
TK_KEYS = {"Escape": "Escape", "Tab": "Tab", "BackSpace": "Backspace", "Return": "Return", "KP_Enter": "Keypad+Enter", "Insert": "Insert",
           "Delete": "Delete", "Pause": "Pause", "Home": "Home", "End": "End", "Left": "Left", "Up": "Up", "Right": "Right", "Down": "Down",
           "Prior": "PageUp", "Next": "PageDown", "Caps_Lock": "CapsLock", "space": "Space", "comma": "Comma", "minus": "Minus",
           "period": "Period", "slash": "Slash", "semicolon": "Semicolon", "equal": "Equal", "bracketleft": "BracketLeft",
           "backslash": "Backslash", "bracketright": "BracketRight", "apostrophe": "Apostrophe", "grave": "QuoteLeft",
           "Shift_L": "Shift", "Shift_R": "Shift", "Control_L": "Control", "Control_R": "Control", "Alt_L": "Alt", "Alt_R": "Alt",
           "Num_Lock": "NumLock", "Scroll_Lock": "ScrollLock", "Print": "Print", "App": "Menu"}
# XInput's buttons -> SDL's names, which the game reads ("SDL-<n>/<name>").
XINPUT_BUTTONS = [(0x0001, "DPadUp"), (0x0002, "DPadDown"), (0x0004, "DPadLeft"), (0x0008, "DPadRight"), (0x0010, "Start"),
                  (0x0020, "Back"), (0x0040, "LeftStick"), (0x0080, "RightStick"), (0x0100, "LeftShoulder"), (0x0200, "RightShoulder"),
                  (0x1000, "FaceSouth"), (0x2000, "FaceEast"), (0x4000, "FaceWest"), (0x8000, "FaceNorth")]
PAD_NAMES = {"FaceSouth": "A / Cross", "FaceEast": "B / Circle", "FaceWest": "X / Square", "FaceNorth": "Y / Triangle", "Back": "Back",
             "Start": "Start", "LeftStick": "Left stick click", "RightStick": "Right stick click", "LeftShoulder": "LB / L1",
             "RightShoulder": "RB / R1", "DPadUp": "D-pad up", "DPadDown": "D-pad down", "DPadLeft": "D-pad left", "DPadRight": "D-pad right",
             "+LeftTrigger": "LT / L2", "+RightTrigger": "RT / R2", "-LeftY": "Left stick up", "+LeftY": "Left stick down",
             "-LeftX": "Left stick left", "+LeftX": "Left stick right", "-RightY": "Right stick up", "+RightY": "Right stick down",
             "-RightX": "Right stick left", "+RightX": "Right stick right"}


def tk_key_name(keysym):
    """The game's name for a Tk key, or None when the game has none (F1 opens its Controls screen)."""
    if len(keysym) == 1 and keysym.isalpha():
        return keysym.upper()
    if len(keysym) == 1 and keysym.isdigit():
        return keysym
    if keysym.startswith("KP_") and keysym[3:].isdigit():
        return "Keypad+" + keysym[3:]
    if keysym.startswith("F") and keysym[1:].isdigit() and 2 <= int(keysym[1:]) <= 12:
        return keysym
    return TK_KEYS.get(keysym)


_xinput = False


def xinput():
    """XInputGetState from Windows, or None. Xbox-style controllers (and others with an XInput driver) only."""
    global _xinput
    if _xinput is False:
        _xinput = None
        try:
            import ctypes
            for name in ("xinput1_4", "xinput1_3", "xinput9_1_0"):
                try:
                    _xinput = getattr(ctypes.windll, name).XInputGetState
                    break
                except OSError:
                    continue
        except (ImportError, AttributeError):
            pass
    return _xinput


def read_pad(slot):
    """(buttons, left trigger, right trigger, lx, ly, rx, ry) of an XInput controller, or None when none is there."""
    get = xinput()
    if not get:
        return None
    import ctypes

    class Gamepad(ctypes.Structure):
        _fields_ = [("buttons", ctypes.c_ushort), ("lt", ctypes.c_ubyte), ("rt", ctypes.c_ubyte), ("lx", ctypes.c_short),
                    ("ly", ctypes.c_short), ("rx", ctypes.c_short), ("ry", ctypes.c_short)]

    class State(ctypes.Structure):
        _fields_ = [("packet", ctypes.c_uint), ("pad", Gamepad)]

    state = State()
    if get(slot, ctypes.byref(state)) != 0:
        return None
    p = state.pad
    return p.buttons, p.lt, p.rt, p.lx, p.ly, p.rx, p.ry


def pad_element(reading):
    """The SDL name of what is held on a controller reading (a button, a trigger, a stick pushed past half), or None.
    XInput's stick y is up-positive and SDL's down-positive, so up is "-LeftY"."""
    buttons, lt, rt, lx, ly, rx, ry = reading
    for bit, name in XINPUT_BUTTONS:
        if buttons & bit:
            return name
    if lt > 128:
        return "+LeftTrigger"
    if rt > 128:
        return "+RightTrigger"
    for value, minus, plus in ((lx, "-LeftX", "+LeftX"), (-ly, "-LeftY", "+LeftY"), (rx, "-RightX", "+RightX"), (-ry, "-RightY", "+RightY")):
        if value < -16000:
            return minus
        if value > 16000:
            return plus
    return None


class Controls:
    """controls.ini: per player (Pad1, Pad2) each button's bindings in order. Only the first keyboard and the first
    controller binding of a button are shown and changed; any others (a mouse button, "a & b") are kept as they are."""

    def __init__(self):
        self.load()

    def load(self):
        self.lines = CONTROLS.read_text(encoding="utf-8").splitlines() if CONTROLS.exists() else []
        self.bindings = {}
        section = None
        for line in self.lines:
            text = line.strip()
            if text.startswith("[") and text.endswith("]"):
                section = text[1:-1]
            elif section in ("Pad1", "Pad2") and "=" in text and not text.startswith("#"):
                key, value = (part.strip() for part in text.split("=", 1))
                if key in dict(PAD_KEYS):
                    self.bindings.setdefault(section, {}).setdefault(key, [])
                    if value:
                        self.bindings[section][key].append(value)
        self.saved = json.dumps(self.bindings, sort_keys=True)

    def dirty(self):
        return json.dumps(self.bindings, sort_keys=True) != self.saved

    def get(self, pad, key, kind):
        prefix = "Keyboard/" if kind == "key" else "SDL-"
        return next((v for v in self.bindings.get(pad, {}).get(key, []) if v.startswith(prefix) and "&" not in v), "")

    def pad_index(self, pad):
        """The controller number a player's bindings use (SDL-<n>), 0 for Pad1 and 1 for Pad2 when none is set."""
        for values in self.bindings.get(pad, {}).values():
            for value in values:
                if value.startswith("SDL-") and "/" in value and value[4:value.index("/")].isdigit():
                    return int(value[4:value.index("/")])
        return 0 if pad == "Pad1" else 1

    def set(self, pad, key, kind, value):
        """value: "Keyboard/W", "SDL-0/FaceSouth", or "" to clear that kind of binding."""
        values = self.bindings.setdefault(pad, {}).setdefault(key, [])
        old = self.get(pad, key, kind)
        if old:
            if value:
                values[values.index(old)] = value
            else:
                values.remove(old)
        elif value:
            values.insert(0 if kind == "key" else len(values), value)

    def save(self):
        """Writes the bindings back: each player's other lines (Type, Deadzone, the motors) stay where they are, and its
        button lines follow them in the game's order."""
        out, section = [], None

        def flush(pad):
            while out and not out[-1].strip():
                out.pop()
            for key, _ in PAD_KEYS:
                if key in self.bindings.get(pad, {}):
                    values = self.bindings[pad][key]
                    if values:
                        out.extend(f"{key} = {v}" for v in values)
                    else:
                        out.append(f"{key} =")

        for line in self.lines:
            text = line.strip()
            if text.startswith("[") and text.endswith("]"):
                if section in ("Pad1", "Pad2"):
                    flush(section)
                    out.append("")
                section = text[1:-1]
                out.append(line)
                continue
            if section in ("Pad1", "Pad2") and "=" in text and not text.startswith("#") and text.split("=", 1)[0].strip() in dict(PAD_KEYS):
                continue
            out.append(line)
        if section in ("Pad1", "Pad2"):
            flush(section)
        temporary = CONTROLS.with_suffix(".ini.tmp")
        temporary.write_text("\n".join(out) + "\n", encoding="utf-8")
        os.replace(temporary, CONTROLS)
        self.lines = out
        self.saved = json.dumps(self.bindings, sort_keys=True)

    def reset(self):
        """The default layout back: the file is kept as controls.ini.bak and removed; the game writes its default one
        when it starts."""
        if CONTROLS.exists():
            shutil.copyfile(CONTROLS, CONTROLS.with_suffix(".ini.bak"))
            CONTROLS.unlink()
        self.load()


PROBLEM_WORDS = ("error", "warning", "failed", "fatal", "exception", "crash", "missing")


def log_files():
    """The game's logs, newest first: the session logs in logs and the native view's log beside the game."""
    found = [f for f in LOGS.glob("*.log")] if LOGS.is_dir() else []
    found += [f for f in BIN.glob("*.log")]
    return sorted(found, key=lambda f: -f.stat().st_mtime)


def log_tail(path, lines=400, problems_only=False):
    """The last `lines` lines of a log (only those with a problem word, when asked)."""
    text = path.read_text(encoding="utf-8", errors="replace").splitlines()
    if problems_only:
        text = [line for line in text if any(word in line.lower() for word in PROBLEM_WORDS)]
    return text[-lines:]


class Profiles:
    """Launch profiles: Standard (the settings and saves beside the game) and others, each with a copy of the settings
    (settings.json: the pages' values) and its own memory cards, which the game is pointed at with GODHAND_MC_DIR."""

    @staticmethod
    def names():
        others = sorted(p.name for p in PROFILES.iterdir() if p.is_dir()) if PROFILES.is_dir() else []
        return [STANDARD] + [n for n in others if n != STANDARD]

    @staticmethod
    def snapshot_file(name):
        return PROFILES / name / "settings.json"

    @staticmethod
    def keep_settings(name, values):
        path = Profiles.snapshot_file(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(values, indent=1, sort_keys=True), encoding="utf-8")

    @staticmethod
    def stored_settings(name):
        try:
            return json.loads(Profiles.snapshot_file(name).read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return None

    @staticmethod
    def create(name, values):
        """A new profile with these settings and empty saves."""
        if name == STANDARD or not PROFILE_NAME.match(name):
            raise ValueError("A profile name is letters, digits, spaces and dashes (up to 31), and not Standard.")
        folder = PROFILES / name
        if folder.exists():
            raise ValueError(f"There is a profile called {name} already.")
        (folder / "memcards" / "mc0").mkdir(parents=True)
        (folder / "memcards" / "mc1").mkdir(parents=True)
        Profiles.keep_settings(name, values)

    @staticmethod
    def delete(name):
        """Removes a profile; its saves go to Standard's backups first, so they are not lost."""
        folder = PROFILES / name
        if name == STANDARD or not folder.is_dir():
            return
        if (folder / "memcards").is_dir():
            target = BIN / "save_backups" / f"{time.strftime('%Y-%m-%d %H-%M-%S')} profile {name} deleted"
            shutil.copytree(folder / "memcards", target / "memcards")
        shutil.rmtree(folder)

    @staticmethod
    def point_game(lines, name):
        """[Launcher] Profile, and the game's memory card folder for it ([Runtime] GODHAND_MC_DIR, empty for Standard)."""
        set_setting(lines, "Launcher", "Profile", name)
        if name == STANDARD:
            if has_setting(lines, "Runtime", "GODHAND_MC_DIR"):
                set_setting(lines, "Runtime", "GODHAND_MC_DIR", "")
        else:
            set_setting(lines, "Runtime", "GODHAND_MC_DIR", str(PROFILES / name / "memcards"))


def recommended_values(score):
    """Recommended speed settings for a CPU score. Without a score, frame rate and resolution stay as they are."""
    values = dict(RECOMMENDED)
    if score is not None:
        values["fps"] = "60" if score >= REFERENCE_SCORE * SIXTY_FPS_FACTOR else "30"
        values["resolution"] = "3" if score >= REFERENCE_SCORE * THREE_X_FACTOR else "2"
    return values


def cpu_score():
    """Single-thread speed: the game's main thread is what limits it. Higher is faster."""
    best = 0.0
    for _ in range(3):
        start = time.perf_counter()
        total = 0
        for i in range(1_000_000):
            total = (total + i * 3) ^ (i >> 2)
        best = max(best, 1.0 / (time.perf_counter() - start))
    return best


def disc_file(iso, name):
    """One file of an ISO 9660 image's root folder, or None."""
    with open(iso, "rb") as f:
        f.seek(16 * 2048)
        head = f.read(2048)
        if len(head) < 2048 or head[1:6] != b"CD001":
            return None
        where, size = int.from_bytes(head[158:162], "little"), int.from_bytes(head[166:170], "little")
        f.seek(where * 2048)
        folder = f.read(min(size, 1 << 20))
        at = 0
        while at < len(folder):
            length = folder[at]
            if length == 0:
                at = (at // 2048 + 1) * 2048
                continue
            record = folder[at:at + length]
            if record[33:33 + record[32]].split(b";")[0].decode("ascii", "replace").upper() == name:
                f.seek(int.from_bytes(record[2:6], "little") * 2048)
                return f.read(int.from_bytes(record[10:14], "little"))
            at += length
    return None


def disc_problem(iso):
    """What is wrong with the chosen disc image, or None when the game can use it."""
    if not iso:
        return "Choose the disc image (.iso) of your own copy to play."
    path = Path(iso)
    path = path if path.is_absolute() else BIN / path
    if not path.is_file():
        return "The disc image is no longer there. Choose it again."
    try:
        boot = disc_file(path, BOOT_FILE)
    except OSError as error:
        return f"The disc image could not be read: {error}"
    if boot is None:
        return "This is not the right disc. It needs the USA version, serial SLUS-21503."
    if hashlib.sha256(boot).hexdigest() != BOOT_SHA256:
        return "This disc is another version. It needs the USA version, serial SLUS-21503."
    return None


def pc_info():
    script = ("$c=Get-CimInstance Win32_Processor|Select -First 1;"
              "$g=(Get-CimInstance Win32_VideoController).Name;"
              "$m=(Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory;"
              "@{cpu=$c.Name.Trim();cores=$c.NumberOfCores;threads=$c.NumberOfLogicalProcessors;gpus=@($g);ram=$m}|ConvertTo-Json")
    try:
        out = subprocess.run(["powershell", "-NoProfile", "-Command", script], capture_output=True, text=True,
                             timeout=30, creationflags=NO_WINDOW).stdout
        return json.loads(out)
    except (OSError, ValueError, subprocess.SubprocessError):
        return {}


def local_address():
    """This PC's address on its network. Connecting a UDP socket only picks the route: nothing is sent."""
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.connect(("10.255.255.255", 1))
            return probe.getsockname()[0]
    except OSError:
        return ""


def game_running():
    try:
        out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq Level Die.exe", "/NH"], capture_output=True, text=True,
                             timeout=10, creationflags=NO_WINDOW).stdout
        return "level die.exe" in out.lower()
    except (OSError, subprocess.SubprocessError):
        return False


class Toggle(tk.Canvas):
    def __init__(self, parent, app, get, set_value):
        self.app = app
        self.width, self.height = app.px(46), app.px(24)
        super().__init__(parent, width=self.width, height=self.height, bg=PANEL, highlightthickness=0, cursor="hand2")
        self.get, self.set_value = get, set_value
        self.active = True
        self.bind("<Button-1>", self.click)
        self.draw()

    def click(self, _):
        if self.active:
            self.set_value("0" if self.get() == "1" else "1")

    def set_active(self, active):
        self.active = active
        self.config(cursor="hand2" if active else "arrow")
        self.draw()

    def draw(self):
        self.delete("all")
        on = self.get() == "1"
        w, h = self.width, self.height
        fill = (ACCENT if on else TRACK_OFF) if self.active else LINE
        self.create_oval(0, 0, h, h, fill=fill, outline=fill)
        self.create_oval(w - h, 0, w, h, fill=fill, outline=fill)
        self.create_rectangle(h / 2, 0, w - h / 2, h, fill=fill, outline=fill)
        pad = self.app.px(3)
        x = w - h + pad if on else pad
        knob = (ON_ACCENT if on else TEXT) if self.active else FAINT
        self.create_oval(x, pad, x + h - pad * 2, h - pad, fill=knob, outline=knob)


class Segmented(tk.Frame):
    def __init__(self, parent, app, options, get, set_value):
        super().__init__(parent, bg=LINE)
        self.get, self.set_value = get, set_value
        self.active = True
        self.cells = []
        for column, option in enumerate(options):
            cell = tk.Label(self, text=option["label"], font=app.small, padx=app.px(11), pady=app.px(5), cursor="hand2")
            cell.grid(row=0, column=column, padx=(0 if column == 0 else 1, 0), pady=0, sticky="nsew")
            cell.bind("<Button-1>", lambda _, value=option["value"]: self.click(value))
            self.cells.append((cell, option["value"]))
        self.draw()

    def click(self, value):
        if self.active:
            self.set_value(value)

    def set_active(self, active):
        self.active = active
        self.draw()

    def draw(self):
        current = self.get()
        for cell, value in self.cells:
            selected = value == current
            if self.active:
                cell.config(bg=ACCENT if selected else PANEL_HOVER, fg=ON_ACCENT if selected else TEXT, cursor="hand2")
            else:
                cell.config(bg=LINE if selected else PANEL, fg=DIM if selected else FAINT, cursor="arrow")


class Slider(tk.Frame):
    # scale: the setting holds the slider's value over this (100: a slider of 0 to 100% writes 0 to 1).
    def __init__(self, parent, app, low, high, suffix, get, set_value, scale=1):
        super().__init__(parent, bg=PANEL)
        self.app, self.low, self.high, self.suffix, self.scale = app, low, high, suffix, scale
        self.get, self.set_value = get, set_value
        self.active = True
        self.width, self.height = app.px(190), app.px(22)
        self.canvas = tk.Canvas(self, width=self.width, height=self.height, bg=PANEL, highlightthickness=0, cursor="hand2")
        self.canvas.pack(side="left")
        self.label = tk.Label(self, font=app.small, bg=PANEL, fg=TEXT, width=6, anchor="e")
        self.label.pack(side="left")
        self.canvas.bind("<Button-1>", self.drag)
        self.canvas.bind("<B1-Motion>", self.drag)
        self.draw()

    def drag(self, event):
        if not self.active:
            return
        margin = self.height / 2
        share = min(1.0, max(0.0, (event.x - margin) / (self.width - margin * 2)))
        steps = round(self.low + share * (self.high - self.low))
        value = str(steps) if self.scale == 1 else f"{steps / self.scale:g}"
        if value != self.get():
            self.set_value(value)

    def set_active(self, active):
        self.active = active
        self.canvas.config(cursor="hand2" if active else "arrow")
        self.draw()

    def draw(self):
        self.canvas.delete("all")
        value = int(round(float(self.get() or self.low / self.scale) * self.scale))
        margin = self.height / 2
        share = (min(self.high, max(self.low, value)) - self.low) / (self.high - self.low)
        x = margin + share * (self.width - margin * 2)
        y = self.height / 2
        thick = self.app.px(4)
        self.canvas.create_line(margin, y, self.width - margin, y, fill=TRACK_OFF, width=thick, capstyle="round")
        self.canvas.create_line(margin, y, x, y, fill=ACCENT if self.active else LINE, width=thick, capstyle="round")
        radius = self.app.px(8)
        knob = TEXT if self.active else FAINT
        self.canvas.create_oval(x - radius, y - radius, x + radius, y + radius, fill=knob, outline=knob)
        self.label.config(text=f"{value}{self.suffix}", fg=TEXT if self.active else FAINT)


class Launcher(tk.Tk):
    def __init__(self, settings):
        super().__init__()
        self.settings = settings
        self.mods = Mods(settings)
        self.controls = Controls()
        self.control_pad = "Pad1"
        self.capture = None  # (pad, key, kind) while a binding waits for its key or controller button
        self.title("Level Die Launcher")
        self.configure(bg=BG)
        self.dpi = self.winfo_fpixels("1i") / 96.0
        self.score = None
        self.widgets = {}
        self.nav = {}
        self.pages = {}
        self.page = None
        self.make_fonts()
        self.make_styles()

        try:
            self.iconbitmap(default=str(ART / "level_die.ico"))
        except tk.TclError:
            pass  # no icon file: Tk's own
        self.build_sidebar()
        self.build_footer()
        self.body = tk.Frame(self, bg=BG)
        self.body.pack(side="left", fill="both", expand=True)
        self.pages["play"] = self.build_home()
        for page in settings.pages:
            self.pages[page["id"]] = self.build_page(page)
        self.pages["mods"] = self.build_mods()
        self.pages["saves"] = self.build_saves()
        self.pages["controls"] = self.build_controls()
        self.pages["logs"] = self.build_logs()
        self.pages["profiles"] = self.build_profiles()
        self.pages["about"] = self.build_about()
        self.show_page("play")
        self.refresh()

        self.bind_all("<MouseWheel>", self.wheel)
        self.protocol("WM_DELETE_WINDOW", self.close)
        self.place_on_screen()
        threading.Thread(target=self.detect, daemon=True).start()

    def px(self, value):
        return int(round(value * self.dpi))

    def make_fonts(self):
        families = set(tkfont.families())
        ui = "Segoe UI" if "Segoe UI" in families else "TkDefaultFont"
        strong = "Segoe UI Semibold" if "Segoe UI Semibold" in families else ui
        logo = "Impact" if "Impact" in families else strong
        self.small = tkfont.Font(family=ui, size=9)
        self.normal = tkfont.Font(family=ui, size=10)
        self.label_font = tkfont.Font(family=strong, size=11)
        self.nav_font = tkfont.Font(family=strong, size=11)
        self.title_font = tkfont.Font(family=strong, size=22)
        self.logo_font = tkfont.Font(family=logo, size=31)
        self.play_font = tkfont.Font(family=logo, size=20)

    def make_styles(self):
        style = ttk.Style(self)
        style.theme_use("clam")
        style.configure("Dark.TCombobox", fieldbackground=PANEL_HOVER, background=PANEL_HOVER, foreground=TEXT, arrowcolor=ACCENT,
                        bordercolor=LINE, lightcolor=PANEL_HOVER, darkcolor=PANEL_HOVER, padding=self.px(4))
        style.map("Dark.TCombobox", fieldbackground=[("readonly", PANEL_HOVER), ("disabled", PANEL)],
                  foreground=[("readonly", TEXT), ("disabled", FAINT)], background=[("disabled", PANEL)],
                  arrowcolor=[("disabled", FAINT)], selectbackground=[("readonly", PANEL_HOVER)], selectforeground=[("readonly", TEXT)])
        style.configure("Dark.Vertical.TScrollbar", background=LINE, troughcolor=BG, bordercolor=BG, arrowcolor=DIM,
                        lightcolor=LINE, darkcolor=LINE)
        self.option_add("*TCombobox*Listbox.background", PANEL_HOVER)
        self.option_add("*TCombobox*Listbox.foreground", TEXT)
        self.option_add("*TCombobox*Listbox.selectBackground", ACCENT)
        self.option_add("*TCombobox*Listbox.selectForeground", ON_ACCENT)
        self.option_add("*TCombobox*Listbox.font", self.normal)

    def build_sidebar(self):
        side = tk.Frame(self, bg=SIDEBAR, width=self.px(216))
        side.pack(side="left", fill="y")
        side.pack_propagate(False)
        self.side_logo = self.logo(176)
        if self.side_logo:
            tk.Label(side, image=self.side_logo, bg=SIDEBAR).pack(pady=(self.px(14), self.px(8)))
        else:
            tk.Label(side, text="LEVEL DIE", font=self.logo_font, bg=SIDEBAR, fg=ACCENT).pack(pady=(self.px(18), self.px(10)))
        self.add_nav(side, "play", "Play")
        for page in self.settings.pages:
            self.add_nav(side, page["id"], page["title"])
        self.add_nav(side, "mods", "Mods")
        self.add_nav(side, "saves", "Saves")
        self.add_nav(side, "controls", "Controls")
        self.add_nav(side, "logs", "Logs")
        self.add_nav(side, "profiles", "Profiles")
        self.add_nav(side, "about", "This PC")

    def logo(self, width):
        """The logo at about `width` (times the screen's scale), or None without the picture."""
        wanted = self.px(width)
        sizes = sorted((int(f.stem.rsplit("_", 1)[1]), f) for f in ART.glob("launcher_logo_*.png"))
        fitting = [f for size, f in sizes if size <= wanted * 1.1] or [f for _, f in sizes[:1]]
        return tk.PhotoImage(file=str(fitting[-1])) if fitting else None

    # A page's name in the side list: the chosen one on a slanted red stroke, as in the in-game menu.
    def add_nav(self, parent, page_id, text):
        width, height = self.px(216), self.px(33)
        row = tk.Canvas(parent, width=width, height=height, bg=SIDEBAR, highlightthickness=0, cursor="hand2")
        row.pack(fill="x", pady=self.px(1))
        slash = row.create_polygon(0, 0, width - self.px(6), 0, width - self.px(20), height, 0, height, fill=SIDEBAR, outline="")
        label = row.create_text(self.px(24), height // 2, text=text, font=self.nav_font, fill=DIM, anchor="w")
        row.bind("<Button-1>", lambda _, p=page_id: self.show_page(p))
        row.bind("<Enter>", lambda _, p=page_id: self.nav_paint(p, True))
        row.bind("<Leave>", lambda _, p=page_id: self.nav_paint(p, False))
        self.nav[page_id] = (row, slash, label)

    def nav_paint(self, page_id, inside=False):
        row, slash, label = self.nav[page_id]
        chosen = page_id == self.page
        row.itemconfig(slash, fill=ACCENT if chosen else PANEL_HOVER if inside else SIDEBAR)
        row.itemconfig(label, fill=ON_ACCENT if chosen else TEXT if inside else DIM)

    # The first page: the disc image (the program comes without any game files) and what Play will start.
    def build_home(self):
        outer, inner = self.page_frame("", "")
        outer.winfo_children()[0].pack_forget()
        self.home_logo = self.logo(460)
        if self.home_logo:
            tk.Label(inner, image=self.home_logo, bg=BG).pack(pady=(self.px(22), self.px(16)))
        panel = tk.Frame(inner, bg=PANEL)
        panel.pack(fill="x")
        text = tk.Frame(panel, bg=PANEL)
        text.pack(side="left", fill="both", expand=True, padx=(self.px(18), self.px(12)), pady=self.px(14))
        tk.Label(text, text="Your disc image", font=self.label_font, bg=PANEL, fg=TEXT).pack(anchor="w")
        self.disc_status = tk.Label(text, text="", font=self.normal, bg=PANEL, fg=DIM, justify="left", anchor="w", wraplength=self.px(420))
        self.disc_status.pack(anchor="w", fill="x")
        self.disc_path = tk.Label(text, text="", font=self.small, bg=PANEL, fg=FAINT, justify="left", anchor="w", wraplength=self.px(420))
        self.disc_path.pack(anchor="w", fill="x")
        self.flat_button(panel, "Choose...", self.choose_disc).pack(side="right", padx=self.px(18))
        tk.Label(inner, text="Level Die comes without any game files: it plays from the disc image of your own copy (USA, SLUS-21503). "
                             "The file stays where it is and is never changed.",
                 font=self.small, bg=BG, fg=DIM, justify="left", wraplength=self.px(600)).pack(anchor="w", pady=(self.px(10), 0))
        self.disc_ok = False
        self.setup_process = None
        self.check_disc()
        return outer

    def check_disc(self):
        iso = get_setting(read_lines(), "Game", "Iso")
        problem = disc_problem(iso)
        self.disc_ok = problem is None
        ready = "Ready to play: the right disc."
        if SETUP.exists() and not GAME_CODE.exists():
            ready = "The right disc. Press Play once to set the game up from it: it takes a while, and only happens once."
        self.disc_status.config(text=problem or ready, fg=WARM if problem else TEXT)
        self.disc_path.config(text=iso)

    def choose_disc(self):
        chosen = filedialog.askopenfilename(title="Choose your own disc image (SLUS-21503)", filetypes=[("PS2 disc image", "*.iso"), ("All files", "*.*")])
        if not chosen:
            return
        problem = disc_problem(chosen)
        if problem:
            messagebox.showwarning("Level Die Launcher", f"{problem}\n\n{chosen}")
            return
        lines = read_lines()
        set_setting(lines, "Game", "Iso", str(Path(chosen)))
        try:
            write_lines(lines)
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not save the disc's place: {error}")
        self.check_disc()

    def flat_button(self, parent, text, command):
        button = tk.Label(parent, text=text, font=self.normal, bg=PANEL_HOVER, fg=TEXT, padx=self.px(14), pady=self.px(8), cursor="hand2")
        button.bind("<Button-1>", lambda _: command())
        button.bind("<Enter>", lambda _: button.config(bg=LINE))
        button.bind("<Leave>", lambda _: button.config(bg=PANEL_HOVER))
        return button

    def build_footer(self):
        foot = tk.Frame(self, bg=SIDEBAR)
        foot.pack(side="bottom", fill="x")
        inner = tk.Frame(foot, bg=SIDEBAR)
        inner.pack(fill="x", padx=self.px(16), pady=self.px(12))
        play = tk.Label(inner, text="PLAY", font=self.play_font, bg=ACCENT, fg=ON_ACCENT, padx=self.px(44), pady=self.px(6), cursor="hand2")
        play.pack(side="right")
        play.bind("<Button-1>", lambda _: self.play())
        play.bind("<Enter>", lambda _: play.config(bg=ACCENT_HOT))
        play.bind("<Leave>", lambda _: play.config(bg=ACCENT))
        self.flat_button(inner, "Save", self.save).pack(side="right", padx=self.px(10))
        self.flat_button(inner, "Use recommended", self.recommend).pack(side="right")
        self.status = tk.Label(inner, text="", font=self.small, bg=SIDEBAR, fg=DIM, anchor="w")
        self.status.pack(side="left", fill="x", expand=True)

    def page_frame(self, title, subtitle):
        outer = tk.Frame(self.body, bg=BG)
        head = tk.Frame(outer, bg=BG)
        head.pack(fill="x", padx=self.px(28), pady=(self.px(20), self.px(10)))
        tk.Label(head, text=title, font=self.title_font, bg=BG, fg=TEXT, anchor="w").pack(anchor="w")
        tk.Label(head, text=subtitle, font=self.normal, bg=BG, fg=DIM, anchor="w").pack(anchor="w")
        holder = tk.Frame(outer, bg=BG)
        holder.pack(fill="both", expand=True, padx=(self.px(28), self.px(8)), pady=(0, self.px(12)))
        canvas = tk.Canvas(holder, bg=BG, highlightthickness=0)
        bar = ttk.Scrollbar(holder, orient="vertical", command=canvas.yview, style="Dark.Vertical.TScrollbar")
        canvas.configure(yscrollcommand=bar.set)
        canvas.pack(side="left", fill="both", expand=True)
        inner = tk.Frame(canvas, bg=BG)
        window = canvas.create_window((0, 0), window=inner, anchor="nw")

        def sync(_=None):
            canvas.configure(scrollregion=canvas.bbox("all"))
            if inner.winfo_reqheight() > canvas.winfo_height():
                bar.pack(side="right", fill="y", padx=(self.px(6), 0))
            else:
                bar.pack_forget()

        inner.bind("<Configure>", sync)
        canvas.bind("<Configure>", lambda e: (canvas.itemconfigure(window, width=e.width), sync()))
        outer.canvas = canvas
        return outer, inner

    def build_page(self, page):
        outer, inner = self.page_frame(page["title"], page["subtitle"])
        for item in page["items"]:
            self.build_row(inner, item)
        return outer

    def build_row(self, parent, item):
        item_id = item["id"]
        row = tk.Frame(parent, bg=PANEL)
        row.pack(fill="x", pady=(0, self.px(2)))
        text = tk.Frame(row, bg=PANEL)
        text.pack(side="left", fill="both", expand=True, padx=(self.px(16), self.px(20)), pady=self.px(11))
        title = tk.Label(text, text=item["label"], font=self.label_font, bg=PANEL, fg=TEXT, anchor="w")
        title.pack(anchor="w")
        help_text = tk.Label(text, text=item.get("help", ""), font=self.small, bg=PANEL, fg=DIM, anchor="w", justify="left",
                             wraplength=self.px(340))
        help_text.pack(anchor="w", fill="x")
        holder = tk.Frame(row, bg=PANEL)
        holder.pack(side="right", padx=(0, self.px(16)), pady=self.px(11))
        get = lambda: self.settings.values[item_id]
        put = lambda value: self.change(item_id, value)
        kind = item["type"]
        if kind in ("toggle", "pnach"):
            control = Toggle(holder, self, get, put)
        elif kind == "segmented":
            control = Segmented(holder, self, self.settings.options(item_id), get, put)
        elif kind == "slider":
            control = Slider(holder, self, item["min"], item["max"], item.get("suffix", ""), get, put, item.get("scale", 1))
        elif kind == "path":
            control = self.path_control(holder, item_id)
        else:
            control = self.choice_control(holder, item_id)
        control.pack()
        self.widgets[item_id] = (control, title, help_text, kind)

    def choice_control(self, parent, item_id):
        options = self.settings.options(item_id)
        labels = [option["label"] for option in options]
        var = tk.StringVar()
        box = ttk.Combobox(parent, textvariable=var, values=labels, state="readonly", font=self.normal, style="Dark.TCombobox",
                           width=max(18, max(len(label) for label in labels)))

        def picked(_):
            self.change(item_id, options[labels.index(var.get())]["value"])
            box.selection_clear()

        box.bind("<<ComboboxSelected>>", picked)
        box.bind("<MouseWheel>", lambda _: "break")
        box.var = var
        box.lookup = {option["value"]: option["label"] for option in options}
        return box

    def path_control(self, parent, item_id):
        frame = tk.Frame(parent, bg=PANEL)
        var = tk.StringVar(value=self.settings.values[item_id])
        entry = tk.Entry(frame, textvariable=var, font=self.small, width=34, bg=PANEL_HOVER, fg=TEXT, insertbackground=TEXT,
                         relief="flat", disabledbackground=PANEL, disabledforeground=FAINT, highlightthickness=1,
                         highlightbackground=LINE, highlightcolor=ACCENT)
        entry.pack(side="left", ipady=self.px(4))
        var.trace_add("write", lambda *_: self.change(item_id, var.get(), redraw=False))

        def browse():
            if frame.active:
                chosen = filedialog.askdirectory(title="Choose the HD pack's SLUS-21503 folder", initialdir=var.get() or str(ROOT))
                if chosen:
                    var.set(str(Path(chosen)))

        button = self.flat_button(frame, "Browse", browse)
        if self.settings.items[item_id].get("browse", True):
            button.pack(side="left", padx=(self.px(6), 0))
        frame.entry, frame.var, frame.active, frame.button = entry, var, True, button
        return frame

    def build_mods(self):
        outer, inner = self.page_frame("Mods", "Turn mods on and off, and set which comes first. Saved with the settings.")
        self.mods_list = tk.Frame(inner, bg=BG)
        self.mods_list.pack(fill="x")
        buttons = tk.Frame(inner, bg=BG)
        buttons.pack(anchor="w", pady=(self.px(14), 0))
        self.flat_button(buttons, "Add patch file", self.add_patch_mod).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "Add texture pack", self.add_texture_mod).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "Add mod bundle (.zip)", self.add_bundle_mod).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "Open mods folder", lambda: (MODS.mkdir(parents=True, exist_ok=True), self.open_folder(MODS))).pack(side="left")
        tk.Label(inner, text="Patch mods (.pnach) work with both renderers. Texture packs here are for the native renderer; the\n"
                             "one HD pack of the original renderer is on the Image page. A mod higher in the list wins where two\n"
                             "replace the same texture. Changes apply from the next start of the game.",
                 font=self.small, bg=BG, fg=DIM, justify="left").pack(anchor="w", pady=(self.px(12), 0))
        self.draw_mods()
        return outer

    def mod_row(self, mod, on, toggle, order=None, remove=None):
        row = tk.Frame(self.mods_list, bg=PANEL)
        row.pack(fill="x", pady=(0, self.px(2)))
        text = tk.Frame(row, bg=PANEL)
        text.pack(side="left", fill="both", expand=True, padx=(self.px(16), self.px(20)), pady=self.px(10))
        title = mod.get("name", mod["id"]) + (f"  {mod['version']}" if mod.get("version") else "")
        tk.Label(text, text=title, font=self.label_font, bg=PANEL, fg=TEXT, anchor="w").pack(anchor="w")
        about = " - ".join(x for x in (mod.get("author", ""), mod.get("description", "")) if x)
        tk.Label(text, text=about, font=self.small, bg=PANEL, fg=DIM, anchor="w", justify="left", wraplength=self.px(380)).pack(anchor="w")
        holder = tk.Frame(row, bg=PANEL)
        holder.pack(side="right", padx=(0, self.px(16)))
        if remove:
            self.flat_button(holder, "Remove", remove).pack(side="right", padx=(self.px(8), 0))
        if order:
            self.flat_button(holder, "Down", lambda: order(1)).pack(side="right", padx=(self.px(4), 0))
            self.flat_button(holder, "Up", lambda: order(-1)).pack(side="right", padx=(self.px(8), 0))
        Toggle(holder, self, lambda: "1" if on() else "0", lambda value: toggle(value == "1")).pack(side="right")

    def draw_mods(self):
        for child in self.mods_list.winfo_children():
            child.destroy()
        for mod in BUILT_IN_MODS:
            self.mod_row(mod, lambda m=mod: self.mods.built_in_on(m),
                         lambda on, m=mod: (self.mods.set_built_in(m, on), self.refresh(), self.draw_mods()))
        for mod in self.mods.list:
            i = mod["id"]
            self.mod_row(mod, lambda i=i: self.mods.enabled.get(i, False),
                         lambda on, i=i: (self.mods.enabled.__setitem__(i, on), self.draw_mods(), self.show_dirty()),
                         order=lambda step, i=i: (self.mods.move(i, step), self.draw_mods(), self.show_dirty()),
                         remove=lambda i=i: self.remove_mod(i))

    def add_mod(self, add, chosen):
        if not chosen:
            return
        try:
            new = add(chosen)
        except (OSError, ValueError, zipfile.BadZipFile) as error:
            messagebox.showerror("Level Die Launcher", f"Could not add the mod: {error}")
            return
        saved = self.mods.saved
        enabled = dict(self.mods.enabled, **{new: True})
        order = [m["id"] for m in self.mods.list]
        self.mods.load()  # the new folder is read like any other
        self.mods.enabled.update(enabled)
        self.mods.list.sort(key=lambda m: order.index(m["id"]) if m["id"] in order else len(order))
        self.mods.saved = saved
        self.draw_mods()
        self.show_dirty()

    def add_patch_mod(self):
        self.add_mod(self.mods.add_patch, filedialog.askopenfilename(title="Choose a patch file", filetypes=[("PCSX2 patches", "*.pnach")]))

    def add_texture_mod(self):
        self.add_mod(self.mods.add_textures, filedialog.askdirectory(title="Choose the texture pack's folder"))

    def add_bundle_mod(self):
        self.add_mod(self.mods.add_bundle, filedialog.askopenfilename(title="Choose a mod bundle", filetypes=[("Mod bundles", "*.zip")]))

    def remove_mod(self, mod_id_):
        mod = next(m for m in self.mods.list if m["id"] == mod_id_)
        if messagebox.askyesno("Level Die Launcher", f"Remove {mod.get('name', mod_id_)}? Its folder in the mods folder is deleted "
                                                    "(a texture pack it points at stays where it is)."):
            self.mods.remove(mod_id_)
            self.draw_mods()
            self.show_dirty()

    def build_saves(self):
        outer, inner = self.page_frame("Saves", "Your memory cards, and copies of them to go back to")
        tk.Label(inner, text="On the card", font=self.label_font, bg=BG, fg=TEXT).pack(anchor="w", pady=(0, self.px(6)))
        self.saves_list = tk.Frame(inner, bg=BG)
        self.saves_list.pack(fill="x")
        buttons = tk.Frame(inner, bg=BG)
        buttons.pack(anchor="w", pady=(self.px(12), 0))
        self.flat_button(buttons, "Back up now", self.back_up_saves).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "Export to .zip", self.export_saves).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "Import from .zip", self.import_saves).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "Open backups folder", lambda: (backups_dir().mkdir(parents=True, exist_ok=True), self.open_folder(backups_dir()))).pack(side="left")
        tk.Label(inner, text="Backups", font=self.label_font, bg=BG, fg=TEXT).pack(anchor="w", pady=(self.px(18), self.px(6)))
        self.backups_list = tk.Frame(inner, bg=BG)
        self.backups_list.pack(fill="x")
        tk.Label(inner, text=f"Play makes a backup first and keeps the last {KEEP_AUTO_BACKUPS} of those. Restore and Import back up the\n"
                             "saves there are before they replace them. Neither works while the game is running.",
                 font=self.small, bg=BG, fg=DIM, justify="left").pack(anchor="w", pady=(self.px(12), 0))
        self.draw_saves()
        return outer

    def draw_saves(self):
        for frame in (self.saves_list, self.backups_list):
            for child in frame.winfo_children():
                child.destroy()
        saves = Saves.list_saves()
        if not saves:
            tk.Label(self.saves_list, text="No saves yet.", font=self.small, bg=BG, fg=DIM).pack(anchor="w")
        for name, changed in saves:
            row = tk.Frame(self.saves_list, bg=PANEL)
            row.pack(fill="x", pady=(0, self.px(2)))
            tk.Label(row, text=name, font=self.normal, bg=PANEL, fg=TEXT, anchor="w").pack(side="left", padx=self.px(16), pady=self.px(8))
            tk.Label(row, text=time.strftime("%Y-%m-%d %H:%M", time.localtime(changed)), font=self.small, bg=PANEL, fg=DIM).pack(side="right", padx=self.px(16))
        backups = Saves.backups()
        if not backups:
            tk.Label(self.backups_list, text="No backups yet.", font=self.small, bg=BG, fg=DIM).pack(anchor="w")
        for folder, label in backups[:20]:
            row = tk.Frame(self.backups_list, bg=PANEL)
            row.pack(fill="x", pady=(0, self.px(2)))
            tk.Label(row, text=label, font=self.normal, bg=PANEL, fg=TEXT, anchor="w").pack(side="left", padx=self.px(16), pady=self.px(8))
            self.flat_button(row, "Restore", lambda f=folder: self.restore_saves(f)).pack(side="right", padx=self.px(16), pady=self.px(6))

    def saves_busy(self):
        if game_running():
            messagebox.showinfo("Level Die Launcher", "Close the game first: it keeps the memory cards open while it runs.")
            return True
        return False

    def back_up_saves(self):
        try:
            folder = Saves.back_up("by hand")
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not back up the saves: {error}")
            return
        self.status.config(text=f"Backed up to {folder.name}." if folder else "There are no saves to back up yet.", fg=DIM)
        self.draw_saves()

    def restore_saves(self, folder):
        if self.saves_busy() or not messagebox.askyesno("Level Die Launcher", f"Put the saves of {folder.name} back? The saves there are now are "
                                                                             "backed up first."):
            return
        try:
            Saves.replace_with(folder / "memcards")
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not restore the saves: {error}")
            return
        self.status.config(text=f"Restored {folder.name}.", fg=DIM)
        self.draw_saves()

    def export_saves(self):
        path = filedialog.asksaveasfilename(title="Export the saves", defaultextension=".zip", filetypes=[("Zip files", "*.zip")],
                                            initialfile=f"Level Die saves {time.strftime('%Y-%m-%d')}.zip")
        if not path:
            return
        try:
            Saves.export(path)
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not export the saves: {error}")
            return
        self.status.config(text=f"Exported to {Path(path).name}.", fg=DIM)

    def import_saves(self):
        path = filedialog.askopenfilename(title="Import saves", filetypes=[("Zip files", "*.zip")])
        if not path or self.saves_busy() or not messagebox.askyesno(
                "Level Die Launcher", f"Replace the saves with the ones in {Path(path).name}? The saves there are now are backed up first."):
            return
        try:
            Saves.import_zip(path)
        except (OSError, ValueError, zipfile.BadZipFile) as error:
            messagebox.showerror("Level Die Launcher", f"Could not import the saves: {error}")
            return
        self.status.config(text=f"Imported {Path(path).name}.", fg=DIM)
        self.draw_saves()

    def build_controls(self):
        outer, inner = self.page_frame("Controls", "Keyboard and controller, for each player. Click a binding, then press the key or button.")
        self.pads_label = tk.Label(inner, text="", font=self.small, bg=BG, fg=DIM, justify="left", anchor="w")
        self.pads_label.pack(anchor="w", pady=(0, self.px(8)))
        top = tk.Frame(inner, bg=BG)
        top.pack(fill="x", pady=(0, self.px(8)))
        self.player_switch = Segmented(top, self, [{"label": "Player 1", "value": "Pad1"}, {"label": "Player 2", "value": "Pad2"}],
                                       lambda: self.control_pad, self.pick_player)
        self.player_switch.pack(side="left")
        self.flat_button(top, "Reset to default layout", self.reset_controls).pack(side="right")
        self.controls_list = tk.Frame(inner, bg=BG)
        self.controls_list.pack(fill="x")
        tk.Label(inner, text="Esc cancels, Delete clears a binding. F1 cannot be bound: it opens the game's own Controls screen.\n"
                             "Controllers are found through Windows' XInput (Xbox-style ones, and others with an XInput driver).\n"
                             "The game picks up saved changes while it runs.",
                 font=self.small, bg=BG, fg=DIM, justify="left").pack(anchor="w", pady=(self.px(12), 0))
        self.bind_all("<KeyPress>", self.capture_key, add="+")
        self.draw_controls()
        self.after(500, self.watch_pads)
        return outer

    def pick_player(self, pad):
        self.control_pad = pad
        self.capture = None
        self.player_switch.set_active(True)
        self.draw_controls()

    def watch_pads(self):
        found = [slot for slot in range(4) if read_pad(slot) is not None]
        if not xinput():
            text = "XInput is not on this PC: controllers cannot be listed here (the game finds them itself)."
        elif found:
            text = "Connected controllers: " + ", ".join(f"controller {slot + 1}" for slot in found) + "."
        else:
            text = "No controller connected (XInput). Plug one in and it shows here."
        if self.pads_label.cget("text") != text:
            self.pads_label.config(text=text)
        if self.capture and self.capture[2] == "pad":
            for slot in found:
                element = pad_element(read_pad(slot))
                if element:
                    pad, key, _ = self.capture
                    self.capture = None
                    self.controls.set(pad, key, "pad", f"SDL-{self.controls.pad_index(pad)}/{element}")
                    self.draw_controls()
                    self.show_dirty()
                    break
        try:
            self.after(30 if self.capture else 1000, self.watch_pads)
        except tk.TclError:
            pass

    def binding_text(self, pad, key, kind):
        value = self.controls.get(pad, key, kind)
        if not value:
            return "-"
        element = value.split("/", 1)[1]
        return element if kind == "key" else PAD_NAMES.get(element, element)

    def draw_controls(self):
        for child in self.controls_list.winfo_children():
            child.destroy()
        if not CONTROLS.exists():
            tk.Label(self.controls_list, text="The default layout: the game writes it when it starts next. Start the game once to change it here.",
                     font=self.small, bg=BG, fg=DIM).pack(anchor="w")
            return
        pad = self.control_pad
        for key, label in PAD_KEYS:
            row = tk.Frame(self.controls_list, bg=PANEL)
            row.pack(fill="x", pady=(0, self.px(2)))
            tk.Label(row, text=label, font=self.normal, bg=PANEL, fg=TEXT, anchor="w", width=22).pack(side="left", padx=self.px(16), pady=self.px(6))
            for kind, title in (("pad", "Controller"), ("key", "Keyboard")):
                waiting = self.capture == (pad, key, kind)
                text = ("Press a button..." if kind == "pad" else "Press a key...") if waiting else self.binding_text(pad, key, kind)
                button = self.flat_button(row, f"{title}: {text}", lambda k=key, t=kind: self.start_capture(k, t))
                button.config(width=26, anchor="w", fg=ACCENT if waiting else TEXT)
                button.pack(side="right", padx=(0, self.px(8)), pady=self.px(4))

    def start_capture(self, key, kind):
        self.capture = (self.control_pad, key, kind)
        self.draw_controls()

    def capture_key(self, event):
        if not self.capture or self.page != "controls":
            return None
        pad, key, kind = self.capture
        if event.keysym == "Escape":
            self.capture = None
        elif event.keysym == "Delete" or (kind == "pad" and event.keysym == "BackSpace"):
            self.capture = None
            self.controls.set(pad, key, kind, "")
        elif kind == "key":
            name = tk_key_name(event.keysym)
            if not name:
                self.status.config(text=f"The game cannot use {event.keysym} for a button.", fg=WARM)
                return "break"
            self.capture = None
            self.controls.set(pad, key, "key", "Keyboard/" + name)
        else:
            return "break"
        self.draw_controls()
        self.show_dirty()
        return "break"

    def reset_controls(self):
        if not messagebox.askyesno("Level Die Launcher", "Go back to the default controls for both players? The current ones are kept "
                                                        "as controls.ini.bak."):
            return
        try:
            self.controls.reset()
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not reset the controls: {error}")
            return
        self.capture = None
        self.draw_controls()
        self.status.config(text="Default controls from the next start of the game.", fg=DIM)

    def build_logs(self):
        outer = tk.Frame(self.body, bg=BG)
        outer.canvas = tk.Canvas(outer)  # show_page scrolls a page's canvas to its top; this page scrolls its text instead
        head = tk.Frame(outer, bg=BG)
        head.pack(fill="x", padx=self.px(28), pady=(self.px(20), self.px(10)))
        tk.Label(head, text="Logs", font=self.title_font, bg=BG, fg=TEXT, anchor="w").pack(anchor="w")
        tk.Label(head, text="What the game wrote while it ran: the last session first. Useful when something goes wrong.",
                 font=self.normal, bg=BG, fg=DIM, anchor="w").pack(anchor="w")
        bar = tk.Frame(outer, bg=BG)
        bar.pack(fill="x", padx=self.px(28))
        self.log_choice = tk.StringVar()
        self.log_box = ttk.Combobox(bar, textvariable=self.log_choice, state="readonly", font=self.normal, style="Dark.TCombobox", width=34)
        self.log_box.pack(side="left")
        self.log_box.bind("<<ComboboxSelected>>", lambda _: self.show_log())
        self.log_problems = tk.StringVar(value="0")
        Toggle(bar, self, self.log_problems.get, lambda v: (self.log_problems.set(v), self.show_log())).pack(side="left", padx=(self.px(14), self.px(6)))
        tk.Label(bar, text="Problems only", font=self.small, bg=BG, fg=DIM).pack(side="left")
        self.flat_button(bar, "Open logs folder", lambda: (LOGS.mkdir(parents=True, exist_ok=True), self.open_folder(LOGS))).pack(side="right")
        self.flat_button(bar, "Copy", self.copy_log).pack(side="right", padx=(0, self.px(8)))
        self.flat_button(bar, "Refresh", self.load_logs).pack(side="right", padx=(0, self.px(8)))
        holder = tk.Frame(outer, bg=BG)
        holder.pack(fill="both", expand=True, padx=(self.px(28), self.px(8)), pady=(self.px(10), self.px(12)))
        self.log_text = tk.Text(holder, bg=PANEL, fg=TEXT, font=("Consolas", 9), relief="flat", wrap="none", insertbackground=TEXT,
                                highlightthickness=0, padx=self.px(10), pady=self.px(8))
        scroll = ttk.Scrollbar(holder, orient="vertical", command=self.log_text.yview, style="Dark.Vertical.TScrollbar")
        self.log_text.configure(yscrollcommand=scroll.set)
        scroll.pack(side="right", fill="y", padx=(self.px(6), 0))
        self.log_text.pack(side="left", fill="both", expand=True)
        self.load_logs()
        return outer

    def load_logs(self):
        self.logs = log_files()
        names = [f"{f.name}  ({time.strftime('%Y-%m-%d %H:%M', time.localtime(f.stat().st_mtime))})" for f in self.logs]
        self.log_box.config(values=names)
        if names:
            self.log_box.current(0)
        self.show_log()

    def show_log(self):
        self.log_text.config(state="normal")
        self.log_text.delete("1.0", "end")
        if not getattr(self, "logs", None):
            self.log_text.insert("end", "No logs yet. The game writes one each time it starts from Play.")
        else:
            try:
                lines = log_tail(self.logs[self.log_box.current()], problems_only=self.log_problems.get() == "1")
            except OSError as error:
                lines = [f"Could not read the log: {error}"]
            self.log_text.insert("end", "\n".join(lines) if lines else "Nothing to show.")
            self.log_text.see("end")
        self.log_text.config(state="disabled")

    def copy_log(self):
        self.clipboard_clear()
        self.clipboard_append(self.log_text.get("1.0", "end"))
        self.status.config(text="The shown lines are copied.", fg=DIM)

    def reset_settings(self):
        """Every setting on the pages back to the game's default. leveldie.ini is kept as leveldie.ini.bak first; mods,
        controls and saves stay as they are."""
        if not messagebox.askyesno("Level Die Launcher", "Put every setting back to its default? The current file is kept as leveldie.ini.bak. "
                                                        "Mods, controls and saves stay as they are."):
            return
        try:
            shutil.copyfile(INI, INI.with_suffix(".ini.bak"))
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not keep a copy of the settings: {error}")
            return
        for item_id, item in self.settings.items.items():
            self.settings.values[item_id] = "0" if item["type"] == "pnach" else item["default"]
        self.change("native_preset", "polished", redraw=False)  # the look a new install starts with
        self.refresh()
        if self.save():
            self.status.config(text="Settings are back to their defaults (the old ones are in leveldie.ini.bak).", fg=DIM)

    def build_profiles(self):
        outer, inner = self.page_frame("Profiles", "Each profile has its own settings and its own saves. Play starts the one in use.")
        self.profiles_list = tk.Frame(inner, bg=BG)
        self.profiles_list.pack(fill="x")
        buttons = tk.Frame(inner, bg=BG)
        buttons.pack(anchor="w", pady=(self.px(12), 0))
        self.flat_button(buttons, "New profile", self.new_profile).pack(side="left", padx=(0, self.px(8)))
        self.flat_button(buttons, "New Speedrun profile", lambda: self.new_profile("Speedrun")).pack(side="left")
        tk.Label(inner, text="A new profile starts with the settings you have now and with empty saves (Import on the Saves page\n"
                             "brings saves in). Deleting a profile keeps its saves in Standard's backups. Mods and controls are\n"
                             "shared by all profiles.", font=self.small, bg=BG, fg=DIM, justify="left").pack(anchor="w", pady=(self.px(12), 0))
        self.draw_profiles()
        return outer

    def draw_profiles(self):
        for child in self.profiles_list.winfo_children():
            child.destroy()
        current = active_profile()
        for name in Profiles.names():
            row = tk.Frame(self.profiles_list, bg=PANEL)
            row.pack(fill="x", pady=(0, self.px(2)))
            tk.Label(row, text=name + ("   (in use)" if name == current else ""), font=self.label_font, bg=PANEL,
                     fg=ACCENT if name == current else TEXT, anchor="w").pack(side="left", padx=self.px(16), pady=self.px(10))
            saves = profile_home(name) / "memcards" / "mc0"
            count = len([p for p in saves.iterdir() if p.is_dir()]) if saves.is_dir() else 0
            tk.Label(row, text=f"{count} save{'s' if count != 1 else ''}", font=self.small, bg=PANEL, fg=DIM).pack(side="left")
            if name != STANDARD and name != current:
                self.flat_button(row, "Delete", lambda n=name: self.delete_profile(n)).pack(side="right", padx=(self.px(8), self.px(16)), pady=self.px(6))
            if name != current:
                self.flat_button(row, "Use", lambda n=name: self.use_profile(n)).pack(side="right", padx=(0, self.px(8) if name != STANDARD else self.px(16)), pady=self.px(6))

    def use_profile(self, name):
        """Keeps the settings of the profile in use, loads the other's, and points the game at its saves."""
        if game_running():
            messagebox.showinfo("Level Die Launcher", "Close the game first: profiles change its saves.")
            return
        try:
            Profiles.keep_settings(active_profile(), self.settings.values)
            stored = Profiles.stored_settings(name)
            if stored:
                for item_id, value in stored.items():
                    if item_id in self.settings.values:
                        self.settings.values[item_id] = value
            lines = read_lines()
            Profiles.point_game(lines, name)
            write_lines(lines)
            self.settings.save()
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not change the profile: {error}")
            return
        self.refresh()
        self.draw_profiles()
        self.draw_saves()
        self.status.config(text=f"Profile {name} in use.", fg=DIM)

    def new_profile(self, name=None):
        name = name or simpledialog.askstring("Level Die Launcher", "Name of the new profile:", parent=self)
        if not name:
            return
        name = name.strip()
        try:
            Profiles.create(name, self.settings.values)
        except (OSError, ValueError) as error:
            messagebox.showerror("Level Die Launcher", str(error))
            return
        self.draw_profiles()
        if messagebox.askyesno("Level Die Launcher", f"Profile {name} made. Use it now?"):
            self.use_profile(name)

    def delete_profile(self, name):
        if not messagebox.askyesno("Level Die Launcher", f"Delete the profile {name}? Its saves are kept in Standard's backups."):
            return
        try:
            Profiles.delete(name)
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not delete the profile: {error}")
            return
        self.draw_profiles()

    def build_about(self):
        outer, inner = self.page_frame("This PC", "What the game has to work with, and where your files are")
        panel = tk.Frame(inner, bg=PANEL)
        panel.pack(fill="x")
        self.pc_label = tk.Label(panel, text="Checking this PC...", font=self.normal, bg=PANEL, fg=TEXT, justify="left", anchor="w")
        self.pc_label.pack(anchor="w", padx=self.px(16), pady=(self.px(14), self.px(4)))
        self.advice = tk.Label(panel, text="", font=self.small, bg=PANEL, fg=DIM, justify="left", anchor="w", wraplength=self.px(620))
        self.advice.pack(anchor="w", padx=self.px(16), pady=(0, self.px(14)))
        tk.Label(inner, text="Open a folder", font=self.label_font, bg=BG, fg=TEXT).pack(anchor="w", pady=(self.px(16), self.px(6)))
        buttons = tk.Frame(inner, bg=BG)
        buttons.pack(anchor="w")
        for text, path in [("Saves", BIN / "memcards"), ("Settings", BIN), ("Logs", BIN / "logs")]:
            self.flat_button(buttons, text, lambda p=path: self.open_folder(p)).pack(side="left", padx=(0, self.px(8)))
        tk.Label(inner, text="Settings", font=self.label_font, bg=BG, fg=TEXT).pack(anchor="w", pady=(self.px(16), self.px(6)))
        self.flat_button(inner, "Reset settings to defaults", self.reset_settings).pack(anchor="w")
        tk.Label(inner, text="In the game: F1 opens the settings (Select + Start on a controller), F3 shows the frame rate, F11 switches full screen.",
                 font=self.small, bg=BG, fg=DIM, justify="left").pack(anchor="w", pady=(self.px(18), 0))
        address = local_address()
        if address:
            tk.Label(inner, text="Hosting online", font=self.label_font, bg=BG, fg=TEXT).pack(anchor="w", pady=(self.px(16), self.px(4)))
            tk.Label(inner, text=f"On the same network, the other player joins {address}. Over the internet, they need your public address,\n"
                                 "and you forward the port on your router. Let the game through if Windows Firewall asks.",
                     font=self.small, bg=BG, fg=DIM, justify="left").pack(anchor="w")
        return outer

    def open_folder(self, path):
        try:
            os.startfile(path)
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not open {path}: {error}")

    def show_page(self, page_id):
        old, self.page = self.page, page_id
        if old:
            self.pages[old].pack_forget()
            self.nav_paint(old)
        self.pages[page_id].pack(fill="both", expand=True)
        self.pages[page_id].canvas.yview_moveto(0)
        self.nav_paint(page_id)

    def wheel(self, event):
        canvas = self.pages[self.page].canvas
        if canvas.bbox("all") and canvas.bbox("all")[3] > canvas.winfo_height():
            canvas.yview_scroll(-int(event.delta / 120), "units")

    def change(self, item_id, value, redraw=True):
        self.settings.values[item_id] = value
        # A preset fills in the items it names.
        for option in self.settings.items[item_id].get("options", []):
            if option["value"] == value:
                for other, preset in option.get("items", {}).items():
                    self.settings.values[other] = preset
        if redraw:
            self.refresh()
        else:
            self.show_dirty()

    def refresh(self):
        for item_id, (control, title, help_text, kind) in self.widgets.items():
            active = self.settings.enabled(item_id)
            title.config(fg=TEXT if active else FAINT)
            help_text.config(fg=DIM if active else FAINT)
            value = self.settings.values[item_id]
            if kind == "choice":
                control.var.set(control.lookup.get(value, value))
                control.config(state="readonly" if active else "disabled")
            elif kind == "path":
                if control.var.get() != value:
                    control.var.set(value)
                control.entry.config(state="normal" if active else "disabled")
                control.active = active
            else:
                control.set_active(active)
        self.show_dirty()

    def show_dirty(self):
        if self.settings.dirty() or self.mods.dirty() or self.controls.dirty():
            self.status.config(text="Unsaved changes", fg=WARM)
        elif self.status.cget("fg") == WARM:
            self.status.config(text="", fg=DIM)

    def place_on_screen(self):
        """Fits the screen and stays above the taskbar, so the buttons at the bottom can always be reached."""
        self.update_idletasks()
        margin = self.px(90)
        width = min(self.px(1040), self.winfo_screenwidth() - self.px(20))
        height = min(self.px(760), self.winfo_screenheight() - margin)
        self.minsize(min(width, self.px(860)), min(height, self.px(560)))
        x = max(0, (self.winfo_screenwidth() - width) // 2)
        y = max(0, (self.winfo_screenheight() - height - self.px(30)) // 2)
        self.geometry(f"{width}x{height}+{x}+{y}")

    def detect(self):
        info = pc_info()
        score = cpu_score()
        try:
            self.after(0, lambda: self.show_pc(info, score))
        except (RuntimeError, tk.TclError):
            pass  # the window was closed while this ran

    def show_pc(self, info, score):
        self.score = score
        parts = []
        if info:
            ram = round(int(info.get("ram", 0)) / 2**30)
            gpus = info.get("gpus", [])
            gpus = gpus if isinstance(gpus, list) else [gpus]
            parts.append(f"{info.get('cpu', 'Unknown CPU')}, {info.get('cores', '?')} cores, {ram} GB RAM")
            parts.append("Graphics: " + ", ".join(gpus))
        parts.append(f"CPU speed score: {score:.1f}")
        self.pc_label.config(text="\n".join(parts))
        if self.settings.values.get("native_enabled") == "1":
            self.advice.config(text="The native renderer makes the frames in between on the graphics card. If fights slow down, choose the Clean or "
                                    "Original preset on the Graphics page.")
        elif score >= REFERENCE_SCORE * SIXTY_FPS_FACTOR:
            self.advice.config(text="This CPU is in the range of the laptop 60 FPS was tuned on (an i7-8750H).")
        else:
            self.advice.config(text="This CPU is slower than the laptop 60 FPS was tuned on (an i7-8750H), "
                                    "so 60 FPS may slow down in fights. 30 FPS is the safer choice.")

    def recommend(self):
        values = recommended_values(self.score)
        for item_id, value in values.items():
            self.settings.values[item_id] = value
        self.refresh()
        if self.score is None:
            self.status.config(text="Recommended speed settings chosen. Still checking this PC, so frame rate and resolution stayed.", fg=WARM)
        else:
            self.status.config(text=f"Recommended: {values['fps']} FPS at {values['resolution']}x. Press Save or Play to keep it.", fg=WARM)

    def save(self):
        try:
            self.settings.save()
            self.mods.save()
            if self.controls.dirty():
                self.controls.save()
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not save the settings: {error}")
            return False
        self.status.config(text="Saved.", fg=DIM)
        return True

    def online_problem(self):
        """What stops online play from working as set, or None."""
        values = self.settings.values
        if not values.get("net_mode"):
            return None
        if values["net_mode"] == "join" and not values.get("net_address", "").strip():
            return "To join a game, enter the host's address under Online play."
        port = values.get("net_port", "").strip()
        if not port.isdigit() or not 1 <= int(port) <= 65535:
            return "The port under Online play must be a number from 1 to 65535."
        return None

    def show_invite(self):
        """Hosting: what the other player types in to join (this PC's address and the port), copied for them."""
        port = self.settings.values.get("net_port", "").strip() or "27512"
        address = local_address()
        if not address:
            messagebox.showinfo("Level Die Launcher", f"Hosting on port {port}. This PC's network address could not be found: "
                                "the other player needs it (Windows Settings, Network, Properties).")
            return
        invite = f"{address}:{port}"
        copied = False
        try:  # clip.exe keeps it after the launcher closes, which Tk's own clipboard does not
            subprocess.run(["clip"], input=invite, text=True, timeout=5, creationflags=NO_WINDOW, check=True)
            copied = True
        except (OSError, subprocess.SubprocessError):
            pass
        messagebox.showinfo("Level Die Launcher",
                            f"Send the other player this invite{' (it is copied)' if copied else ''}:\n\n    {invite}\n\n"
                            "They choose Online play: Join, and paste it as the host address.\n\n"
                            f"This works on the same network. Over the internet, they need your internet address instead, "
                            f"and your router must forward UDP port {port} to this PC. Windows may ask to let the game "
                            "through the firewall: allow it.")

    # ---- first setup (the public download) ----

    def start_setup(self):
        if self.setup_process:
            return
        python = Path(sys.executable).with_name("python.exe")  # with a (hidden) console, which the tools it starts share
        try:
            self.setup_process = subprocess.Popen([str(python), "-I", str(SETUP), get_setting(read_lines(), "Game", "Iso"), str(BIN)], cwd=BIN,
                                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8",
                                                  errors="replace", creationflags=NO_WINDOW)
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"The setup could not start: {error}")
            return
        self.setup_lines, self.setup_last = queue.Queue(), ""
        threading.Thread(target=lambda out: [self.setup_lines.put(line.strip()) for line in out], args=(self.setup_process.stdout,), daemon=True).start()
        self.setup_bar = ttk.Progressbar(self.disc_status.master, maximum=100)
        self.setup_bar.pack(fill="x", pady=(self.px(10), 0))
        self.show_page("play")
        self.watch_setup()

    def watch_setup(self):
        while not self.setup_lines.empty():
            line = self.setup_lines.get()
            self.setup_last = line or self.setup_last
            if line.startswith("STEP "):
                _, percent, text = line.split(" ", 2)
                self.setup_bar.config(value=float(percent))
                self.disc_status.config(text=f"{text} ({percent}%). You can use your PC meanwhile.", fg=TEXT)
        if self.setup_process.poll() is None or not self.setup_lines.empty():
            self.after(300, self.watch_setup)
            return
        failed, self.setup_process = self.setup_process.returncode != 0, None
        self.setup_bar.destroy()
        self.check_disc()
        if failed:
            messagebox.showerror("Level Die Launcher", self.setup_last.removeprefix("FAILED ") + "\n\nPress Play to carry on from where it stopped.")

    def play(self):
        if SETUP.exists() and not GAME_CODE.exists():
            self.check_disc()
            if not self.disc_ok:
                self.show_page("play")
                self.choose_disc()
            if self.disc_ok:
                self.start_setup()
            return
        if game_running():
            messagebox.showinfo("Level Die Launcher", "The game is already running. Close it first, and settings apply from the next start.")
            return
        self.check_disc()
        if not self.disc_ok:
            self.show_page("play")
            self.choose_disc()
            if not self.disc_ok:
                return
        problem = self.online_problem()
        if problem:
            self.show_page("multiplayer")
            messagebox.showinfo("Level Die Launcher", problem)
            return
        if not self.save():
            return
        if self.settings.values.get("net_mode") == "host":
            self.show_invite()
        try:
            if Saves.back_up("at start"):
                Saves.prune("at start", KEEP_AUTO_BACKUPS)
        except OSError as error:
            if not messagebox.askyesno("Level Die Launcher", f"Could not back up the saves ({error}). Start the game anyway?"):
                return
        try:
            subprocess.Popen([str(EXE)], cwd=BIN)
        except OSError as error:
            messagebox.showerror("Level Die Launcher", f"Could not start the game: {error}")
            return
        self.destroy()

    def close(self):
        if self.setup_process:
            if not messagebox.askyesno("Level Die Launcher", "The game is still being set up. Stop for now? It carries on from there next time."):
                return
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(self.setup_process.pid)], creationflags=NO_WINDOW, capture_output=True)
        if self.settings.dirty() or self.mods.dirty() or self.controls.dirty():
            answer = messagebox.askyesnocancel("Level Die Launcher", "Save your changes before closing?")
            if answer is None or (answer and not self.save()):
                return
        self.destroy()


def enable_sharp_text():
    try:
        import ctypes
        ctypes.windll.shcore.SetProcessDpiAwareness(1)
        ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID("LevelDie.Launcher")  # its own icon on the taskbar, not Python's
    except (ImportError, AttributeError, OSError):
        pass


def main():
    enable_sharp_text()
    if not INI.exists() and EXE.exists():  # a fresh folder: the program writes its own defaults
        subprocess.run([str(EXE), "--write-settings"], cwd=BIN, timeout=60, creationflags=NO_WINDOW)
    if not INI.exists():
        root = tk.Tk()
        root.withdraw()
        messagebox.showerror("Level Die Launcher", f"{INI} was not found. The launcher has to stay in the folder that came with {EXE_NAME}.")
        return
    settings = Settings(json.loads(SCHEMA.read_text(encoding="utf-8")))
    Launcher(settings).mainloop()


if __name__ == "__main__":
    main()
