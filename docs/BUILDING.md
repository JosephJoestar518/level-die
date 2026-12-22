# Building Level Die

[Back to the main page](../README.md)

## Build it yourself

For developers, with [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) ("Desktop development with C++") and
Python 3.10 or newer:

```powershell
python -I extract_assets.py "D:\path\to\your disc.iso"
```

It checks the image, fetches the few libraries the build needs, turns the game's code into C++ and compiles everything: half an hour or
more the first time. Then start **`Level-Die-Launcher.cmd`**, or `build\port\bin\Level Die.exe`. `generated/`, `generated_modules/` and
the program made from them contain the game's code: they are for your own use, and git ignores them.

To make the download itself (no game code): configure with `-DGODHAND_GAME_DLL=ON`, build, then `tools/package.py --setup`.

## Working on it

- `python -I tools/audit_repo.py` checks that git holds only source, build scripts and documentation. Turn on the same check for
  every commit with `git config core.hooksPath tools/hooks`.
- HD textures and pictures live outside the project: see [hd_pack/README.md](../hd_pack/README.md).
- `GODHAND_*` and `PS2X_*` names in the code are internal switches kept from earlier versions.

## Faster 3D

Some 3D effects run on the PS2's VU1 coprocessor. For full speed they are compiled ahead of time:

1. Play with `PS2X_VU1_CAPTURE=<folder>` set. Programs that are still missing are also saved to
   `build\port\bin\logs\vu1_missing\`: copy those `vu1_*.bin` files into the same folder.
2. Build the tool: `python -I build.py configure -DGODHAND_BUILD_TOOLS=ON`, then `python -I build.py build vu1_recomp`.
3. Run `build\port\runtime\ps2xTest\vu1_recomp.exe <folder> generated\vu1`, then `python -I build.py build`.
4. Optional, about 8% faster: configure with `-DGODHAND_VU1_PGO=generate`, build, play or run a fight with `LLVM_PROFILE_FILE=<file>.profraw` set (the counters are written after `GODHAND_PGO_DUMP_SECONDS`, default 150), merge with `llvm-profdata merge -o <file>.profdata <file>.profraw`, then configure with `-DGODHAND_VU1_PGO=<file>.profdata` and build. Repeat this after regenerating the code, because an old profile no longer matches it.

## How it works

- The main program (`SLUS_215.03`) is recompiled to C++ with [PS2Recomp](https://github.com/ran-j/PS2Recomp).
  Function boundaries come from the [god-hand-decomp](https://github.com/LucasPicoli/god-hand-decomp) symbol list.
- The game loads 81 code overlays (rooms, events, memory card) while you play. `tools/snr2` relocates and recompiles
  each one, and `src/godhand` installs the right one when the game loads it.
- The PS2 hardware (graphics, sound, I/O processor) is reimplemented in `runtime/`. Every game-specific fix is
  commented where it is made.
- What changed and when: [CHANGELOG.md](../CHANGELOG.md).
