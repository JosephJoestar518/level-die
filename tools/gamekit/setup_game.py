"""The player's setup: checks their disc image, turns its program into C++ and compiles that into game.dll beside the
program. Nothing has to be installed: the tools and the compiler are in this folder.

    python -I setup_game.py <disc image> <game folder>

Prints "STEP <percent> <what>" lines for the launcher. The work folder is removed at the end; a stopped setup carries on.
"""
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent  # as packaged: build.py, extract_assets.py, tools, recomp, kit, bin
sys.path.insert(0, str(HERE))
import extract_assets

NEEDS = 6_000_000_000  # free bytes while it works
QUIET = getattr(subprocess, "CREATE_NO_WINDOW", 0) | getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)


def step(percent, text):
    print(f"STEP {percent:.0f} {text}", flush=True)


def stop(text):
    print(f"FAILED {text}", flush=True)
    return 1


def main():
    iso, game = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    began = time.time()
    if shutil.disk_usage(game).free < NEEDS:
        return stop(f"The setup needs {NEEDS / 1e9:.0f} GB of free space while it works.")
    step(0, "Checking your disc image")
    problem = extract_assets.problem_with(iso)
    if problem:
        return stop(f"This disc image cannot be used: {problem}.")

    # A copy of the scripts beside the game, so everything they write stays in one folder that goes away afterwards.
    work = game / "setup_work"
    work.mkdir(exist_ok=True)
    for name in ("build.py", "tools", "recomp"):
        source = HERE / name
        if source.is_dir():
            shutil.copytree(source, work / name, dirs_exist_ok=True, ignore=shutil.ignore_patterns("__pycache__"))
        else:
            shutil.copy2(source, work / name)
    env = dict(os.environ, GODHAND_ISO=str(iso), GODHAND_RECOMP=str(HERE / "bin" / "ps2_recomp.exe"), GODHAND_LOW_PRIORITY="1",
               PATH=f"{HERE / 'bin'}{os.pathsep}{game}{os.pathsep}{os.environ.get('PATH', '')}")
    log = open(work / "setup.log", "a", encoding="utf-8")

    def run(*cmd):
        return subprocess.run([str(c) for c in cmd], cwd=work, env=env, stdout=log, stderr=subprocess.STDOUT, creationflags=QUIET).returncode

    python = [sys.executable, "-I"]
    done = work / "converted.json"
    if not done.is_file():
        step(2, "Reading the game's program from your disc")
        if run(*python, work / "build.py", "generate"):
            return stop("The game's program could not be converted (setup_work\\setup.log).")
        step(8, "Reading the rooms and menus")
        if run(*python, work / "build.py", "snr2"):
            return stop("The rooms could not be converted (setup_work\\setup.log).")
        step(14, "Reading the 3D programs")
        images = work / "build" / "vu1_images"
        if run(*python, work / "tools" / "vu1_images.py", "make", work / "build" / "SLUS_215.03", images) \
                or run(HERE / "bin" / "vu1_recomp.exe", images, work / "generated" / "vu1"):
            return stop("The 3D programs could not be converted (setup_work\\setup.log).")
        done.write_text(json.dumps({"disc": extract_assets.SHA256}), encoding="utf-8")

    step(15, "Building the game")
    build = subprocess.Popen([*python, str(work / "tools" / "gamekit" / "build_game.py"), "--kit", str(HERE / "kit"), "--clang", str(HERE / "bin"),
                              "--work", str(work / "objects"), "--generated", str(work / "generated"), "--modules", str(work / "generated_modules"),
                              "--out", str(game / "game.dll")], cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             encoding="utf-8", errors="replace", creationflags=QUIET)
    for line in build.stdout:
        log.write(line)
        if line.startswith("PROGRESS "):
            finished, total, _ = (int(v) for v in line.split()[1:])
            step(15 + 84 * finished / total, f"Building the game: part {finished} of {total}")
    log.flush()
    if build.wait():
        return stop("The game could not be built (setup_work\\setup.log).")
    log.close()
    step(99, "Cleaning up")
    shutil.rmtree(work, ignore_errors=True)
    print(f"DONE {time.time() - began:.0f}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
