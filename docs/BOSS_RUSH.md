# Boss Rush

A mode on the title menu: every boss, one fight straight after another, on Normal, ending on the staff roll and its song.

## Playing it

1. **Unlock it.** It appears once the game has been finished (`boss_rush_unlocked.txt` is written beside the game when the
   ending starts). The mod menu and launcher have an **Unlock Boss Rush** switch under Cheats.
2. **Title menu.** Left and right move along the row; BOSS RUSH is the fourth place, after OPTIONS.
3. **Load a save.** Boss Rush uses that save's Gene: techniques, level and gold. It never saves anything itself.
4. **Map screen.** Enter Shop to set Gene up. Continue starts the first fight.
5. **Knocked out?** Retry restarts the fight you lost. No goes back to the title.

## The fight list

The list is in `src/godhand/boss_rush.cpp`. A `boss_rush_list.txt` beside the game replaces it, so fights can be
changed or reordered without building anything. One fight per line:

```text
Elvis: 203/50                         type/model, in hex, up to 5 enemies
Three Evil Stooges: 206/1c,206/08,206/0b
Angra@801:                            in that story room, with its own enemies
Gene and Azel!2c: 256g,256            !2c sets the battle music, g gives that enemy the body of Gene
# a line starting with # is skipped
```

Types and models come from the enemy sets on the disc (record: model at +0x29, type - 0x200 at +0x2A). Enemies with the same
type and model number need only the type.

## Which boss is which

Named from pictures of each type spawned in the arena. **These still need checking by someone who knows the game:**
`Dr. Ion` (278), `Ravel and Debussy` (25a/5a, 25a/5b), `Aniki` (218), `Psychic Midget` (275), `Afro Fist` (204/14) and
`Black Ninja` (213/17).

The Giant Enemy Crane is not in the list: it is a scripted minigame in r301, not an enemy that can stand in the arena.

The Gene of the final fight is Azel's AI and moves in Gene's model and textures. The game has no enemy Gene.

## How it works

- **Arena:** a fight uses arena room r04f through its battle 43. The arena loads enemy set <battle id + 8> of the room when bit
  0x04000000 of save +0x14 is set; `cEmSetParam_setEmData` is hooked to hand it a set built for the fight instead.
- **Between fights:** `ColiseumBattle_StepResult` runs on a win. It is replaced during a rush by a forced room jump
  (`cScenario_beginRoomJumpForce`, 0x2C4578, with t1 = 1: go now), which also reloads the room it is called from.
- **Story rooms:** their scenes are skipped (`cEvent_playStartWait`), so the rush itself wakes the enemies and sees them fall.
- **Title:** the row is a carousel of three. `cIDBase_trans` is given a longer copy of the piece list for one call, with BOSS RUSH
  added, cut from the PRESS START BUTTON art (the H from the logo). The title text font has only the glyphs the title uses.
- **Room module hooks:** `FunctionHooks::replaceInModule` reapplies a hook each time a room module is installed.

## Test switches

| Variable | Effect |
| --- | --- |
| `GODHAND_BOSS_RUSH_UNLOCK=1` | Shows the menu entry |
| `GODHAND_BOSS_RUSH=1` | Starts the rush from gameplay 60 s after boot |
| `GODHAND_BOSS_RUSH_AUTOWIN=<s>` | Zeroes enemy health after that long |
| `GODHAND_BOSS_RUSH_AUTOLOSE=<s>` | Knocks Gene out after that long |
| `GODHAND_BOSS_RUSH_LIST=<file>` | Uses another fight list |
| `GODHAND_ROOM_TOUR=<s>:<hex>,...` | Jumps through rooms; `2TTT` spawns type TTT in the arena, `3TTMM` type 2TT with model MM |
| `GODHAND_MODEL_DUMP=1` | Logs Gene's and the first enemy's pointer fields |

Checked November 24, 2026: with `AUTOWIN=20` and Infinite health, all 25 fights end and the rush reaches the ending,
except Elvis (Demon Form). His grab swallows Gene and kills him on its own timer (game code at 0x121150 sets the health
to 0 directly, not through the damage function Infinite health wraps, the same as the original PS2 cheat code), so an
idle test Gene is knocked out before `AUTOWIN` fires and the run waits at Retry. Stopping that timer left Gene swallowed
for good, so Infinite health is left as it is; to test past him, start the list after him.
