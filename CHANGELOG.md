# Changelog

Newest first. Each fix is commented in the code where it was made.

## December 21, 2026: Level Die

- **A download with no game code in it:** the program loads the game's code from `game.dll` (`GODHAND_GAME_DLL`, `src/godhand/game_library.cpp`), and a setup in the launcher makes that file from the player's own disc image with the Clang compiler in the folder (`tools/gamekit`). Nothing has to be installed.
- **New name**, with its own logo, icon and settings file (`leveldie.ini`; an older `godhand.ini` is taken over once).
- **Bring your own disc:** the program asks for your disc image, checks it and remembers it. `extract_assets.py` does the same for a build.
- **New in-game menu and launcher:** one screen with a page list, the same pages and look in both. Fixed on the way: the menu's effect
  sliders jumped from 0 to 100%, and a preset did not change the settings it names. The effects now change while you play.
- **Effects in one pass** instead of one each, softer ambient shading without grain, and two new ones: richer colors and a vignette.
- **Straight to the title** (Skip the opening logos), with its music.
- **Boss Rush:** every fight starts with full health, retries too (it used to keep what the save had), and a fight's own song plays.

## November 20, 2026

- **120 FPS slow motion, again, fixed:** since the game draws a frame ahead, a busy fight at 120 ran at about 65% speed (Game 78, Speed 133%) and the fallback to 60 did not see it: the fields slowed with the game, so each frame still took one field. The fallback now also checks the real-time rate every quarter second (from half a second after switching to 120): under 108 drawn frames a second, it goes to 60. Tested: the Stage 2 alley fight at 120 stayed at a normal-speed 60 for 51 of 54 seconds, the rest being the short tries of 120.
- **VU1 on two threads: measured, not built** (`docs/VU1_THREADS_PLAN.md`): every VU1 program in a frame loads vertex data the one before wrote, so the frame cannot be split. `PS2X_VU1_SPLIT_STUDY=1` is the measurement.

