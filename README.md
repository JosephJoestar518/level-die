# Level Die

> **Disclaimer.** Level Die is an independent, non-commercial, open-source recompilation project. It is not affiliated with,
> endorsed by or connected to the game's original developer or publisher, or to Sony. All trademarks belong to their owners and are
> named here only to say which disc the program works with. **No game code, sound or other game data is included. You must supply
> your own legally obtained copy of the game.**

**[Download Level Die for Windows](https://github.com/JosephJoestar518/level-die/releases/latest)** (you need the disc image of your own copy)

![A brawl in a burning street](docs/media/fight.jpg)

Level Die turns the code on your own PlayStation 2 disc (the USA version, serial **SLUS-21503**) into a native Windows game, with a
renderer of its own. It is not an emulator: the game's own logic runs as compiled PC code.

## Features

**Highlights:** up to 120 frames a second, a new renderer, widescreen, a 25-fight Boss Rush, a second player, playable character skins,
cheats, mods, and a full settings menu in the game.

### Picture
- **A renderer made for this game.** It draws the game's own models on your graphics card, at up to 5x the PS2's resolution or exactly
  your window's size.
- **120 frames a second** from the game's 60 updates, with real in-between frames. 60 and the original 30 are there too.
- **Full speed first:** when a fight is too much for the card, the picture goes to an even 60 for a few seconds, so the game does not slow down.
- **Widescreen**, 16:9 and 21:9: more of the world at normal proportions. The HUD can sit at the screen's edges, in a 16:9 box, or where the PS2 had it.
- **Camera distance:** up to 40% farther back.
- **Effects:** bloom, richer colors, sharpening, shadows, ambient shading (SSAO), vignette, debanding, motion blur, outlines and HDR blending
  with exposure. They change while you play.
- **Smooth edges and sharp floors:** MSAA up to 8x, FXAA, mipmaps, trilinear and 16x anisotropic filtering.
- **Presets:** Polished, Original, Clean, Remaster, and High quality at 60.
- **HD texture packs**, in the PCSX2 format. A texture you change shows up while the game runs.
- **A second renderer for compatibility**, based on PCSX2: up to 8x resolution, TV and CRT looks, and brightness, contrast, saturation and gamma.

### Game modes
- **Boss Rush** on the title menu: 25 fights in a row, full health in each, with their own music, a shop stop before the first, retries, and
  the ending. The list is a text file you can change. [More](docs/BOSS_RUSH.md)
- **Two players on one PC:** a second Gene with every move. Revive each other, turn friendly fire on, and knock enemies into your partner.
- **Showdown:** a two-player game ends with the two Genes fighting each other, first to two rounds.
- **Online play** (experimental): one player hosts and sends an invite, the other pastes it. [More](docs/CO_OP.md)

### Characters
- **Play as** Azel, Shannon, the Great Sensei or Elvis, with Gene's moves, and with their own voice if you like. The second player can choose too.
- **Swap every enemy** for the big Evil Stooge, Elvis, Azel or the Great Sensei. All fat guy mode is real.
- **Eight costumes** for Gene, without changing your save.
- **Golden Gene.**

### Playing
- **Dash with one button:** click the left stick, or press F.
- **D-pad combo sets:** switch Gene's combo in the middle of a fight.
- **Keyboard, mouse and controllers**, all rebindable. Button prompts match what you hold, in the minigames too.
- **Enemies stay solid** near the camera, if you want.
- **Quick saves**, and pausing while the menu is open.
- **Straight to the title**, with its music. The opening logos are a switch away.

### Cheats
Infinite health, gold, roulette orbs and tension; higher tension limit; Double God Hand; every technique; every God Reel move; six technique
slots from the start; the difficulty held at Die; knockouts in one or two hits; double money; and Boss Rush unlocked.

### Launcher, menus and mods
- **The same settings in the launcher and in the game** (F1, or Select + Start), each with a description.
- **Saves:** see them, back them up and restore them.
- **Profiles**, each with its own settings and saves.
- **Mods:** patches, texture packs, and Lua scripts that run in a sandbox and cannot touch your files.
- **Crash reports** and logs to attach to an issue, an FPS counter (F3), and full screen on F11.

### Sound and speed
- **PS2 reverb**, on or off, and a fix that keeps the music's left and right in step.
- **60 frames without the usual bugs:** launches, juggles, enemy speed and effects keep their original timing.
- **3D on its own thread**, drawing one frame ahead, and a processor that rests while it waits.

| | |
|---|---|
| ![An explosion in the street](docs/media/fire.jpg) | ![Five bosses at once in the Boss Rush](docs/media/boss_rush.jpg) |
| ![A scene at the gate](docs/media/scene.jpg) | ![The in-game settings](docs/media/menu.jpg) |

<sub>Taken in Level Die. The game's art belongs to its owners and is shown only to describe the program. Some textures are from an HD
texture pack, which is not included.</sub>

## Play

You need 64-bit Windows 10 or 11, a processor with AVX2 (most since 2013), 6 GB of free space during the setup, and the disc image
(`.iso`) of your own copy. Nothing else has to be installed.

1. Download the zip from [**Releases**](https://github.com/JosephJoestar518/level-die/releases/latest) and unpack it to a folder with a short path, such as `C:\Games\LevelDie`.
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
- Fixed: clothes that vanished, flickering effects, wavy blur in cutscenes, lines over flashbacks and movies, and missing 3D pieces.

**Sound, speed and stability**
- Fixed: music and voices cutting out, music channels drifting apart, freezes when reading the disc, a freeze at a boss, a crash while saving
  after half an hour, and crashes on closing.
- Cutscenes that ran at 4 frames a second now run at full speed.
- The 3D code made much faster, and checked against the exact version over millions of runs.

**The game modes and menus**
- Boss Rush: the list of fights, the jump between arenas, the music, retrying, and the ending.
- A second player, with reviving, friendly fire, a final versus fight, and online play.
- New settings screens in the launcher and the game, saves with backups, profiles, mods, and logs.

**Making it shareable**
- The program separated from the game's code, so the download has none of it.
- A setup that builds that code from your own disc, with nothing to install first.

The full history is in [CHANGELOG.md](CHANGELOG.md).

**Not tested much yet:** the two-player modes (mostly by automatic tests), online play between two real PCs, and graphics cards other than the one it was made on (an RTX 2080 laptop).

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
