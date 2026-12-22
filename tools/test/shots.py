"""Runs the game in a window for about a minute with scripted input and saves pictures of its window.

    python -I tools/test/shots.py --bin <folder with the exe> --out <folder> [--saves <memcards folder>] [--seconds 45]
        [--at 20,30,40] [--size 1280x720] [--pad "12:start:0.2,..."] [--menu "30:open,31:r1"] [--env NAME=VALUE ...]

The saves are copied first, so a run never changes them. The game is always windowed and never takes the focus.
"""
import argparse
import ctypes
import os
import shutil
import subprocess
import time
from ctypes import wintypes
from pathlib import Path

from PIL import Image

EXE = "Level Die.exe"
user, gdi = ctypes.windll.user32, ctypes.windll.gdi32
user.GetDC.restype = gdi.CreateCompatibleDC.restype = gdi.CreateCompatibleBitmap.restype = gdi.SelectObject.restype = ctypes.c_void_p
for call in (gdi.CreateCompatibleDC, gdi.DeleteDC, gdi.DeleteObject):
    call.argtypes = [ctypes.c_void_p]
gdi.CreateCompatibleBitmap.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
gdi.SelectObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
gdi.BitBlt.argtypes = [ctypes.c_void_p] + [ctypes.c_int] * 4 + [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_uint]
gdi.GetDIBits.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint]


def window_of(pid):
    found = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def each(hwnd, _):
        owner = wintypes.DWORD()
        user.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        name = ctypes.create_unicode_buffer(64)
        user.GetClassNameW(hwnd, name, 64)
        if owner.value == pid and user.IsWindowVisible(hwnd) and name.value.startswith("GLFW"):
            found.append(hwnd)
        return True

    user.EnumWindows(each, 0)
    return found[0] if found else None


def picture(hwnd):
    rect, corner = wintypes.RECT(), wintypes.POINT()
    user.GetClientRect(hwnd, ctypes.byref(rect))
    user.ClientToScreen(hwnd, ctypes.byref(corner))
    w, h = rect.right, rect.bottom
    screen = user.GetDC(None)
    memory = gdi.CreateCompatibleDC(screen)
    bitmap = gdi.CreateCompatibleBitmap(screen, w, h)
    gdi.SelectObject(memory, bitmap)
    gdi.BitBlt(memory, 0, 0, w, h, screen, corner.x, corner.y, 0x00CC0020)
    header = (ctypes.c_uint32 * 10)(40, w, ctypes.c_uint32(-h).value, 1 | 32 << 16, 0, 0, 0, 0, 0, 0)
    data = ctypes.create_string_buffer(w * h * 4)
    gdi.GetDIBits(memory, bitmap, 0, h, data, header, 0)
    gdi.DeleteObject(bitmap)
    gdi.DeleteDC(memory)
    user.ReleaseDC(None, ctypes.c_void_p(screen))
    return Image.frombuffer("RGB", (w, h), data, "raw", "BGRX", 0, 1)


def main():
    ctypes.windll.shcore.SetProcessDpiAwareness(2)
    p = argparse.ArgumentParser()
    p.add_argument("--bin", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--saves", default="")
    p.add_argument("--seconds", type=float, default=45)
    p.add_argument("--at", default="")
    p.add_argument("--size", default="1280x720")
    p.add_argument("--pad", default="")
    p.add_argument("--menu", default="")
    p.add_argument("--env", nargs="*", default=[])
    a = p.parse_args()
    if EXE.lower() in subprocess.run(["tasklist"], capture_output=True, text=True).stdout.lower():
        raise SystemExit("the game is already running: not starting another one")
    folder, out = Path(a.bin).resolve(), Path(a.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    cards = out / "mc"
    shutil.rmtree(cards, ignore_errors=True)
    source = Path(a.saves) if a.saves else folder / "memcards"
    shutil.copytree(source, cards) if source.is_dir() else cards.mkdir()
    env = dict(os.environ, GODHAND_MC_DIR=str(cards), GODHAND_CONTROLS_FILE=str(out / "controls.ini"), GODHAND_START_FULLSCREEN="0",
               GODHAND_SPLASH="0", GODHAND_ASK_DISC="0", PS2X_PAD_SCRIPT=a.pad, PS2X_MENU_SCRIPT=a.menu)
    env.update(e.split("=", 1) for e in a.env)
    with open(out / "run.log", "w") as log:
        game = subprocess.Popen([str(folder / EXE), "--window"], cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT)
    start, hwnd = time.time(), None
    try:
        while not hwnd and time.time() - start < 20 and game.poll() is None:
            time.sleep(0.2)
            hwnd = window_of(game.pid)
        if hwnd:
            width, height = map(int, a.size.split("x"))
            box = wintypes.RECT(0, 0, width, height)
            user.AdjustWindowRect(ctypes.byref(box), 0x00CF0000, False)
            user.SetWindowPos(hwnd, ctypes.c_void_p(-1), 30, 30, box.right - box.left, box.bottom - box.top, 0x0010)  # on top, not activated
        for at in [float(x) for x in a.at.split(",") if x]:
            time.sleep(max(0.0, at - (time.time() - start)))
            if game.poll() is not None or not hwnd:
                break
            picture(hwnd).save(out / f"s_{at:g}.png")
        while game.poll() is None and time.time() - start < a.seconds:
            time.sleep(0.2)
        early = game.poll()
        print("ran its full time" if early is None else f"ENDED EARLY with code {early}")
    finally:
        if game.poll() is None:
            if hwnd:
                user.PostMessageW(hwnd, 0x0010, 0, 0)
            try:
                game.wait(8)
            except subprocess.TimeoutExpired:
                game.kill()


main()