- **Crash reports:** a crash in normal play used to leave nothing (no log is kept unless LogFile is set). Now every run started on its own keeps its log in `logs/last_run.log` (the run before in `previous_run.log`; the console still shows it), and a crash writes `logs/crash_<time>.txt` (the exception, the module and function and source line it happened in, the stack, the room, the log's last 200 lines) and a minidump beside it, then says where in a message box. abort and std::terminate write one too. Runs whose output a script or the launcher already keeps are left as they were. Tested: a crash on purpose (`GODHAND_TEST_CRASH=<seconds>`) wrote both files and ended with exit code 6; a normal run wrote no report; a scripted run kept its own log; the Stage 2 alley at 60 read 59.9 frames/s. Launcher: "Crash reports" (`GODHAND_CRASH_REPORT`, on).

- **The owner's title menu words:** NEW GAME, LOAD GAME, OPTIONS and BOSS RUSH, drawn by the owner (`build/menu_art`), now show on the title row. `tools/menu_font/make_menu_texture.py` puts them into a copy of the title's word texture (each over the original word's box; BOSS RUSH in the unused GALLERY place) in `bin/menu_textures/`, which the PCSX2 renderer always loads, HD pack on or off. The game draws them itself, so they slide, grow, light up and fade as the row's words do; BOSS RUSH is a copy of the row word's own piece pointed at its place. Without that folder BOSS RUSH is still cut from the title art. The texture is made from the game's art and stays on the owner's PC. `tools/menu_font/build_font.py` also makes a font of the menu lettering from the HD pack (local use).

- **The game draws one frame ahead:** each frame the game waited about 7 ms for the VU thread to finish the whole last frame. Now it waits only for the frame before last, and the vsync is queued behind the drawing so the screen always shows a finished frame (a first try without that froze the picture). At 60 in the Stage 2 alley fight: 19 frames over 20 ms in 55 s instead of 27. Gameplay code and timing are untouched. Launcher: "Draw one frame ahead" (`GODHAND_FRAME_AHEAD`, on).

- **120 FPS no longer plays in slow motion:** 120 mode moves the game half as far per update, so it needs 120 updates a second. On the test laptop busy fights take about 16 ms per update (about 10 ms of it VU1 work, the same as at 60), so they ran at 60 updates, at half speed (the owner: "why is this 120 fps build running in slow motion?"). Earlier checks read only the overlay's "Screen 120" and missed it; "Game" is the number that counts. Now, when 3 of the last 8 drawn frames took two fields, the game switches to 60 at normal speed and tries 120 again after 3 s, waiting twice as long after each failed try (up to 30 s). Tested: the Stage 2 alley fight stays at a normal-speed 60, each try back failing within about a tenth of a second; a light scene went back to a real 120 (Game 120, Screen 120) and held it. Launcher: "Drop to 60 when 120 can't keep up" (`GODHAND_120_FALLBACK`, on). `PS2X_DRAW_STATS=1` also logs the overlay's line every second.

- **Every VU1 program, from the disc:** every VU1 microprogram the game has sits in the boot ELF, and none reads the status flags, so the fast VU1 flags hold for all of them, not only the scenes tested. `recomp/vu1_images.txt` lists each known VU1 code image as pieces of the ELF (offsets only, no game bytes). `python -I build.py vu1` learns new images the game saved in `logs/vu1_missing`, rebuilds all of them from the owner's disc and compiles them (one more than before: the boot screen's). `build.py all` runs it, and a new build folder gets clang-cl, AVX2 and the speed profile (`recomp/vu1.profdata`) by default, so a fresh checkout builds at full speed with one command (`GODHAND_VU1_FAST=0` leaves that out). `PS2X_VU1_VERIFY=obs` also prints runs and mismatches per image. Verify: the whole Boss Rush (25 fights) 0 mismatches in 3.4 million runs; the Stage 2 alley showed a few hundred last-bit differences per million runs in one character program, from the fast multiply-adds (plain SSE, as PCSX2's microVU does), which flags do not cause and `VU1_RECOMP_EXACT_FMAC=1` removes at a speed cost.
- **One command from a fresh checkout:** `python -I build.py all` now also extracts, links and recompiles the game's 81 add-on code modules from the disc (they were only ever made on the owner's PC, so a fresh checkout built but stopped at boot), and a new build folder gets the real game's options (PCSX2 renderer, SDL controllers, clang for the game code). Tested on a fresh clone: 28 minutes, then the Stage 2 alley at Screen 119-120. Keep the checkout at a short path: in a deep folder some module file names pass Windows' 260-character limit.

## November 6, 2026

- **Co-op camera during the second player's throws:** a suplex or other grab by the second Gene no longer swings the camera onto him; it stays on the first Gene. In a scripted fight his grab move asked for its close-up camera and it was held back; how it looks in real play is not yet checked. `GODHAND_COOP_P2_MOVE_CAMERA=1` brings back the old camera.
- **Two players locked at 60:** an instruction-level profile of the VU thread (`GODHAND_SAMPLE_ADDRS=1`) found three avoidable stalls. V4-8 and other small VIF unpacks went through the stack, where an 8-byte reload of a 4-byte store cannot be forwarded. The CLIP switch was a function-local static, checked through a thread-local guard on every vertex. The VU1 code reloaded the normalized-register pointer before every store, because it is built without strict aliasing; each block now keeps it in a local. `PS2X_VU1_VERIFY=obs`: 0 mismatches in 163,840 runs. In the busy stage room: two players 59.9 drawn FPS with 13-17 frames over 20 ms in 30 s (from 57-58), VU1 cost 3.9 ms per million VU cycles (from 4.6). 120 FPS draws about 71 there.

## November 5, 2026

- **Faster VU1 code (two players near 60):** the VU1 code generator (`vu1_recomp`) now works out which multiply-adds have flags a later flag test can actually see (another multiply-add 4 or more instructions before the test hides an earlier one). About two thirds of them (1680 of 2646) get the plain SSE operation with no flag bookkeeping. The rest compute their flags from the result's sign and take the exact path only for a zero or saturated lane, the two cases where underflow or overflow flags can differ. Only images with no status-flag readers get either change; `VU1_RECOMP_NO_UNSEEN=1` and `VU1_RECOMP_EXACT_FLAGS=1` turn them off. `PS2X_VU1_VERIFY=obs` found 0 mismatches in 409,600 VU1 runs (a two-player stage room and a Boss Rush fight). In the busy stage room: two players 57-58 drawn FPS (from 52-54), one player 59.8 with 14 frames over 20 ms in 30 s (from 82), VU1 cost 4.6 ms per million VU cycles (from 5.2). Regenerate `generated/vu1` and retrain the VU1 profile after updating.
- **Frame rate measured as drawn frames** (`PS2X_DRAW_STATS=1`): the game can update 60 times a second while skipping draws, so earlier figures counted fields. In a busy stage room on a laptop with an RTX 2080: one player 59.3 drawn FPS, two players about 52-54 after retraining the VU1 profile-guided build on stage rooms (from 50.9). 120 FPS draws about 110 a second in light scenes and about 60-65 in that stage room. The limit is VU1 work per frame, which the game waits for before every flip (`sceGsSyncPath`); letting it run ahead, or running the sound processor later, did not help and was taken out.
- **120 FPS (experimental, launcher: Game frame rate):** in gameplay the game runs twice as often as at 60 FPS, with its global speed halved, animation blends lengthened and effects stepped every 4th tick. Cutscenes, the victory replay and the credits drop back to the 60 FPS mode, since they keep time with the sound. In scripted Boss Rush fights on a laptop with an RTX 2080: 100 to 120 FPS, limited by the 3D work, and Gene walked at the same speed as at 60. Not yet checked: double taps and button repeats, whose windows are half as long, and how it plays.
- **Online messages:** the game now says how the connection stands: looking for the host, connected, player 2 is ready, waiting for the other player, or the other player has left. A wait no longer looks like a crash on the PCSX2 renderer: the last picture stays up with the message on it.
- **A player dropping out:** the game goes on alone after 15 seconds instead of 30, and the next room no longer waits 2 minutes for them. The place is then free for someone to connect again (not yet tested).
- **Safer network code:** once a game has its second player, packets from anyone else are ignored, and a bad count in a packet can no longer read outside the list.
- **Closing the game:** it faulted in the PCSX2 renderer on every close, after everything was written, which also made closing take about a second. It now ends cleanly in about 0.15 seconds. Closing during online play also no longer waits for the other player.
- **Launcher:** the This PC page shows the address the other player needs. Play stops with a clear message if the host's address is empty or the port isn't valid.
- **README:** brought up to date with the launcher, mod menu, Boss Rush and two-player modes.

## November 3, 2026

- **Boss Rush:** a fourth place on the title menu, once the game has been finished (or with Unlock Boss Rush in the mod menu). Load a save, set Gene up on the map screen, and Continue starts 25 fights in a row on Normal, with no intros: Angra in his own stage, then Azel and a fighter in the body of Gene in the arena, then the ending and its song. `boss_rush_list.txt` changes the fights. See `docs/BOSS_RUSH.md`.
- **Crash on exit:** closing a run with the HD texture pack on no longer aborts at the very end.
- **Second player:** `GODHAND_COOP=1` adds a second Gene on controller 2, with falling, reviving, optional friendly fire and launched enemies that hit the other player. See [docs/CO_OP.md](docs/CO_OP.md). Tested by script only.
- **Showdown:** with two players, a first-to-two-rounds fight between them before the ending, with the winner shown over the credits. Tested by script only.
- **Showdown fixes:** each round now really fills the Tension gauge, so God Hand works; the Genes start off to the side so neither hides the other; the ENEMIES counter is gone.
- **Online saves:** the second PC runs from a fresh copy of its memory cards (`memcards_online`), so saving there cannot overwrite its own game.
- **Online play (launcher: Online play):** two PCs, each running the game, with the second following the host from room to room. Tested only with two copies on one PC.
- **Dash with L3** (launcher and mod menu, on by default; F on the keyboard): click the left stick while moving forward and Gene dashes, as in modern games. This replaces auto-dash (`GODHAND_RUN_BUTTON`).
- **Log flood:** a console call the game makes (`0x80`, from the display setup) is not implemented, and each hit wrote three log lines one character at a time. It now logs only the first few. In a scripted test with the log going to a file, an arena intro went from about 70% speed to full speed.
- **In-game mod menu** (F2, or Select+Start on a controller, PCSX2 renderer): every launcher option in tabs, from the same `settings.json`. L1/R1 or Q/E change the tab. Changes save at once. Cheats, auto-dash, camera distance, keep enemies solid and the effects fix apply live; the rest say they apply at the next start (`src/godhand/mod_menu.cpp`; `GODHAND_MOD_MENU=0` turns it off).
- **Cutscene speed:** seven VU1 programs that had only run in the slow interpreter are now compiled. A cutscene that ran at about 4 FPS now runs at full speed.
- **New launcher:** a redesigned look with every option on its own page, each with a description. Options that don't apply are greyed out. All options now live in `tools/launcher/settings.json`, which the in-game menu will share. Adds image, audio and 60 FPS options that had no launcher setting before, and "Use recommended" now picks a frame rate and resolution for your CPU.
- **Widescreen** (launcher, 16:9 or 21:9): the 3D view is squeezed sideways before the picture is stretched (`GODHAND_ANAMORPHIC`), so characters keep normal proportions and more of the world is visible. Physics and hitboxes are unchanged. The skull, Level Die gauge, bars, radar and its enemy dots, and gold counter keep their original shape at the screen edges (`GODHAND_HUD_ASPECT`); menus are stretched. The gameplay camera can also sit up to 40% farther back (`GODHAND_CAMERA_ZOOM`).
- **Keep enemies solid** (launcher): turns off the game's own fade of models close to the camera (`GODHAND_NO_NEAR_FADE`). Not yet confirmed on the enemies reported as transparent.
- **60 FPS effects:** effects played at twice the speed, so the God Hand burst and hit impacts were over almost at once. The effect engine now steps every other tick at 60 FPS (`src/godhand/cheats.cpp`; `GODHAND_60_EFFECTS=0` turns it off). The God Hand burst now lasts as long as at 30 FPS in captures. Hit impacts are not separately checked yet.
- **Faster 3D math (VU1):** math whose flags nothing can read now uses a cheaper operation (`vu1_recomp`; `VU1_RECOMP_NO_COLLAPSED_FAST=1` gives the old output), and this code can be built with a profile from a real fight (`GODHAND_VU1_PGO`). In heavy stretches of scripted fights, VU work per frame went from 15.8 ms to about 11.5 ms and speed from 52 to about 59.5 FPS (lowest 44 to 56-58). The VU verifier found 0 mismatches in 557,056 runs. Not yet confirmed in play.
- **Music splitting into a misaligned copy:** under load the left and right music channels could end up 170.7 ms apart until the next cutscene. The decoder now uses the smaller of the two channels' free space (`src/godhand/cheats.cpp`; `GODHAND_ADX_STEREO_FIX=0` turns it off). In scripted fights 9 of 12 runs slipped before the fix and 0 of 6 after. Not yet confirmed in play.

## November 2, 2026

- **True widescreen** (launcher, 16:9 or 21:9): the camera shows more at the sides instead of only stretching the picture (`src/godhand/cheats.cpp`). Unfinished and off by default: the far left and right show teal strips and misplaced scenery, and widening the VU1 sideways test caused huge stray polygons, so that test stays original. The HUD and menus are stretched to fit.
- **60 FPS physics:** enemy speed is corrected at 60 FPS (`src/godhand/cheats.cpp`; `GODHAND_60_PHYSICS=0` turns it off). In play sessions,
  launch heights and airtime now closely match 30 FPS. Progressive display from the patch is applied through hooks too.
- **Auto-dash** (launcher): holding a direction for about 2 seconds plays a fast double tap (`GODHAND_AUTO_RUN_STEPS`). Not confirmed in play yet.
- **Frame-wait idle skip:** the game waited for each frame in a spin loop, about 72,000 polls a field, which kept a core busy and the
  CPU hot. It now sleeps until the vblank, with the same timing (`src/godhand/cheats.cpp`; `GODHAND_IDLE_SKIP=0` turns it off). In stage 1
  hidden tests this halved game-thread CPU at 30 FPS drawing.
- **60 FPS is experimental:** game logic really runs twice as often. The engine scales some things, such as animation timers, but
  some movement code uses a fixed step per tick, so juggles can behave wrongly. This comes from the patch, and the launcher now says so.
- **PCSX2 renderer and HD textures** (launcher): `pcsx2gs.dll` is set up for God Hand and loads PCSX2 texture packs. In stage 1
  tests it was clearly faster than the original renderer (at 60 FPS without the pack: 49.5 against 38.5 fields a second). The F1
  and F10 screens do not open with it, and cutscenes and later stages are not checked yet.
- **Character choice** (launcher): the game's 8 costume slots, without changing the save. Animation code keeps the real slot so
  Gene's moves stay the same (`src/godhand/cheats.cpp`).
- **Launcher:** `Level-Die-Launcher.cmd` opens a window for every graphics and speed setting and the cheats, then starts the
  game (`tools/launcher/god_hand_launcher.py`).
- **60 FPS option** (launcher, or F10 "Game frame rate"): the game normally draws every second vblank, so 30 FPS. This uses
  the data line of [DevSeville's godhand60fps patch](https://github.com/DevSeville/godhand60fps), and a cutscene kept its
  normal length. It takes about twice the work: a 6-core 2018 laptop dropped to about 45 FPS and about 75% speed in stage 1 fights.
  Its other lines (progressive 480p) patch instructions, which do nothing in a recompiled game. 120 FPS is not offered: the
  game's own updates stop at 60 a second.
- **Cheats** (launcher), from the [gamehacking.org list](https://gamehacking.org/game/103830): gold, orbs, tension, tension
  capacity, difficulty meter, all techniques (`cheats.pnach`), and infinite health and Double God Hand, rebuilt as function
  hooks because their PS2 codes patch instructions (`src/godhand/cheats.cpp`).
- **Faster on older PCs:** a new "3D on own thread" option in the F10 screen (`PS2X_MTVU=1`) moves the game's VU1 work off
  the main game thread. Off unless turned on. Tested for a few minutes on stage 1 only.
- `PS2X_MTVU_CATCHUP_MS=<ms>` (default 2) lets light frames make up for a heavy one while that option is on
  (`Kernel/EeScheduler.cpp`). At 12, with the options here and 2x resolution, a 6-core 2018 laptop averaged about 59 of 60
  fields a second in stage 1 fights, with dips to about 52.
- `-DGODHAND_VU1_ARCH=AVX2` or `-DGODHAND_VU1_CLANG=<clang-cl.exe>` build only the VU1 code that way; clang was up to about
  20% faster there (`src/CMakeLists.txt`). `-DGODHAND_CODE_CLANG=<clang-cl.exe>` builds the game code with clang too: about 24% less
  game-thread time per frame. An early version crashed on 6 of 14 launches because MSVC and clang disagree on how a member function
  returns a vector; generated code now calls `ps2xLoad128`. After that: 0 crashes in 28 launches and a 400-second stage 1 run.
- The FPS counter no longer shows "Game 0 FPS" and "worst frame 0 ms": those numbers were never connected in this port.

## November 1, 2026

- **Graphics options screen (F10):** an overlay for the internal resolution, full screen, the FPS counter, the picture
  shape and VSync, saved to `leveldie.ini` (`runtime/ps2xRuntime/src/lib/ps2_graphics_menu.cpp`).

## October 20, 2026

- **Minigames show the proper buttons:** the crates in the pirate ship cannon minigame (stage 3) showed the PS2
  symbols. They now show your bound keys, or A/B/X/Y on an Xbox-style controller, and switch the moment you change
  between keyboard and controller (`src/godhand/crate_prompts.cpp`, `src/godhand/button_prompts.cpp`). A PlayStation
  controller keeps the original symbols.
- **Sound cutting out in stage 3:** the same kind of gap as in stage 2 (the streamed music reaching the sound
  processor late). Data transfers to the sound side are now reported finished after a short, PCSX2-like delay
  (`Kernel/Stubs/SIF.cpp`). Not heard in the next play session. New log lines (`[sif-dma]`, `[spu2-adma]`) show it if it comes back.
- Note for developers: `GODHAND_STALL_DUMP` pauses the game itself for up to about 1.5 s each time it fires (it loads
  the debug symbols). Use it only to catch a freeze, not during normal play.

## October 19, 2026

- **"Heat wave" ripples in cutscenes** (stage 3): the game's depth-of-field blur on the far background was drawn
  wrong (wavy bands at 1x, sharp with ripples at 3x). It now matches the PS2: an ordered path for the game's
  in-place depth shuffle, and the blur passes keep their original resolution (`gs_gpu_backend.cpp`).
- **Freezes up to about a second** when the game read from the disc: the port reopened the whole disc image for
  every read. It now stays open, and the image is loaded into memory in the background at start
  (`Kernel/Stubs/Helpers/Support.h`, `src/main.cpp`; `GODHAND_ISO_PREFETCH=0` turns the background load off).

## October 18, 2026 (evening)

- **Sound cutting out** (tiny gaps in music and voices, worst in stage 2 and the God Reel): the port told the game
  that every data transfer to the sound processor was still busy for one frame too long, which slowly starved the
  streamed music. Fixed in the SIF DMA status (`runtime/ps2xRuntime/src/lib/Kernel/Stubs/SIF.cpp`).
- **Grid of lines over the sepia flashback cutscenes** at 3x: some 1:1 copies were filtered slightly differently from
  the PS2. They now read pixels exactly like the PS2 does (`gs_gpu_backend.cpp`, `gs_sprite_rules.h`).
- **Thin line under movies** at 3x: the movie picture was filtered past its own edge. Fixed the same way.
- **The game could close while saving** after about 30 minutes of play: a small memory area for game threads was
  never given back. It is now reused (`EeScheduler.cpp`).
- **Button prompts show your bound keys** (for example "F" instead of the PS2 circle), or Xbox-style names with a
  controller (`src/godhand/button_prompts.cpp`).
- **Controls:**
  - Start/Select no longer reach the game while you press Back + Start for the Controls screen.
  - Alt+Tab and similar shortcuts are no longer recorded as a key while rebinding.
  - Keys bound to two buttons are flagged on the F1 screen.
  - The Windows Sticky Keys popup no longer appears while playing.
- **Rare missing 3D pieces** in busy scenes: long-running VU1 programs are now finished instead of cut off.
- **The ending credits cannot hang** if a movie ever stalls (a 20-second safety check).
- Diagnostics for developers: `GODHAND_STALL_DUMP=<ms>` prints every thread's stack when the game stalls.

## October 18, 2026 (morning)

- **Boss "CHECK" freeze** (stage 1), second cause: a "stop sound" request could interrupt the sound mixer. Such
  requests now wait for the sound driver, as on a PS2.
- **Slow cutscenes:** missing ahead-of-time VU1 programs are now logged and saved to `logs\vu1_missing\`.
- Caps Lock / Num Lock bindings follow the key, not the keyboard light.
- The launcher keeps the previous session's log.

## October 17, 2026

- First public release: playable through stage 1. Fixes for boot, pad input, graphics speckle, sound effects,
  doubled audio, the floor rendering, the boss "CHECK" freeze (first cause), and the in-game Controls screen.
