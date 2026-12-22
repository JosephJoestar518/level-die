"""Compiles the player's converted game code into game.dll with Clang alone (no Visual Studio, no Windows SDK).

    python -I tools/gamekit/build_game.py --kit <kit> --clang <folder with clang++ and lld-link> --work <folder>
        --generated <folder> --modules <folder> --out game.dll [--jobs N]

A stopped build carries on where it was: finished pieces are kept in the work folder.
"""
import argparse
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

FLAGS = ("--target=x86_64-pc-windows-msvc -std=c++20 -O2 -mavx2 -w -ffreestanding -nostdlibinc -nostdinc++ -fno-rtti "
         "-fexceptions -fcxx-exceptions -ffp-contract=off -fwrapv -fno-strict-aliasing -fno-threadsafe-statics -DLD_GAME_KIT").split()
BATCH = 400_000  # bytes of source compiled in one go: the headers are read once per batch
SLOT = re.compile(r"g_ps2RecompiledFunctionTable\[(\d+)\] = ([\w:]+);")
LOW = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0) | getattr(subprocess, "CREATE_NO_WINDOW", 0)


def write(path, text):
    """Only when it changed, so finished pieces stay finished."""
    if not path.is_file() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8", newline="\n")
    return path


def batches(files):
    group, size = [], 0
    for f in sorted(files, key=lambda f: (-f.stat().st_size, f.name)):
        if group and size + f.stat().st_size > BATCH:
            yield group
            group, size = [], 0
        group.append(f)
        size += f.stat().st_size
    if group:
        yield group


def table(register):
    text = register.read_text(encoding="utf-8")
    number = {n: int(re.search(rf"FunctionTable{n} = (\w+?)u;", text).group(1), 0) for n in ("Base", "End", "SlotCount")}
    runs = []
    for slot, name in SLOT.findall(text):
        slot = int(slot)
        if runs and runs[-1][2] == name and runs[-1][0] + runs[-1][1] == slot:
            runs[-1][1] += 1
        else:
            runs.append([slot, 1, name])
    return number, runs


def sources(args, work):
    out = []
    functions = [f for f in args.generated.glob("*.cpp") if f.name != "register_functions.cpp"]
    for i, group in enumerate(batches(functions)):
        out.append(write(work / f"game_{i:04}.cpp", "".join(f'#include "{f.as_posix()}"\n' for f in group)))
    packs = sorted(args.modules.glob("*/*_pack.cpp"))
    for pack in packs:
        for i, group in enumerate(batches([f for f in pack.parent.glob("*.cpp") if f != pack])):
            out.append(write(work / f"module_{pack.parent.name}_{i}.cpp", "".join(f'#include "{f.as_posix()}"\n' for f in group)))
        out.append(write(work / f"pack_{pack.parent.name}.cpp", f'#include "{pack.as_posix()}"\n'))
    for f in args.generated.glob("vu1/*.cpp"):
        out.append(write(work / f"unit_{f.name}", f'#include "{f.as_posix()}"\n'))
    number, runs = table(args.generated / "register_functions.cpp")
    names = [f"kModulePack_{p.parent.name}" for p in packs]
    out.append(write(work / "table.cpp", '#include "ps2_runtime.h"\n#include "ps2_recompiled_functions.h"\n#include "ps2_recompiled_stubs.h"\n'
        '#include "godhand/module_registry.h"\nvoid registerGeneratedVu1Programs();\nnamespace godhand\n{\n' + "".join(f"extern const ModulePack {n};\n" for n in names) + "}\n"
        "static const LdRun kRuns[] = {\n" + "".join(f"{{{a}u, {n}u, {f}}},\n" for a, n, f in runs) + "};\n"
        "static const void *const kModules[] = {" + ", ".join(f"&godhand::{n}" for n in names) + "};\n"
        f"extern const LdGame g_game = {{LD_GAME_ABI, sizeof(R5900Context), {number['Base']}u, {number['End']}u, "
        f"{number['SlotCount']}u, {len(runs)}u, kRuns, kModules, {len(names)}u, registerGeneratedVu1Programs}};\n"))
    out.append(args.kit / "support.cpp")
    return out


def main():
    p = argparse.ArgumentParser()
    for name in ("kit", "clang", "work", "generated", "modules", "out"):
        p.add_argument("--" + name, type=lambda v: Path(v).resolve(), required=True)
    p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 2))
    args = p.parse_args()
    work = args.work
    work.mkdir(parents=True, exist_ok=True)
    start = time.time()
    todo = sorted(sources(args, work), key=lambda f: -sum(Path(n).stat().st_size for n in re.findall(r'#include "(\w:[^"]+)"', f.read_text(encoding="utf-8"))))
    clang = [str(args.clang / "clang++.exe"), *FLAGS, f"-I{args.kit / 'include'}", f"-I{args.generated}"]

    def compile_one(source):
        done = work / (source.stem + ".obj")
        if done.is_file() and done.stat().st_mtime > source.stat().st_mtime:
            return None
        part = done.with_suffix(".part")
        r = subprocess.run([*clang, "-c", str(source), "-o", str(part)], capture_output=True, text=True, creationflags=LOW)
        if r.returncode:
            return f"{source.name}: {r.stderr[:3000]}"
        part.replace(done)
        return None

    with ThreadPoolExecutor(args.jobs) as pool:
        for n, job in enumerate(as_completed([pool.submit(compile_one, s) for s in todo]), 1):
            if job.result():
                pool.shutdown(cancel_futures=True)
                print(job.result())
                return 1
            print(f"PROGRESS {n} {len(todo)} {time.time() - start:.0f}", flush=True)
    objects = write(work / "objects.rsp", "".join(f'"{work / (s.stem + ".obj")}"\n' for s in todo))
    part = args.out.with_suffix(".part")
    r = subprocess.run([str(args.clang / "lld-link.exe"), "/dll", "/noentry", "/nodefaultlib", "/opt:ref", "/implib:" + str(work / "game.lib"),
                        f"/out:{part}", f"@{objects}"], capture_output=True, text=True, creationflags=LOW)
    if r.returncode:
        print(r.stderr[:4000])
        return 1
    part.replace(args.out)
    print(f"DONE {args.out} {args.out.stat().st_size / 1e6:.0f} MB in {time.time() - start:.0f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
