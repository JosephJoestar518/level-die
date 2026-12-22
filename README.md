![Level Die Recomp](docs/media/banner.png)

# Level Die

**A PS2 brawler, rebuilt as a native Windows game.** Not an emulator. Bring your own disc image (USA, **SLUS-21503**).

### [Download for Windows](https://github.com/JosephJoestar518/level-die/releases/latest)

<sub>Independent, non-commercial, open-source recompilation project, not affiliated with the game's developer or publisher, or with Sony.
**No game code or data is included: you must supply your own legally obtained copy of the game.**</sub>

![21:9 widescreen](docs/media/widescreen.png)

| ![The PS2 look next to Level Die](docs/media/compare.png) | ![Two players in the same street](docs/media/two_players.png) |
|---|---|
| ![Azel, Shannon, the Great Sensei and Elvis as the player](docs/media/characters.png) | ![Karate gi, leopard and golden costumes](docs/media/costumes.png) |
| ![Boss Rush: fighting Elvis](docs/media/boss_rush.png) | ![Boss Rush: five bosses at once](docs/media/five_bosses.png) |
| ![Boss Rush: the last fight, two against one](docs/media/last_fight.png) | ![Every enemy is the big one](docs/media/big_enemies.png) |
| ![The settings inside the game](docs/media/menu.png) | ![The cheats page](docs/media/cheats.png) |

<sub>All taken in Level Die. The game's art belongs to its owners. The HD texture pack in these pictures is not included.</sub>

## Features

- **Up to 120 frames a second**, with a new renderer, widescreen, effects and HD texture pack support
- **Boss Rush:** 25 fights in a row
- **Two players** on one PC, and online play (experimental)
- **Play as** Azel, Shannon, the Great Sensei or Elvis, plus eight costumes
- **Cheats, mods, quick saves, profiles** and rebindable controls
- **All settings in the game**, on F1

**[See everything](docs/FEATURES.md)**, with the list of all that was done.

## Play

1. [Download the zip](https://github.com/JosephJoestar518/level-die/releases/latest) and unpack it to a short path, such as `C:\Games\LevelDie`.
2. Open **Level Die Launcher**, press **Play** and choose your disc image.
3. The first time, it builds the game from your disc on your PC. This takes 10 minutes or more, once.

You need 64-bit Windows 10 or 11, a processor with AVX2 (most since 2013) and 6 GB free. Windows may warn you about an unknown
program, because it is not signed. **Do not share the `game.dll` it makes**: that is the game's own code, translated.

| Key | |
|---|---|
| **F1**, or Select + Start | Settings |
| **F5** / **F9** | Quick save / load |
| **F3** / **F11** | Frame rate / full screen |

<details>
<summary><b>Something wrong?</b></summary>

| Problem | What to do |
|---|---|
| "This file is not the right disc" | It is another version of the game. Compare it with [DISC_HASHES.md](DISC_HASHES.md). |
| Black screen on the very first start | The graphics are being prepared for your card. Later starts are quick. |
| Fights slow down | Graphics page: choose the preset **Clean** or **Original**. |
| Online: stuck on "Looking for the host" | Check the address, the port and both firewalls. |
| It crashed | Attach the newest file in `logs` to a report. |

Not tested much yet: two-player with real people, online play between two PCs, and other graphics cards than an RTX 2080 laptop.

</details>

**Developers:** [build it yourself](docs/BUILDING.md) · [Boss Rush](docs/BOSS_RUSH.md) · [two players](docs/CO_OP.md) · [change history](CHANGELOG.md)

<details>
<summary><b>Credits and legal</b></summary>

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

</details>

<sub>Built on [God Hand Recompiled](https://github.com/LasVola/godhand-recomp) by LasVola. GPL-3.0.</sub>
