# Level Die

> **Disclaimer.** Level Die is an independent, non-commercial, open-source recompilation project. It is not affiliated with,
> endorsed by or connected to the game's original developer or publisher, or to Sony. All trademarks belong to their owners and are
> named here only to say which disc the program works with. **No game code, art, sound or other game data is included. You must supply
> your own legally obtained copy of the game.**

A program that turns the code on your own PlayStation 2 disc (the USA version, serial **SLUS-21503**) into a native Windows program,
with a renderer of its own. It is not an emulator: the game's own logic runs as compiled PC code.

## What it adds

- **A native renderer**: the picture is drawn on your graphics card from the game's own models, at up to 120 frames a second and
  at your screen's resolution, with anti-aliasing, sharp textures, shadows, soft shading and bloom, each one a setting.
- **A launcher and an in-game menu** (F1, or Select + Start) with the same settings. Most of them change while you play.
- **Widescreen**, 16:9 and 21:9, with the on-screen display kept at the edges.
- **Boss Rush**: every boss in a row, from the title menu. See [docs/BOSS_RUSH.md](docs/BOSS_RUSH.md).
- **Two players**, on one PC or online. See [docs/CO_OP.md](docs/CO_OP.md).
- **Keyboard, mouse and controllers**, all rebindable, with button prompts that match what you use.
- **Mods**: patches, texture packs and Lua scripts.

## Set it up

You need Windows 10 or 11, [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) with "Desktop development with
C++", Python 3.10 or newer, and the disc image (`.iso`) of your own copy.

```powershell
python -I extract_assets.py "D:\path\to\your disc.iso"
```

It checks the image (SHA-256, see [DISC_HASHES.md](DISC_HASHES.md)), fetches the few libraries the build needs, turns its code into C++ on your PC and compiles that. Expect
half an hour or more the first time. Then start **`Level-Die-Launcher.cmd`**, or `build\port\bin\Level Die.exe`.

The program needs the disc image to play as well: it asks for it the first time and remembers where it is. The file is only read.

**Do not share what you build.** `generated/`, `generated_modules/` and the program made from them contain the game's own code,
translated. They are for your own use. Git ignores them.

## Playing

| Key | What it does |
|-----|--------------|
| F1 or F2, Select + Start | Settings, controls, mods, saves |
| F3 | Frame rate |
| F5 / F9 | Quick save / load |
| F11 | Full screen |

Default keys: move W A S D, attack K, action L, combo J, cancel I, dodge with the right stick, special 3, turn Q, reel E.
Your saves are in `memcards` beside the program.

## Problems

| Problem | What to do |
|---------|------------|
| "This file is not the right disc" | It is another version of the game. Compare it with [DISC_HASHES.md](DISC_HASHES.md). |
| Black screen on the very first start | The graphics are being prepared for your card. Later starts are quick. |
| Fights slow down | Graphics page: choose the preset **Clean** or **Original**. |
| Online: stuck on "Looking for the host" | Check the address, the port and both firewalls. |
| It crashed | Look in `logs` beside the program. Please attach that file to a report. |

## For developers

- `python -I tools/audit_repo.py` checks that git holds only source, build scripts and documentation. Turn on the same check for
  every commit with `git config core.hooksPath tools/hooks`.
- HD textures and pictures live outside the project: see [hd_pack/README.md](hd_pack/README.md).
- `GODHAND_*` and `PS2X_*` names in the code are internal switches kept from earlier versions.

### Faster 3D (for developers)

Some 3D effects run on the PS2's VU1 coprocessor. For full speed they are compiled ahead of time:

1. Play with `PS2X_VU1_CAPTURE=<folder>` set. Programs that are still missing are also saved to
   `build\port\bin\logs\vu1_missing\`: copy those `vu1_*.bin` files into the same folder.
2. Build the tool: `python -I build.py configure -DGODHAND_BUILD_TOOLS=ON`, then `python -I build.py build vu1_recomp`.
3. Run `build\port\runtime\ps2xTest\vu1_recomp.exe <folder> generated\vu1`, then `python -I build.py build`.
4. Optional, about 8% faster: configure with `-DGODHAND_VU1_PGO=generate`, build, play or run a fight with `LLVM_PROFILE_FILE=<file>.profraw` set (the counters are written after `GODHAND_PGO_DUMP_SECONDS`, default 150), merge with `llvm-profdata merge -o <file>.profdata <file>.profraw`, then configure with `-DGODHAND_VU1_PGO=<file>.profdata` and build. Repeat this after regenerating the code, because an old profile no longer matches it.

### How it works

- The main program (`SLUS_215.03`) is recompiled to C++ with [PS2Recomp](https://github.com/ran-j/PS2Recomp).
  Function boundaries come from the [god-hand-decomp](https://github.com/LucasPicoli/god-hand-decomp) symbol list.
- The game loads 81 code overlays (rooms, events, memory card) while you play. `tools/snr2` relocates and recompiles
  each one, and `src/godhand` installs the right one when the game loads it.
- The PS2 hardware (graphics, sound, I/O processor) is reimplemented in `runtime/`. Every game-specific fix is
  commented where it is made.
- What changed and when: [CHANGELOG.md](CHANGELOG.md).

---

## Credits and legal

- [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors: the recompiler and runtime.
- [LightVelox](https://github.com/LightVelox): the [sotc-port runtime fork](https://github.com/LightVelox/PS2Recomp) and
  [Shadow of the Colossus port](https://github.com/LightVelox/sotc-vibe-pc).
- [thiagordsfx](https://github.com/thiagordsfx): the [Urban Reign port](https://github.com/thiagordsfx/urban-reign-recomp),
  whose runtime, VU1 compiler, sound and PCSX2 graphics bridge this port builds on.
- [PCSX2](https://github.com/PCSX2/pcsx2): graphics code in `thirdparty/`.
- [Ace Combat 5 static recompilation](https://github.com/sal063/Ace-Combat-5-Static-recompilation): the movie decoder
  (Apache-2.0).
- [LucasPicoli/god-hand-decomp](https://github.com/LucasPicoli/god-hand-decomp): function names and boundaries.
- This port: built with AI assistance (Claude Code by Anthropic, with OpenAI Codex), directed and play-tested by
  LasVola (October 2026).

The code here is GPL-3.0 ([LICENSE](LICENSE)), like PS2Recomp. Third-party licenses are in `docs/licenses/` and the
`thirdparty/` folders. **No game data is included.** God Hand is a trademark of Capcom. This project is not affiliated with Capcom or Clover Studio.
