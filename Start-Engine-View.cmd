@echo off
rem The new engine's live view (prime directive 7, docs\ENGINE.md): the window shows the engine's own drawing of the game
rem instead of the PS2 picture. Needs the engine build: set GODHAND_BUILD_DIR=build/engine, then
rem python -I build.py build
cd /d "%~dp0build\engine\bin"
set GODHAND_ENGINE_CAPTURE=1
set GODHAND_ENGINE_OVERLAY=0
set GODHAND_ENGINE_VIEW=1
set GODHAND_FPS=60
rem The view draws 120 frames a second, each between two of the game's 60 updates (the game itself runs as at 60).
rem On a screen no faster than the game (60 Hz in play) it shows one frame per update instead, without the delay.
set GODHAND_ENGINE_FPS=120
rem The picture shape comes from leveldie.ini, like the game's: the owner's widescreen setup (GODHAND_ANAMORPHIC with
rem PS2X_PCSX2_STRETCH=1) applies to this view too.
rem Two windows presenting with vsync (the hidden PS2 picture and this view) held the game to about 25 FPS: the hidden
rem one stays off. This view waits for the screen: one frame per refresh, and the game keeps its 60 updates.
rem The view's own frame rate in the top left corner (frames drawn, and the game's updates they show).
set GODHAND_ENGINE_SHOW_FPS=1
set PS2X_PCSX2_VSYNC=0
set PS2X_VSYNC=1
rem The view's once-a-second line goes to build\engine\bin\engine-view.log, so a dip seen in play can be looked up after.
start "God Hand test build log" /min cmd /c ".\""Level Die.exe"" --window 2> engine-view.log"
