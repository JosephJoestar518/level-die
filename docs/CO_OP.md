# Two Players

Prime directive 4. `GODHAND_COOP=1` ("Second player" in the launcher) adds a second Gene, played from the second controller.
Local two-player works, and online play works in tests on one PC. Each player runs their own copy of the game and sees from behind their own Gene.

## What it does

- **Second Gene:** a real player object, created in each room two seconds after the first. He has the full moveset and hits enemies.
- **Enemies** go for whichever standing Gene is nearer.
- **Falling:** a blow that would finish a Gene while the other still stands knocks him down. He stays on the floor, and enemies leave him alone.
- **Reviving:** stand within 2.5 units of a fallen Gene for two seconds. It costs one God Hand orb, which brings him back at half health. With
  no orb it costs half of your health, and he comes back with the same amount.
- **Both down:** the game ends the fight as it does for one player.
- **Friendly fire:** the launcher's option, or `GODHAND_COOP_FRIENDLY_FIRE=1`, makes attacks hit the other Gene. One swing hits once.
- **Launched enemies:** an enemy you have just hit, while it is in the air or flying fast, hits the other Gene if it reaches him. Damage seen once (120 to 93), in a test with its reach widened; its normal reach is not tested.

## How it works

- The game knows one player: `Getplayer()` reads the global at 0x747A94. `MoveObj` (0x30F090) calls each object's Update, so that loop runs in
  `second_player.cpp` instead. During the second Gene's Update the global and the input are his; during an enemy's Update the global is the
  nearer Gene. The original `MoveObj` then runs with its "objects stopped" flag set, to do the rest of its work.
- **Input:** `func_0031B560` builds a block from port 2 at +0x7C of the input work, which the game leaves empty, and `func_0031AFE0` builds a
  second merged block for him. Both change places around his Update.
- **Falling** wraps `func_0012C0F8`, which takes the damage and starts a death. The game must not see the death, or it starts the death camera
  and the Continue screen.
- **Throw cameras:** a grab or suplex calls `func_00124EC0(player)`, which points the one shared camera at that player's body (the parts
  camera of the camera manager at 0x463050) and sets bit 2 of player+0x15F4. For the second Gene it is skipped, so the camera stays on the
  first Gene and `pl00_clearMotionCam` has nothing to undo. `GODHAND_COOP_P2_MOVE_CAMERA=1` restores the old behaviour.
- **Hits between players** are not in the game's collision. They are written the way `func_001FCF20` writes a hit, into the damage unit at
  +0x678, so the target's own Update reacts to them. They go in right after the damage step (`func_001FDFD8`), which clears the flags of the frame before.
- **In view:** out of view, a model's bones stop and enemies act differently (`func_0014B470`). With two players, Genes and enemies always count as in view.

## The showdown (prime directive 5)

With two players, the way to the ending goes through a last fight between them: `showdownBegin` catches the jump or door to the ending.

- **Arena:** r04f with no enemies and Devil May Sly. The battle wants one kill it can never get, so its ENEMIES counter is not drawn (`func_001F2990`).
- **Rounds:** first to 2. Friendly fire is on and hits do half damage, about 10 hits a round. A Gene who falls loses the round, with no revive. After 4 seconds the
  arena reloads, with its FIGHT sign, both Genes at full health 5 units apart and 1.2 to the side, since a Gene exactly in line hides the other from the camera. The score is at the top left of the screen.
- **God Hand:** six orbs and a full Tension gauge every round. R2 spends the gauge (float at 0x5CB004, its limit at 0x5CB000), and both Genes share that one gauge.
- **Devil Hand:** the game has no Devil Hand for a player, so this one is made up: the Double God Hand costume, and double damage from a Gene under a third of his health.
- **Credits:** they are a film, so the winner cannot be put in it. `PLAYER n WINS` stays on screen over it instead.

`GODHAND_SHOWDOWN=<distance apart>` with `GODHAND_BOSS_RUSH=1` starts it from gameplay 60 s after boot. `GODHAND_SHOWDOWN_CLOSE=1` keeps the first Gene in reach of the second, for scripts.

