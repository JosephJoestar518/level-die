# Level Die

> **Disclaimer.** Level Die is an independent, non-commercial, open-source recompilation project. It is not affiliated with,
> endorsed by or connected to the game's original developer or publisher, or to Sony. All trademarks belong to their owners and are
> named here only to say which disc the program works with. **No game code, sound or other game data is included. You must supply
> your own legally obtained copy of the game.**

![A brawl in a burning street](docs/media/fight.jpg)

Level Die turns the code on your own PlayStation 2 disc (the USA version, serial **SLUS-21503**) into a native Windows game, with a
renderer of its own. It is not an emulator: the game's own logic runs as compiled PC code.

## Features

- **Up to 120 frames a second**, drawn on your graphics card from the game's own models at your screen's resolution. The game keeps
  its normal speed: when a fight is too much for the card, the picture goes to an even 60 instead of slowing the game down.
- **A nicer picture**: bloom, richer colors, sharper textures, soft shading, shadows, vignette and anti-aliasing. Each is a setting you
  can change while you play, or pick a preset, up to the original look.
- **Widescreen**, 16:9 and 21:9, with the health bars and radar at the edges of the screen.
- **Boss Rush**: 25 fights in a row from the title menu, full health in each, with their own music. [More](docs/BOSS_RUSH.md)
- **Two players**, on one PC or online (experimental). [More](docs/CO_OP.md)
- **A launcher and an in-game menu** (F1, or Select + Start) with the same settings, plus saves, backups and mods.
- **Keyboard, mouse and controllers**, all rebindable, with button prompts that match what you use.
- **Mods**: patches, HD texture packs and Lua scripts.
- **Straight to the title**, quick saves, and crash reports you can attach to an issue.

| | |
|---|---|
| ![An explosion in the street](docs/media/fire.jpg) | ![Five bosses at once in the Boss Rush](docs/media/boss_rush.jpg) |
| ![A scene at the gate](docs/media/scene.jpg) | ![The in-game settings](docs/media/menu.jpg) |

<sub>Taken in Level Die. The game's art belongs to its owners and is shown only to describe the program. Some textures are from an HD
texture pack, which is not included.</sub>

## Play

You need 64-bit Windows 10 or 11, a processor with AVX2 (most since 2013), 6 GB of free space during the setup, and the disc image
(`.iso`) of your own copy. Nothing else has to be installed.

1. Download the zip from **Releases** and unpack it to a folder with a short path, such as `C:\Games\LevelDie`.
2. Open **Level Die Launcher**, press **Play** and choose your disc image.
3. The first time, it builds the game from your disc on your own PC. **This takes a while** (10 minutes on a 6-core laptop, longer on slower PCs) and happens once. You can stop and carry on
   later.

Windows may say it does not know the program, because it is not signed.

The download has no game code in it. The setup checks your image (SHA-256, see [DISC_HASHES.md](DISC_HASHES.md)), turns its code into
C++ and compiles that into `game.dll` with the Clang compiler that comes in the folder. The disc image is only read, and is needed to
play too. **Do not share your `game.dll`**: it is the game's own code, translated.

## Everything that was done

This covers the whole project, including the [original port by LasVola](https://github.com/LasVola/godhand-recomp) that Level Die started from.

**The game on a PC**
- The main program (over 10,000 pieces of code) and 81 rooms, menus and events recompiled from PS2 code to PC code.
- The PS2's graphics, sound, controller, memory card and disc hardware replaced by PC versions, on top of the projects under Credits.
- The 3D unit's programs compiled ahead of time instead of interpreted.

**The picture**
- A renderer written for this game: it draws the models themselves and adds real in-between frames, 120 from the game's 60.
- 60 updates a second in a game made for fewer, with effects, animations and physics kept at their right speed.
- All effects in one pass, tested so the ones on by default do not slow the game down; the heavier ones are there but off.
- Clothes that vanished, flickering effects and drifting music found and fixed.

**The game modes and menus**
- Boss Rush: the list of fights, the jump between arenas, the music, retrying, and the ending.
- A second player, with reviving, friendly fire, a final versus fight, and online play.
- New settings screens in the launcher and the game, saves with backups, profiles, mods, and logs.

**Making it shareable**
- The program separated from the game's code, so the download has none of it.
- A setup that builds that code from your own disc, with nothing to install first.

The full history is in [CHANGELOG.md](CHANGELOG.md).

**Not tested much yet:** online play between two real PCs, and graphics cards other than the one it was made on (an RTX 2080 laptop).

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
- [God Hand Recompiled](https://github.com/LasVola/godhand-recomp) by LasVola (October 2026, GPL-3.0): the original PC port that Level Die
  is built on and continues.
- Both were made with AI assistance (Claude Code by Anthropic; the original also with OpenAI Codex).

The code here is GPL-3.0 ([LICENSE](LICENSE)), like PS2Recomp. Third-party licenses are in `docs/licenses/` and the
`thirdparty/` folders. **No game data is included.** God Hand is a trademark of Capcom. This project is not affiliated with Capcom or Clover Studio.
