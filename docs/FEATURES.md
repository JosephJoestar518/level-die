# Everything in Level Die

[Back to the main page](../README.md)

**Highlights:** up to 120 frames a second, a new renderer, widescreen, a 25-fight Boss Rush, a second player, playable character skins,
cheats, mods, and a full settings menu in the game.

## Picture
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

## Game modes
- **Boss Rush** on the title menu: 25 fights in a row, full health in each, with their own music, a shop stop before the first, retries, and
  the ending. The list is a text file you can change. [More](BOSS_RUSH.md)
- **Two players on one PC:** a second Gene with every move. Revive each other, turn friendly fire on, and knock enemies into your partner.
- **Showdown:** a two-player game ends with the two Genes fighting each other, first to two rounds.
- **Online play** (experimental): one player hosts and sends an invite, the other pastes it. [More](CO_OP.md)

## Characters
- **Play as** Azel, Shannon, the Great Sensei or Elvis, with Gene's moves, and with their own voice if you like. The second player can choose too.
- **Swap every enemy** for the big Evil Stooge, Elvis, Azel or the Great Sensei. All fat guy mode is real.
- **Eight costumes** for Gene, without changing your save.
- **Golden Gene.**

## Playing
- **Dash with one button:** click the left stick, or press F.
- **D-pad combo sets:** switch Gene's combo in the middle of a fight.
- **Keyboard, mouse and controllers**, all rebindable. Button prompts match what you hold, in the minigames too.
- **Enemies stay solid** near the camera, if you want.
- **Quick saves**, and pausing while the menu is open.
- **Straight to the title**, with its music. The opening logos are a switch away.

**Default keys:** move W A S D, attack K, action L, combo J, cancel I, dodge with the right stick, special 3, turn Q, reel E. Your saves are in
`memcards` beside the program.

## Cheats
Infinite health, gold, roulette orbs and tension; higher tension limit; Double God Hand; every technique; every God Reel move; six technique
slots from the start; the difficulty held at Die; knockouts in one or two hits; double money; and Boss Rush unlocked.

## Launcher, menus and mods
- **The same settings in the launcher and in the game** (F1, or Select + Start), each with a description.
- **Saves:** see them, back them up and restore them.
- **Profiles**, each with its own settings and saves.
- **Mods:** patches, texture packs, and Lua scripts that run in a sandbox and cannot touch your files.
- **Crash reports** and logs to attach to an issue, an FPS counter (F3), and full screen on F11.

## Sound and speed
- **PS2 reverb**, on or off, and a fix that keeps the music's left and right in step.
- **60 frames without the usual bugs:** launches, juggles, enemy speed and effects keep their original timing.
- **3D on its own thread**, drawing one frame ahead, and a processor that rests while it waits.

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

The full history is in [CHANGELOG.md](../CHANGELOG.md).

**Not tested much yet:** the two-player modes (mostly by automatic tests), online play between two real PCs, and graphics cards other than the one it was made on (an RTX 2080 laptop).