**Tested** by script, both locally and with two copies linked: rounds, score, winner and ending, with both copies agreeing on every fall. Seen on screen locally: both Genes in view at round
start with the Devil Hand glow on both, no ENEMIES counter, and R2 setting off God Hand (Tension 150 to 30). It has never been played, so the damage and the Genes' starting distance are guesses.

## Online

"Online play" in the launcher, or `GODHAND_NET=host` or `join`, `GODHAND_NET_PORT` (default 27512), `GODHAND_NET_ADDRESS` (the host, to join) and
`GODHAND_NET_DELAY` (input delay in frames, default 4). It turns the second Gene on by itself.

**Starting:** both players load their own save and get into a room. When the host next changes room, the other PC follows, and both play from
the host's save. In Boss Rush the other PC follows the host from fight to fight.

- **Lockstep:** the PCs wait for each other as a room starts to load, then run frame by frame with both players' input. Port 1 is the host and port 2
  the other player, including button pressure. Input goes where `scePadRead` leaves it (pad work +0x100 and +0x480), just before each port is used: libpad's own areas at +0 and
  +0x380 are filled from this PC's controller. For the first 3 seconds of a room no buttons count.
- **Falls:** the host decides who is down, and the second PC follows.
- **Same game on both:** Move (`func_0030EEE8`) holds all that decides the game. Inside it both PCs see the first Gene as the player (the second, during
  his own Update) and a random stream of their own, seeded alike, because effects outside it draw differing amounts of random numbers. The effects
  object (type 0x101) stays on the other stream.
- **Camera:** gameplay depends on the game's camera, so on both PCs it follows the first Gene. The second player's PC only changes the picture, when the view is
  drawn: from behind the second Gene, as far back and as high as the game's camera. The HUD reads the local Gene.
- **Frame count:** enemies take turns by its low 3 bits (0x7476B0), and it has run a different time on each PC. The game has timers on it, and changing it
  breaks room loading whichever way it goes, so an enemy's Update sees it plus an offset.
- **Corrections:** the host sends where the Genes and up to 8 enemies are, with their health. The second PC moves each by what it differed on that frame.
- **Messages:** `netplayFrame` keeps a note on screen while not playing together. During a wait the game draws nothing, and the PCSX2 renderer only presents on a vblank, so
  `showWaiting` calls `GS::vblank()` itself to show the last picture again with the note on it.
- **A player dropping out:** after 15 seconds without input the game goes on alone and the other Gene stands still. The next room does not wait for them, and the host's place is free
  for another PC. Once it has a second player, the host ignores packets from anyone else, until that player has been silent for 5 seconds when not playing together.

**Tested** with two copies on one PC, by script, both players attacking. The two games agree on fights, falls and hits, but they are not exact: corrections happen on most frames,
mostly small, up to 1.4 units in the last runs. The cause of that drift is not known. Earlier runs that showed no corrections at all were wrong: the check was being skipped.

**Not tested or not done:**

- Two real PCs, or any real network. Lockstep waits for the slower PC, so a slow link slows both games.
- Connecting again after a player has left.
- The host crashed once in 6 online showdowns, in `pcsx2gs.dll`, about 2 seconds into the second round, after a few VU1 "reserved lower" lines and a VU1 image with no compiled code. It waited only half a second for the other PC, so the redraw during waits did not run. Cause not known.
- Why the games drift.
- Syncing while the second PC first arrives from the title can crash it (a burst of enemies with garbage types, cause unknown). So it only counts as
  ready after 5 seconds of play. A crash of this kind during normal play is possible until the cause is known.
- The second player's PC holds the host's save in memory. It runs from `memcards_online`, a copy of its cards made fresh at each start, so a save made there is thrown away and its real cards stay as they were.
- Both Genes use the host's techniques.
- The view on the second PC has no wall collision and can sit close to the other Gene.

## Not done

- A character other than Gene.
- Checking in real play: all of this has only been tested by script.

Port 2 only reads as connected with a controller plugged in. In tests, use `PS2X_FAKE_PADS=2` with `PS2X_PAD_SCRIPT2`.
