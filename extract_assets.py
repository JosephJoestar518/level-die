"""Everything this project needs from the game, made on your own PC from your own disc image.

    python -I extract_assets.py "D:\\path\\to\\your disc.iso"      check the image, then generate and build
    python -I extract_assets.py --check "D:\\path\\to\\your.iso"   only check it

The repository holds no game code or data. This script checks that the image is the one version the project is made for
(SHA-256 of the whole file), then turns the program code on it into C++ (generated/, generated_modules/) and compiles
that. Both folders are ignored by git: they are made from your disc and are yours alone, so do not share them, nor a
program built from them.
"""
import argparse
import hashlib
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SIZE = 1_567_686_656
SHA256 = "268b8e284619bb9e07d5c522d7e7cfa14cb0498623d7fba04a97d18b63bc0a7c"


def problem_with(iso):
    if not iso.is_file():
        return f"no such file: {iso}"
    if iso.stat().st_size != SIZE:
        return f"wrong size ({iso.stat().st_size:,} bytes, expected {SIZE:,}): another version, or not a plain .iso"
    digest = hashlib.sha256()
    with open(iso, "rb") as f:
        while block := f.read(1 << 24):
            digest.update(block)
    if digest.hexdigest() != SHA256:
        return f"wrong SHA-256 ({digest.hexdigest()}, expected {SHA256})"
    return None


def main():
    parser = argparse.ArgumentParser(description="Check your disc image, then build the game from it.")
    parser.add_argument("iso", type=Path)
    parser.add_argument("--check", action="store_true", help="only check the image")
    args = parser.parse_args()
    print("checking the disc image (a minute on a slow drive)...", flush=True)
    problem = problem_with(args.iso)
    if problem:
        print(f"This disc image cannot be used: {problem}\nIt needs the USA version, serial SLUS-21503. See DISC_HASHES.md.")
        return 1
    print("the right disc.", flush=True)
    if args.check:
        return 0
    start = time.time()
    # The libraries the build needs (raylib, SDL, Dear ImGui, Lua, ...: fixed versions from their own pages) are fetched once.
    env = dict(os.environ, GODHAND_ALLOW_DOWNLOADS="1")
    code = subprocess.run([sys.executable, "-I", str(ROOT / "build.py"), "all", "--iso", str(args.iso.resolve())], cwd=ROOT, env=env).returncode
    print(f"{'done' if code == 0 else 'stopped with an error'} after {(time.time() - start) / 60:.0f} min"
          + (": build/port/bin/Level Die.exe" if code == 0 else ""))
    return code


if __name__ == "__main__":
    sys.exit(main())
