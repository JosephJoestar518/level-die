"""Puts together a finished game folder: the program, the launcher with its own Python, settings, nothing personal.

    python tools/package.py <build bin folder> <new folder> [--hd-pack <folder named SLUS-21503>] [--menu-art <folder>]
    python tools/package.py <build bin folder> <new folder> --setup <folder with clang++.exe>      the public download

--setup: for a program built with GODHAND_GAME_DLL=ON, which has no game code in it. The folder then also holds the setup
that makes game.dll on the player's PC from their own disc image, with the compiler it needs.

Never copied: a disc image, anything taken from one (game_data), saves, save states, logs, your settings or your controls.
The folder is for your own use: the program in it was made from your disc (README: Do not share what you build).
"""
import argparse
import compileall
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ART = ROOT / "build" / "menu_art"
PROGRAM = ["Level Die.exe", "Level Die Launcher.exe", "pcsx2gs.dll", "SDL3.dll"]
NOT_NEEDED = {"test", "idlelib", "ensurepip", "turtledemo", "site-packages", "lib2to3", "pydoc_data", "__pycache__", "unittest", "venv"}
NEVER = re.compile(r"\.(iso|ps2|state|log|elf|dmp)$|^SLUS_\d|(^|[\\/])(memcards|states|logs|game_data|mc[01])([\\/]|$)", re.I)


def copy_python(to):
    """The Python this script runs with: the interpreter, its library and Tk, about 40 MB."""
    base = Path(sys.base_prefix)
    to.mkdir(parents=True)
    for pattern in ("pythonw.exe", "python.exe", "python3*.dll", "vcruntime*.dll", "LICENSE*"):
        for file in base.glob(pattern):
            shutil.copy2(file, to)
    shutil.copytree(base / "DLLs", to / "DLLs", ignore=shutil.ignore_patterns("*test*", "*.ico", "*.cat"))
    shutil.copytree(base / "Lib", to / "Lib", ignore=lambda _, names: [n for n in names if n in NOT_NEEDED])
    shutil.copytree(base / "tcl", to / "tcl", ignore=shutil.ignore_patterns("demos", "*.lib", "tzdata", "msgs"))


def copy_setup(bin_folder, clang, to):
    """The recompiler, Clang and its linker, and the scripts and headers of tools/gamekit."""
    tools = to / "bin"
    tools.mkdir(parents=True)
    build = bin_folder.parent
    for file in (build / "runtime/ps2xRecomp/ps2_recomp.exe", build / "runtime/ps2xTest/vu1_recomp.exe", clang / "clang++.exe", clang / "lld-link.exe"):
        shutil.copy2(file, tools)
    headers = next((clang.parent / "lib" / "clang").glob("*/include"))
    shutil.copytree(headers, to / "lib" / "clang" / headers.parent.name / "include",
                    ignore=shutil.ignore_patterns("cuda*", "openmp*", "ppc*", "llvm_*", "hlsl*", "opencl*", "arm*", "riscv*", "altivec*", "sanitizer", "fuzzer", "orc", "xray", "profile"))
    shutil.copytree(ROOT / "recomp", to / "recomp", ignore=shutil.ignore_patterns("*.profdata"))
    for name in ("snr2", "gamekit"):
        shutil.copytree(ROOT / "tools" / name, to / "tools" / name, ignore=shutil.ignore_patterns("__pycache__"))
    shutil.copy2(ROOT / "tools" / "vu1_images.py", to / "tools")
    for file in ("build.py", "extract_assets.py", "tools/gamekit/setup_game.py"):
        shutil.copy2(ROOT / file, to)
    subprocess.run([sys.executable, "-I", str(ROOT / "tools/gamekit/make_kit.py"), str(to / "kit")], check=True)


def hide_user_name(folder):
    """Debug paths in the programs name the folder they were built in, your Windows user name with it: blanked there."""
    name = Path.home().name
    if len(name) < 2:
        return
    for file in [*folder.glob("*.exe"), *folder.glob("*.dll"), *folder.glob("setup/bin/*_recomp.exe")]:
        data = file.read_bytes()
        for encoding in ("utf-8", "utf-16-le"):
            for slash in ("\\", "/"):
                pattern = re.compile(re.escape(f"Users{slash}{name}".encode(encoding)), re.I)
                data = pattern.sub(f"Users{slash}{'_' * len(name)}".encode(encoding), data)
        file.write_bytes(data)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("bin", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--hd-pack", type=Path)
    parser.add_argument("--menu-art", type=Path)
    parser.add_argument("--setup", type=Path)
    args = parser.parse_args()
    if args.out.exists() and any(args.out.iterdir()):
        sys.exit(f"{args.out} is not empty: choose a new folder")
    args.out.mkdir(parents=True, exist_ok=True)
    for name in PROGRAM:
        shutil.copy2(args.bin / name, args.out)
    shutil.copytree(args.bin / "resources", args.out / "resources")
    if (args.bin / "splash.png").exists():
        shutil.copy2(args.bin / "splash.png", args.out)
    shutil.copy2(ROOT / "tools" / "launcher" / "settings.json", args.out)
    for name in ("LICENSE",):
        shutil.copy2(ROOT / name, args.out)
    shutil.copytree(ROOT / "docs" / "licenses", args.out / "licenses")
    launcher = args.out / "launcher"
    launcher.mkdir()
    shutil.copy2(ROOT / "tools" / "launcher" / "launcher.py", launcher)
    for art in [ART / "level_die.ico", *ART.glob("launcher_logo_*.png")]:
        if art.exists():
            shutil.copy2(art, launcher)
    copy_python(launcher / "python")
    if args.setup:
        copy_setup(args.bin.resolve(), args.setup.resolve(), args.out / "setup")
    if args.menu_art:
        shutil.copytree(args.menu_art, args.out / "menu_textures")
    if args.hd_pack:
        shutil.copytree(args.hd_pack, args.out / "hd_pack" / "SLUS-21503")
    # The program writes its own defaults; the polished look on top of them is the preset the launcher starts on.
    subprocess.run([str(args.out / "Level Die.exe"), "--write-settings"], cwd=args.out, check=True, timeout=60)
    sys.path.insert(0, str(ROOT / "tools" / "launcher"))
    import json
    import launcher as code
    ini = args.out / "leveldie.ini"
    lines = ini.read_text(encoding="utf-8").splitlines()
    settings = {i["id"]: i for page in json.loads((ROOT / "tools/launcher/settings.json").read_text(encoding="utf-8"))["pages"] for i in page["items"]}
    preset = next(o for o in settings["native_preset"]["options"] if o["value"] == "polished")
    values = {"native_preset": "polished", **preset["items"], "hd_pack": "1" if args.hd_pack else "0", "effects_60": "1"}
    for item, value in values.items():
        code.set_setting(lines, settings[item].get("section", "Runtime"), settings[item]["key"], value)
    code.set_setting(lines, "Runtime", "PS2X_VSYNC", "1")
    if args.hd_pack:
        code.set_setting(lines, "Runtime", "PS2X_PCSX2_TEXTURE_DIR", "hd_pack\\SLUS-21503")
    ini.write_text("\n".join(lines) + "\n", encoding="utf-8")
    (args.out / "READ ME.txt").write_text(
        "LEVEL DIE\n\nStart \"Level Die Launcher.exe\" (settings, mods, saves) or \"Level Die.exe\" (straight into the game).\n"
        "The first time, it asks for the disc image (.iso) of your own copy: the USA version, serial SLUS-21503.\n"
        + ("Before the first game it builds the game from that disc on your PC: press Play in the launcher and leave it to work. It happens once.\n"
           "Windows may say it does not know the program, because it is not signed. Do not share the game.dll it makes: that is the game's own code.\n"
           if args.setup else "") +
        "No game files are included. In the game, F1 opens the settings (Select + Start on a controller).\n\n"
        "An independent, non-commercial project, not affiliated with the game's developer or publisher.\n", encoding="utf-8", newline="\r\n")
    compileall.compile_dir(launcher, quiet=2, stripdir=args.out)  # without this PC's folders in the compiled files
    hide_user_name(args.out)
    wrong = [str(p.relative_to(args.out)) for p in args.out.rglob("*") if p.is_file() and NEVER.search(str(p.relative_to(args.out)))]
    size = sum(p.stat().st_size for p in args.out.rglob("*") if p.is_file())
    print(f"{args.out}: {size / 1e6:.0f} MB" + (f"\nMUST NOT BE THERE: {wrong}" if wrong else ", no disc image, game data, saves or logs"))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
