# The new engine (prime directive 7)

The recomp is kept as it is (git tag `perfect-recomp`). The engine is
built on the branch `engine/new-engine`, in its own build folder:

    set GODHAND_BUILD_DIR=build/engine
    python -I build.py build

The game's own code keeps running the gameplay at 60 updates a second. The engine grows around it: first a renderer, then
assets, then the gameplay code is replaced one verified function at a time. 

## Stage 1: the renderer

### Where the game decides what to draw

| What | Where |
|---|---|
| Per-model draw | `cModel_Trans(model)` at 0x14A3E8. The bone matrices are already built when it runs. |
| Bones | `model+0x2B4` part count (byte), `model+0x144` first part. Parts link on through `+0x144`, to their parent through `+0x148` (a part of the same model, or not one for roots), keep their offset from the parent at `+0x00` and their world matrix at `+0x80`. `cModel_calcWorldParts` (0x14A038) builds them. Characters have 30-31 parts (spine, two arms, two legs, head); props keep fixed pieces (2-9 parts, `+0x80` = `+0x00` past the root). |
| Model matrix | `model+0x80`, built from position `model+0xF0` and `+0x100`/`+0x110` by `func_00147A48`. |
| Draw packet | `func_00153B00(model, mesh)` fills a per-mesh record at `mesh+0x160+0xD0*(frame&1)`: projection at `+0x90`, model matrix at `+0x10`, camera eye at `+0x50`. The view matrix is not in it (sent to VU1 once per frame). |
| Matrix layout | sceVu0: four columns of four floats, translation in the last column. |
| Mesh data | `func_0014B6F8(model, 0)` (called by `cModel_Trans`); flags at `+0x380`. |
| Camera in use | pointer at 0x5CAFF0; view matrix at `camera+0x140`, eye `+0x210`, target `+0x200`, field of view in degrees `+0x250`. |
| Projection | written by `Trans_Clipmatrix_set` (0x1538F0) to 0x4A6940 (and 0x4A6900). It has no perspective row: the VU1 code divides by view depth (positive in front of the camera), then x' = 409.6 x/z + 2048, y' = 2048 - 418.13 y/z (view y is up). Each field is drawn at 512x224 around 2048, shown as 512x448. The view matrix's x row carries the widescreen squeeze (0.558 at 21:9). |
| Update counter | 0x7476B0. |

### Step 1: scene capture (done in code, being checked)

`src/godhand/engine_capture.cpp`, `GODHAND_ENGINE_CAPTURE=1`:

- Hooks `cModel_Trans` and records every drawn model's bone matrices and parent links, with the camera's view and the projection,
  once per update.
- `GODHAND_ENGINE_DUMP=<file>[:<every n updates>]` writes the scene as text, with the first bones projected to the screen.
- The bones are drawn over the game's picture, to check the capture against the game's own drawing: through pcsx2gs.dll's new
  overlay call (API version 5, `set_overlay`) with PCSX2's GS, or through raylib with the built-in GS (`PS2X_GS_RENDERER=nativo`;
  its GPU path hangs at start, so it needs `PS2X_GS_GPU=0` and runs at a few percent speed). `GODHAND_ENGINE_GS_SIZE=<w>,<h>` sets
  the picture size in GS coordinates (default 512,224, one field), `GODHAND_ENGINE_OVERLAY=0` turns the drawing
  off.
- Checked on November 16, 2026 in stage 2: every character's skeleton follows its body (pose, height, position), with 512,224.
  The overlay is still a little low and to the right, which only matters for the overlay itself.
- Capture costs no frame rate: the same alley ran at 34-54 drawn FPS with it off, and in the recomp build too (the VU1 thread took
  9-12 ms per million cycles there, against 3.9 in the stage room, cause not yet known; no uncompiled VU1 programs).

### Step 2: VU1 jobs (characters, props and stage all draw)

`PS2Memory::setVu1BatchObserver` calls the engine at every MSCAL and MSCNT, before VU1 runs, with VU1 data memory as the VIF left
it, so every VIF rule is already applied. Each job is stamped with the game's frame number when its VIF data was queued
(`ps2x::asyncvif::setStampProvider` / `currentStamp`), because the VU thread runs behind the game thread; with the stamp every
update has the same clean structure (stage 2 alley: 53 stage jobs, then about 550 skinned batches).

Each update: the stage jobs first, then the skinned models. A header at TOP is the job's GIF tag (NLOOP = vertex count, REGS = ST,
RGBAQ, XYZF2). Position w carries the strip flags: bit 15 = no triangle ends here (GS ADC), bit 0 = winding.

| | Skinned batch (characters, props) | Stage job |
|---|---|---|
| Started by | one MSCAL at 0 per material (setup, no vertices), then one MSCNT per batch of up to 32 vertices | one MSCAL at 0 or 0x2000 for a mesh's first piece, then one MSCNT per further piece (up to 38 vertices each; most of the stage arrives this way) |
| To-screen matrix | VU address 0xC0 (world to screen) | VU address 0 (local to screen); 4..7 is the clip matrix |
| Vertex | six qwords from TOP+2: float position (bind pose), color, texture coordinates (V2-16, /4096), bone slots, bone weights, normal | three qwords from TOP+2: integer position times 0.01 (the program's `I` constant), color (0x80 = neutral), texture coordinates (z, w in 4.12 fixed point) |
| Skinning | 32 world bone matrices at VU address 0. Bone k uses slot word k+1 (a qword offset: slot/4) and weight word k; weights sum to 100 | none |

Screen coordinates are GS units (x' = X/W, y' = Y/W; the 512x224 field is centered on 2048, 2048), so a job draws with nothing
from the game thread. The camera read on the game thread is not reliable for this: at an update's first model another camera
(a steeper one) can be the current one.

`GODHAND_ENGINE_VU_OBJ=<file>` writes the jobs of the update after `GODHAND_ENGINE_DUMP_AFTER` (plus `GODHAND_ENGINE_VU_SPAN`
more) and `tools/engine/render_jobs.py <file> <png>` draws them. On November 17, 2026 the whole alley came out in one picture:
Gene, both barrels, the enemies, the torch pole, the ground and the far buildings. Open: triangles crossing the camera plane are
dropped by the script (the near walls), and some stage triangles look spiky (the stage programs' strip rules need checking).

### Step 3: the live view (works, untextured)

`GODHAND_ENGINE_VIEW=1` (or `Start-Engine-View.cmd`): the VU thread hands each finished update to the window thread, which draws
every job on the GPU through its own to-screen matrix (raylib/rlgl in the host window, with depth testing and clipping; PCSX2's
window is hidden through `ps2_host_display::setHostView`). First seen working on November 17, 2026 in the stage 2 alley:
characters, barrels and distant enemies are right. Skinned vertices get a fixed light on their bind-pose normal for now.

Jobs that are not one of the two known layouts are left out (checked by their data: strip flags, byte colors, weights adding to
100, 16-bit stage positions). Some skinned batches use a layout not decoded yet.

### Step 4: textures (work for characters, props and much of the stage)

`src/godhand/engine_textures.cpp` follows the GIF packets of all three paths (`ps2x::gifobserver`, called from
`PS2Memory::submitGifPacket`) for TEX0 and for host-to-local transfers, and keeps its own 4 MB copy of GS memory in the GS's
real layout (block and column tables from PCSX2 in `engine_gs_tables.inl`). The layout is needed: with uploads kept as plain
pictures per address, only the barrels and a few props were textured.

- A job takes a snapshot of its texture when it is issued (PRIM in its GIF tag: TME, ABE, CTXT). The game streams textures:
  about 150 transfers and 380,000 pixels per frame in stage 2, several textures taking turns in the same blocks within a frame,
  the same data every frame.
- A texture is identified by a hash of the 256-byte blocks its texels and palette occupy (plus the TEX0 fields that matter), so
  the slow read-back happens once per distinct picture: 149 pictures in the stage 2 alley, none read again after the first
  second. `GODHAND_ENGINE_TEX_STATS=1` prints the counts.
- Formats: 32, 24 and 16-bit color, 8-bit and 4-bit indexed (also the ones in a 32-bit pixel's top byte), palettes in 32 or
  16-bit color with the CSM1 entry order.
- The live view draws with a small shader: texture x vertex color x 2, alpha with 0x80 as opaque on both sides, texels below
  5% alpha dropped, blending when PRIM.ABE is set.

Not followed yet: CLAMP (everything repeats), ALPHA and TEST (one blend mode, one alpha test), TEXA, fog, local-to-local moves,
render-target textures, the HUD and effects that are not VU1 jobs. The view fills the window (no aspect correction).

### Step 5: the whole stage (works)

The stage was in pieces because only its MSCAL jobs were drawn. A stage mesh continues with MSCNT runs, like a skinned model,
and those were dropped as "not skinned". A continuation is now read as a skinned batch first and as a stage piece second (the
data tells which). Both stage programs (image `cd8f...` at 0, the upper half of every image at 0x2000) use the same layout and
the 0.01 scale. On November 17, 2026 the live view showed the complete stage 2 alley, textured: walls, ground, the tank, the
buildings, barrels and Gene, as in the game's picture. `GODHAND_ENGINE_JOB_STATS=1` prints what the stage jobs look like.

### Step 6: speed and shape of the view

`GODHAND_ENGINE_TIMING=1` prints the engine's own time. In the stage 2 alley (about 1,660 jobs per update), before and after:

| Part | Before | After | What changed |
|---|---|---|---|
| Texture tracker (VU thread) | 20 ms | 4.6 ms | path 1 is not walked (VU1's own vertex output, about 200,000 qwords a frame, never texture state); PACKED data with no followed register is skipped in one step; 8-bit, 4-bit and 32-bit uploads are written a block row at a time |
| Job reader (VU thread) | 5.5 ms | 3 ms | a TEX0's last snapshot is reused until the next transfer |
| GPU draw (window thread, per frame) | 6.5 ms | 4.5 ms | consecutive jobs with the same matrix, texture and blending are drawn together |

The frame rate itself was held to about 25 by vsync, not by this code: with the view on, the hidden PCSX2 window and the host
window both present with vsync. `Start-Engine-View.cmd` turns both off (`PS2X_PCSX2_VSYNC=0`, `PS2X_VSYNC=0`): 38-44 FPS in the
alley, 55-60 past it, against 34-54 for the game alone in the alley. Tearing is possible until the view paces its own presents.

The view is drawn at the widescreen option's target shape (`GODHAND_ANAMORPHIC`, 2.389 for 21:9), centered with bars, so
proportions are right in any window. The game itself stretches its picture to the window (`PS2X_PCSX2_STRETCH=1`), which looks
thin in a window that is not that shape.

### Step 7: window fill, blend and depth modes, and a first HUD/effects reader (reader not right yet)

- The view fills the window's height; a picture shape wider than the window (21:9 on a 16:9 screen) loses its sides, with the
  3D in correct proportions. This replaces the bars of step 6.
- Jobs carry the GS state they were issued under (`engine::DrawState`): ALPHA's equation (source over, add, subtract), ZTE/ZTST
  and ZMSK, applied in the view.
- `engine_textures.cpp` now also assembles the primitives the GS is sent ready-made (PRIM, RGBAQ, ST, UV, XYZ2/XYZF2 and their
  no-draw forms, in PACKED, REGLIST and A+D form; triangles, strips, fans, sprites) into `ScreenBatch`es: the HUD, the menus,
  EE-built effects, and through `wantPath1` the output of VU1 jobs the engine does not read itself. A vertex with Q becomes
  (x w, y w, w) so the GPU textures it in perspective; flat ones draw without depth.
- **Off by default (`GODHAND_ENGINE_SCREEN=1`)**, because the picture gets covered. `GODHAND_ENGINE_GS_LOG=1` showed why, in
  stage 2: every frame sends full-screen untextured strips and sprites (prim 044/006, colors 000000ff, 1e0a0a00, alpha 00 or
  44, TEST 30000/70000 = depth always) that are frame and depth clears, and textured full-screen strips (prim 054) sampling
  buffers at blocks 0x3800 and 0x3B00, which are GS render targets (never uploaded, so not in the engine's memory copy). One
  batch draws to FRAME 0x140 instead of the scene's 0x70. To fix: only take primitives whose FRAME is the scene's, treat the
  clears as clears (or drop them), drop textures at render-target addresses (FRAME bases and the blocks above), and handle
  ALPHA with FIX and FBMSK writes that only touch alpha.

### Step 8: effects on, whole picture (HUD still missing)

- The screen primitive reader is on by default (`GODHAND_ENGINE_SCREEN=0` turns it off). Left out: primitives drawn to a buffer
  other than the scene's (FRAME when the engine's own VU1 jobs are issued), with FBMSK hiding the color, or textured from a
  frame buffer or from blocks written by local-to-local moves (copies of the picture). A full-screen untextured batch with the
  depth test at "always" is the game's clear: it is not drawn, and it ends the update being collected (the frame number alone
  put the clear at the end of the previous update). Result in stage 2: fire, explosions, sparks and glows draw; no sheet over
  the picture.
- ~~The HUD does not appear yet~~ Fixed the same day by keeping the HUD with its scene (the game clears again between
  the two; Stage 0 results below). Checked November 21 with the native view alone: health, radar, gold, enemy bars and
  the ENEMIES counter all draw in the alley fight and Boss Rush.
- The view shows the whole picture as large as fits the window (the height-filling crop of step 7 looked zoomed in on a 16:9
  screen with the 21:9 option). `Start-Engine-View.cmd` sets `GODHAND_ANAMORPHIC=1.778` and `GODHAND_HUD_ASPECT=1.778`, so the
  picture is 16:9.

## Rules of the build (November 16, 2026)

The owner's requirements are in PRIME_DIRECTIVES.md (working notes, not in the repository), directive 7. For this document they mean:

- The original renderer (PCSX2's GS, the picture of the `perfect-recomp` game) stays in the build as the reference and the
  fallback. The native renderer is an option until it passes every benchmark below.
- The game's code keeps its own update rate. 120 FPS comes from drawing between updates, never from the experimental
  `GODHAND_FPS=120` mode, which runs the simulation twice as often.
- A subsystem (stage, characters, textures, blending, effects, HUD, menus, post effects, interpolation) counts as done when
  its comparison numbers pass in every benchmark scene, not when it looks right.
- Accuracy first: a faster path that changes a pixel beyond the threshold is not taken.
- The owner's widescreen setup is part of the game and applies to the native renderer unchanged: the 3D squeezed for the
  target shape (`GODHAND_ANAMORPHIC`), the picture stretched over the window (`PS2X_PCSX2_STRETCH=1`), and the gameplay HUD
  and icons narrowed back to their original shape (`GODHAND_HUD_ASPECT`). The first and the last are done in the game's own
  code (`cheats.cpp`: the view matrix, and the HUD pieces through `cIDBase_trans`), so they reach both renderers in the
  drawing data; the native view only has to stretch like the original does. Nothing may override these settings for the
  native view (`Start-Engine-View.cmd` used to force 16:9).

### Stage 0: benchmarks and the comparison system (before anything is replaced)

- **Comparison mode** (`GODHAND_ENGINE_COMPARE=1`): one window, the original picture on the left and the native picture on
  the right, drawn from the same game update. One screenshot holds both.
- **Accuracy numbers** per benchmark scene: mean color error, and the share of pixels that differ by more than a threshold,
  from the two halves of that screenshot (`tools/engine/compare_views.py`). The images and the difference picture are kept.
- **Vertex check** (`GODHAND_ENGINE_VERTEX_STATS=1`): for every job the native reader understands, its screen position,
  color and texture coordinates are compared with the vertices the original VU1 program kicks for the same data
  (`ps2x::vu1hooks`, `checkAgainstVu1` in `engine_capture.cpp`). Printed per kind of job as `[engine-verts]`: position error
  in pixels (mean, worst, share over half a pixel), color error as read and as drawn, alpha error, texture coordinate error,
  and how many jobs the program clipped. This is the exact measure of the vertex path; the picture numbers cover the rest.
- **Capture** with `tools/engine/compare_run.ps1 -Bin build\engine\bin -OutDir <folder>`: the scripted route into the Stage 2
  alley in comparison mode, one `c_<second>.bmp` every 4 s.
- **Speed numbers** per benchmark scene, for the original renderer and for the native one: drawn frames a second, frames over
  20 ms, and the VU1 thread's work per frame (`PS2X_DRAW_STATS`, `PS2X_MTVU_STATS`, summed up by
  `tools/engine/bench_summary.py`). Measured only on an idle PC.
- **Benchmark scenes**: the Stage 2 alley (heaviest known), a Boss Rush fight, a stage room, the title and pause menus, a
  cutscene. Each has a scripted route so runs can be repeated.

Baseline, original renderer, Stage 2 alley, on the owner's laptop (i7-8750H, RTX 2080 Max-Q), November 16, 2026: 57-60 drawn
FPS at 60 updates a second, 11-13 ms of VU1 work per frame (2.3-2.7 M VU cycles). The experimental 120 mode draws 52-59
there.

### Stage 0 results (November 16, 2026, Stage 2 alley, comparison mode at 800x450 per half)

Picture numbers on the still part of the route (seconds 60 to 84), mean color error of 255 and pixels over 24:

| Step | Mean error | Pixels over 24 |
|---|---|---|
| First run | 17.7 | 31.8% |
| Picture rectangle from the game's scissor (the view had 224 lines fixed; the 60 FPS mode draws 448) | 9.1 | 11.5% |
| Stage color factor, 48 bone matrices, character lighting, texture offsets | 9.3 | 9.7% |
| The HUD kept with its scene (the game clears again between the two) | 8.1 | 8.1% |
| Fog; the original half without the HD texture pack, so both halves show the same textures | 7.0 | 7.4% |
| The GS's texture functions, alpha test and depth compare; the programs' facing rule | 6.7 | 6.5% |
| November 17: a start (MSCAL) no longer read as a job (stale pieces of the last mesh were drawn again) | 5.7 | 4.8% |
| Fog really applied (the amount never reached the shader); the GS's own Z as depth | 4.2 | 3.0% |
| The GS's whole-number arithmetic in the shader (texture function and fog cut off, not rounded) | 3.7 | 2.9% |
| The native half drawn at the original's size (512 x 448) and stretched the same way | 3.3 | 2.5% |
| A quarter of a GS pixel left and up (measured; see below) | 1.3 | 0.7% |
| AFAIL, blend factors above 1, TEXA (found in the cutscene, see "Other screens") | 1.0-1.1 | 0.3-0.4% |

Vertex check, over a million vertices of each kind per report:

| | First run | Now |
|---|---|---|
| Stage position | mean 0.041 px, worst 0.06 | the same (the program cuts to 1/16 pixel) |
| Stage color | 4.0 | 0.0 |
| Stage texture coordinates | 0.2 | 0.00000 |
| Character position | 0.9% of vertices far off, worst over 1000 px | mean 0.041 px, worst 0.06 |
| Character color | 40 | 0.0 |
| Character alpha | 2.9 | 0.0 |
| Fog amount, stage and characters | not compared | 0.00 |
| Jobs drawn with another texture than the reader took | not compared | 0 |
| Depth (the GS's Z), stage and characters | not compared | 0.49 (the program cuts to a whole number) |

About one stage job in ten has another vertex count than the reader's: the program clipped it and kicked a fan (PRIM
0x7D instead of 0x7C, more vertices than the tag says; resumes at 0xC8 and 0x358). The GPU clips those itself; they are
not compared. Until November 17 the count was one in five: the other half were starts, for which the program kicks
nothing (see below).

Mean colors of the same regions in both halves (walls, ground, far wall, the distant dome) now agree within 0.1 to 0.8
of 255; before the fog fix the far wall was 7 to 9 brighter and the dome 8 to 11.

What the VU1 programs do, as now mirrored in `engine_capture.cpp` (addresses are VU1 data memory qwords):

- **Stage program** (image `cd8f` at 0, and at 0x2000 in every image). Constants loaded at the start: 0-3 local-to-screen
  matrix, 4-7 clip matrix, 8-10 not yet read (fog is expected there), 14 texture offset (its first two words are added to
  u and v), 15 color factor. Color out = vertex color times the factor, capped at 255, cut to an integer.
- **Character program** (images `2cfd` and `4dfe`, the loop at 0x2E0-0x4E0). Up to 48 bone matrices from address 0; 192-195
  world-to-screen; 196-199 clip matrix; 200-202 the three lights' directions as the columns of a matrix; 203 material color;
  204-206 the lights' colors; 207 ambient color; 211 texture offset; 215-216 its own scratch. The normal (bytes over 127) is
  turned by the same blend of bones as the position. Light strength i = max(0, component i of directions times normal).
  Color out = vertex color times material color times (light colors times strengths plus ambient), capped at 255, cut to an
  integer. Alpha in this loop = vertex alpha times material alpha times the ambient's w.
- **Fog.** Stage: amount = the w of address 8 plus the w of address 9 times the vertex's depth (the w of its screen
  position), kept within 0..255, cut to an integer. Characters: one amount for the batch, the w of address 201. The GS then
  draws amount times color plus (255 minus amount) times FOGCOL, when PRIM has FGE; the view's shader does the same, with
  color and fog running straight across the screen as on the GS.
- **Highlight program** (image `390a`): as the character program, and alpha is also multiplied by a shine term: the turned
  normal dotted with the direction at address 208, kept within 0..1, squared as many times as the first word of address 210
  says (6 in Stage 2, so the 64th power).
- **Facing.** The programs drop a triangle when the sign of its area on the screen does not match the winding flag of
  its last vertex (bit 0 of the position's w): kept with area above zero and the flag set, or area below zero and the flag
  clear. About half of all triangles go this way. The reader marks them (bit 14 of the flags) and the view skips them.
  Without it Gene's coat tails, an outer and an inner surface in the same place, showed the lining in rectangles.
- **How the GS draws the jobs** (all with PRIM 0x7C: strip, shaded, textured, fogged, blended). ALPHA is 0x44, source
  over, or 0x48, added. TEST is 0x517FD: alpha above 0x7F passes, a failing pixel still writes its color but not its
  depth (FB_ONLY), depth test GEQUAL; or 0x51001: the alpha test never passes, so nothing writes depth. The view's shader
  does the alpha test and TEX0's texture function in the GS's own byte values. The highlight program's textures use
  HIGHLIGHT: the vertex alpha (the shine) is added to the color and the pixel's alpha comes from the texture. Treated as
  transparency, it made Gene's arm armor disappear.
- A character program's start (MSCAL at 0) is setup only, even though the tag at TOP already names the first batch.
- The stage program's start is setup only as well: from 0 it loads its constants and ends at 0xB8; the vertices are
  processed from 0xC8, which the next MSCNT reaches (and from 0x358 for the pieces after it). At a start, TOP still holds
  a piece from two jobs ago. Reading it as a job drew that old piece again with the new mesh's matrix and texture:
  the pieces of stage floating where the original shows none. The vertex check had it all along ("another vertex
  count"): the program kicked nothing for every start. No start is read as a job now.
- Depth is the GS's own Z: the third row of the to-screen matrix over the fourth, cut to a whole number and to 24 bits as
  FTOI4 and XYZF2 keep it (checked against the kicked Z: equal). A Z below zero wraps to the top (image `5dce`'s backdrop
  meshes do this for 1 to 7% of stage vertices), and the depth buffer is 16 bits (ZBUF PSMZ16S at 0x1F00), so anything
  above 65535 is drawn at 65535, the nearest. The view uses the GS's compare (GEQUAL, GREATER, ALWAYS), an empty buffer
  of 0 and no near or far clipping of Z. Ready-made primitives carry their kicked Z; flat ones (HUD, ground shadows)
  keep the GS's test too (the HUD is sent with ALWAYS).
- The fog amount and the kicked Z ride to the shader in the vertex normal as (fog, Z, 1), because `rlNormal3f` scales
  its vector to length 1 and only ratios survive. With the fog amount alone in x, every amount above 0 arrived as 1:
  the view had no fog at all, while `GODHAND_ENGINE_FOG_TEST=1` (amount 0) still showed fog color.
- The scene is drawn into an off-screen picture and that is laid into the window. In comparison mode the picture is the
  GS's own size (512 x 448, times `PS2X_GS_SCALE`), the size the original half is drawn at before it is stretched: a
  sharper native half had been counted as error. It is cleared to the game's own clear color (1E0A0A in Stage 2).
- Where a GS coordinate lands inside a pixel was measured, not derived: a quarter of a GS pixel left and up gives the
  lowest error (1.25), none 3.3, an eighth 2.0, three eighths 1.6, half a pixel right and down 6.0, the same on both
  axes. `GODHAND_ENGINE_PIXEL_OFFSET=<x>,<y>` tries another value. Why a quarter is open: the GS samples a pixel at its
  corner and the GPU at its middle (half a pixel the other way), and the game's copy to the display frame and the way
  the original half is presented come on top.
- The shader works in whole numbers like the GS: texel and vertex color cut off, their product over 128 cut off, fog as
  (color x F + fog color x (256 - F)) / 256 cut off (only with PRIM's FGE).
- The reader runs from `ps2x::vu1hooks` (right before each VU1 run), which gives it the program image and the address the
  run starts or resumes at. Image `4dfe` has the same highlight loop from 0x500 on; no job took it in Stage 2, so it is not
  told apart yet.

Speed in comparison mode is not a benchmark: both renderers run, and the reader skins on the CPU (about 2.6 ms a frame),
the texture tracker takes 4.4 ms and the draw 3-4 ms.

Still different in the picture (November 17), from the difference pictures: moving things caught at another moment
(the fire in the tower windows, Gene's idle pose, item sparkles), a faint difference around the moon and the fire (the
glow pass below, which the view leaves out), and thin lines on the HUD bars. The stage and the HUD are otherwise dark
in the difference picture. TEX1 is not followed (the batches seen use 0x60, bilinear without mip levels, which is what
the view does). The picture numbers are only from the Stage 2 alley.
`GODHAND_ENGINE_ONLY`, `GODHAND_ENGINE_CYCLE=1` and `GODHAND_ENGINE_FOG_TEST=1` show one part of the picture or test the
fog path. `GODHAND_ENGINE_TEX_DUMP=<folder>` writes every decoded texture as a BMP, `GODHAND_ENGINE_GS_LOG=2` lists what
happens to every 2D and effect batch, and `GODHAND_ENGINE_GS_LOG=3` prints every batch in the GS's order with its whole
state for a moment from second 62 (`[engine-pass]`).

### The game's passes over the finished picture (read from the pass log, not drawn yet)

One frame in the Stage 2 alley, in the GS's order. The scene is drawn into the frame at 0x0E00 (FBP 0x70, 32-bit) with
the 16-bit depth buffer at 0x1F00 (ZBP 0xF8); the display shows the frame at 0.

1. Clear: an untextured sprite over the picture, color 1E0A0A (the fog color), Z 0, depth test ALWAYS.
2. The scene: VU1 jobs and effects. FBMSK decides per batch whether the frame's alpha is written (FF000000: kept). The
   alpha left in the frame is a mask for the glow pass.
3. Glow. Three 128-pixel buffers (FBP 0x1C8, 0x1D0, 0x1D8) are cleared. The scene is drawn into the first at quarter
   size, added (ALPHA 0x48), only where its alpha is above 0x80 (TEST 0x3080D). 25 sprites with color 0A0A0A and fixed
   alpha 0x80 (ALPHA 0x68) add the first into the second at 25 offsets, then 25 more the second into the third: two
   blurs. The third is added over the whole scene (ALPHA 0x68, color 808080, alpha kept).
4. Distance blur. The depth buffer is drawn as a 16-bit texture (PSM 0x3A) into the frame at 0x2800 (FBP 0x140). A sprite
   that reads that frame as a 16-bit picture of twice the height, 8 pixels to the right, writing only the top two bits
   (FBMSK 0x3FFF), moves depth bits into the alpha byte. Two alpha-only sprites then read that frame as an 8-bit
   texture of its alpha byte (PSM 0x1B) through a palette, with a depth test at Z 7167; the alpha goes to the display
   frame and back through a second palette at half size. The scene's color is drawn at half size next to it, copied to
   0x2C00 (FBP 0x160) and back (the blur), and finally laid over the whole scene with that per-pixel alpha (ALPHA 0x44,
   DECAL): far things get the blurred picture.
5. A full-picture blended quad with alpha 0 (the fade), Z 0 written, then the HUD (depth test ALWAYS).
6. The scene frame is copied to the display frame; a second copy one line up with color 0 adds nothing here.

How the view draws them (November 17):

- The texture tracker hands on batches into other frames and batches whose texture is a frame's picture read as 32-bit
  color (`ScreenBatch::sourceFrame`), instead of dropping them. A frame's address counts as a picture only until
  something is uploaded there: the HUD keeps textures at 0x3B00, where the third glow buffer is.
  `GODHAND_ENGINE_PASSES=0` drops them as before.
- The view keeps one off-screen picture per FRAME address, all the size of the scene's, kept between updates like GS
  memory. A job is drawn into its frame's picture, cut to its own scissor, and samples another frame's picture when its
  texture is one. Such a job is placed as the GS places it (half a pixel right and down).
- The picture's alpha is the GS's: the pixel's own alpha, never blended, written only where FBMSK allows. Blending
  multiplies the color by the pixel's alpha or ALPHA's FIX over 128 in the shader (the factor goes up to 255/128) and
  leaves the frame's share to the GPU through dual-source blending.
- The glow's steps run as the game sends them. In the Stage 2 alley and in the opening cutscene no pixel's alpha is
  above 0x80, so the glow adds nothing there and is not verified against the original yet (the mask can be looked at:
  `GODHAND_ENGINE_SHOW_ALPHA=1`; a pass buffer: `GODHAND_ENGINE_SHOW_FRAME=1c8`).
- The full-picture tint (November 24: Azel's fire, the afterimage) reads a frame's picture as 24-bit color: handed on
  as the 32-bit picture without the texel's alpha (`GODHAND_ENGINE_TINT=0`: left out). A picture read before it is
  written in an update (the display frame) changes once per update, not once per drawn frame. Results:
  NATIVE_RENDERER_PLAN.md, step 3. The alley after it: 1.89, 2.0%.
- The distance blur is not drawn: its depth-to-alpha steps (the depth buffer as a texture, the 16-bit shuffle, the
  palette lookups) are still left out, so its last step blends with alpha 0. Its batches use drawing context 2, whose
  scissor as the tracker has it is only 32 or 64 pixels wide; whether that is the game's or a tracking error is open.

### Other screens (November 17, `compare_run.ps1 -From 8 -Seconds 62`)

The route to the alley passes the logos, the title, the load menu, a loading screen and the Stage 2 opening cutscene.
Mean error per screenshot: Sofdec/ADX logos 0.9, title 0.4-0.5, load menu 0.9, cutscene 0.8-2.6, first gameplay 0.9.
What they turned up:

- AFAIL. The stage's TEST is 0x517FD (alpha above 0x7F passes, a failing pixel writes its color but not its depth) or
  0x51001 (never passes: color only). The view wrote depth for every pixel, so the see-through parts of the flame cards
  hid the fire clouds drawn behind them afterwards (cutscene frame: 15.9 -> 0.8). Groups of jobs whose alpha test can
  fail are now drawn twice: the passing pixels, then the failing ones with what AFAIL lets them write.
- TEXA: a 16-bit texel's alpha is TA1 or TA0 by its alpha bit, a 24-bit texel's is TA0 (the game sets TA0 0, TA1 0x80).
- Fades are blended quads over the whole picture (one after the clear or between the scene and the HUD, one at the end
  of the frame). They were taken for clears and never drawn. Only the unblended clear ends an update now.
- The game's frame counter moves before it copies the picture to the display frame, which split every menu frame into
  two updates. Ready-made primitives no longer end an update by frame number.

- The picture's rectangle is the one most jobs of the shown frame are cut to. It used to be the first job's: on the
  loading screen that is a step of the distance blur with a scissor 32 pixels wide, so the whole screen was drawn as a
  32-pixel strip of the logo stretched across (2.7 -> 0.02).
- The GIF observer sees a path 3 packet held back by the path 3 mask when the mask lets it through, not when the EE
  submits it (`PS2Memory::submitGifPacket`, `flushMaskedPath3Packets`). The mask is how a game times texture uploads
  against the drawing in the VIF stream; seen early, an upload reaches the tracker before the draws that still use the
  old texture. No screen compared so far changed with it, but it is the order the GS gets them in.

Loading screen 0.02 and the first seconds 0.00 since. `GODHAND_ENGINE_VU_OBJ=<file>` with `GODHAND_ENGINE_DUMP_AT=<seconds>`
writes one update's jobs with every vertex, which is what showed the strip.

### A fight (November 17)

`compare_run.ps1` with extra pad steps in `P1_EXTRA` (walk forward from second 58, punch twice a second): Gene walks up
the alley and fights the first enemies. Still frames stay at 1.0-1.3; frames with the camera moving read 3 to 18 because
the two halves are not caught at the same moment, and look the same side by side (dust, hit sparks, enemy health bars,
fire). The vertex check stays exact (1.0 M stage and 1.4 M character vertices per report) and no job goes unread: the
only jobs the reader leaves are starts, which draw nothing.

### Speed, first step (November 17)

Native view alone (`compare_run.ps1 -NativeOnly`, Stage 2 alley, maximized window 2560 x 1359), numbers from
`bench_summary.py`:

| | Drawn frames/s | Updates/s | VU thread per update | GPU draw per frame |
|---|---|---|---|---|
| Every VU1 run done (`GODHAND_ENGINE_SKIP_VU1=0`), 60 mode | 42.7 (lowest 38.8) | 42.7 | 20.5 ms | 2.4 ms |
| VU1 runs of read jobs skipped, 60 mode | 59.9 (lowest 54.0) | 59.9 | 10.8 ms | 4.9 ms |
| The same, `GODHAND_BENCH_FPS=120` (logic run twice a frame) | 73.7 (lowest 69.0) | 73.6 | 11.6 ms, 84% busy | 4.7 ms |

- A job the reader has read is drawn by the view; the VU1 program's run of it only feeds the original picture. With the
  view shown alone, the continues (MSCNT) of the five programs known to the reader are skipped
  (`ps2x::vu1hooks::Action::Skip`): 89% of all runs. Starts still run. Comparison mode and the vertex check keep every
  run, so the original stays the reference.
- What is left on the VU thread per update: the reader 3.5 ms (it skins on the CPU), the texture tracker 2.5-3.7 ms, and
  about 4.5 ms of VIF and GIF work for the original renderer underneath.
- The 120 mode is held to 74 updates a second by that thread. The owner's requirement is the other way round anyway: the
  simulation at its own rate, and the view drawing in between. For that the view needs the jobs in a form it can blend
  between two updates: matrices kept apart from the vertices (GPU skinning), then interpolation of the matrices.

### GPU skinning (November 17)

Skinned batches are skinned and lit by the view's vertex shader (`GODHAND_ENGINE_GPU_SKIN=0`: on the CPU as before).

- The reader keeps each vertex as the game sends it (`SkinVertex`: position, color before lighting, texture coordinates,
  four bone numbers and weights, normal) and the batch's data next to it (`SkinData`: the 48 bone matrices, the light
  directions and colors, material, ambient, the highlight program's shine, the fog amount). Batches of one model share
  one copy of the matrices.
- The view expands the strips into triangles in a vertex buffer of its own once per update and draws each batch with one
  call. The vertex shader repeats readSkinned's arithmetic in the same order, results cut off the same way.
- Facing is left to the GPU: a kept triangle has a screen area whose sign matches the winding flag of its last vertex, so
  the two other corners are swapped when the flag is clear, every kept triangle then turns the same way, and face
  culling drops the rest (`GODHAND_ENGINE_SKIN_CULL=back` flips it).
- With the vertex check on, the reader still does the arithmetic on the CPU for the check; the picture comes from the GPU
  path either way.

Against the original in the alley the picture reads the same as with CPU skinning (still frames 1.0-1.4, the same range
as before; Gene's idle pose moves both by more than any difference between them).

It is not faster yet. Native view alone, 60 mode: 59.9 frames a second either way; the reader went from 3.5 to 3.4 ms per
update, so the skinning arithmetic was not what it spends its time on (not profiled yet: per-job allocations, texture
snapshots and the stage's facing test are the candidates), and the draw went from 4.9 to 5.3 ms per frame (one draw call
and a set of uniforms per batch). In the 120 mode 68.8 against 73.7 frames a second. What it gives is the form the next
step needs: matrices apart from vertices, so a frame between two updates can be drawn by blending matrices.

### In-between frames (November 17)

`GODHAND_ENGINE_FPS=<n>` (120 in `Start-Engine-View.cmd`): the view draws n frames a second whatever the game's update
rate. The game runs exactly as in its 60 mode: same updates, same speed, nothing in the simulation is touched.

How a frame between two updates is drawn:

- The view keeps the last two updates. Each job of the newer one is matched with the same job of the older one
  (`markOf`, `matchJobs`): the same mesh piece has the same vertices as the game sent them (skinned batches: raw
  vertices; stage pieces: local vertices), checked in full once a candidate is found. Of several equal pieces (two
  enemies of one kind, a mesh drawn in two passes) the one nearest on the screen is taken.
- A matched job is drawn with its matrices part of the way from the older job's to its own: to-screen and clip matrix,
  and for skinned batches the 48 bone matrices and the lighting data. Vertices stay as they are, so nothing is uploaded
  for an in-between frame.
- Ready-made primitives with depth (effects, shadows, the output of VU1 programs the reader does not read) match by
  vertex count, blending and texture size; each vertex carries where it was in the update before, and the vertex shader
  moves it (`part`). The HUD and the passes over the finished picture stay at the update rate.
- Guards: a job that moved more than 128 GS pixels in one update is drawn as it is; when fewer than half of the jobs
  are found again, or the middle one moved more than 64 pixels, the update is a cut and nothing is drawn in between.
- Timing: each update gets a start time on an even beat that follows the hand-over times slowly (they jitter), and a
  frame is drawn at (now - start) / interval of the way. So the picture is one update (16.7 ms) later than without
  in-between frames: that is what drawing between two known updates costs.
  The beat (`UpdateBeat`) takes a new update rate after two hand-overs that are both far off it on the same side
  (cutscenes run at 30 updates a second), and an update never starts later than half a gap after it was handed over.
- `checkMatching` runs once at start (two equal pieces listed the other way round, a new piece, a jump) and stops the
  program if the matching is wrong. `checkBeat` does the same for the timing (60, a cutscene at 30, 60 again).

Two things had to change first, and both are on for every mode:

- Facing for stage pieces moved to the GPU (corners swapped by the winding flag, face culling), as skinned batches
  already had it: the CPU test used the newer update's matrix, which is not the in-between frame's. The reader no
  longer does that test (only for the vertex check): reader 3.4 to 2.0-2.7 ms per update, VU thread 10.8 to 6.4-6.9 ms.
- The draw path. All jobs now come from two vertex buffers filled once per update (skinned, and a plain one for stage
  pieces and ready-made primitives), a group of jobs with the same settings is one draw call, and a shader setting is
  sent only when it changes. Before, every non-skinned job went through rlgl's batch each frame: about 1,400 small
  uploads and draws, and the graphics driver took 12 to 17 ms over one frame in the alley (measured with glFinish), so
  the window could not show more than about 57 frames a second. Now 1.3-2.0 ms at 800x450 and about 4 ms at 2560x1359;
  the view's own time per frame went from 5.2 to 2.2 ms.
  (rlSetBlendMode ends rlgl's batch, which leaves no shader in use: the shader is enabled again after it. Found as an
  all-white picture and GL_INVALID_OPERATION on every uniform.)

Results, Stage 2 alley, native view alone, walking, turning and a fight (`GODHAND_ENGINE_TIMING=1`):

| | 800x450 | 2560x1359 |
|---|---|---|
| Frames shown a second | 117-119 | 117-118 |
| Game updates a second | 59.9 | 59.9 |
| Jobs found again in the update before | 85-100% | 90-100% |
| A frame's step (0.5 = even) | | 0.51, spread 0.02 |
| Frames that repeated the one before | 0-3 per second at hitches | 0-1 |

Against the original (comparison mode, in-between frames off there) the picture is unchanged by the new draw path:
quiet frames 0.82-1.08 of 255.

The Stage 2 opening cutscene (November 17; `compare_run.ps1 -NativeOnly -Cutscene` lets it play, and
`GODHAND_ENGINE_TIMING=2` prints a line per update: jobs found again, the middle job's move, cut or not):

- The cutscene runs at 30 updates a second. The view shows 116-119 frames a second from them, four per update (a
  frame's step 0.25 updates, spread 0.01), so the picture is 33 ms later there.
- All 6 camera cuts in it, the start of the cutscene and a camera jump in play afterwards were taken as cuts. At a cut
  the middle job moved 64-170 GS pixels or 1-43% of the jobs were found again (one cut: 54% found and 82 pixels); in
  every other update the middle job moved under 32 pixels and 70% or more were found. So both guards have room, but
  the 64 pixel one was close once (64.5, that cut was caught by the jobs found).
- Two faults found and fixed. The beat followed a new update rate slowly: 3 s of uneven frames (34-45 repeated
  frames a second) at the start of the cutscene. And at its end (30 back to 60) the beat ran ahead of the hand-overs,
  so each update was replaced by the next before it was shown: the picture stood still for 1.05 s. Now the longest gap
  between shown updates there is 0.12 s (the game's own), and the frames are even from the first half second.
  Evenness in play is as before (spread 0.020 before, 0.021 after).

With vsync (November 17; `compare_run.ps1 -Vsync`, 119.87 Hz screen, 800x450 window). `Start-Engine-View.cmd` now
starts the view with it.

| Stage 2 alley | vsync off | vsync on, before | vsync on, now |
|---|---|---|---|
| Frames shown a second | 117.8 | 117.6 | 119.7 (the screen's) |
| Game updates a second | 59.8 | 59.8 | 59.8 |
| A frame's step, spread | 0.023 | 0.021 | 0.019 (most half seconds 0.005-0.013) |
| Frames over 1.5 frame times, a second | 0.10 | 0.13 | 0.19 |

- Before, the view's own limit of 120 ran next to vsync and won: 118 frames on a 119.87 Hz screen, so a refresh showed
  the frame before it again more than once a second. With vsync the view now sets no limit.
- A frame's place between two updates came from the time it was drawn, which is 2-3 ms early or late, while the screen
  shows frames evenly: spread 0.049. With vsync the place now comes from an even beat over the draw times (`UpdateBeat`
  again).
- The game is not held: the view never waits for a field (`PS2X_PRESENT_SYNC=0`), and the emulated vblank locks to the
  screen at two refreshes per field.
- The cutscene with vsync: 119.8 frames a second from 30.0 updates, the same cuts, no gap over 0.13 s.
- Every run, with or without vsync, has one frame of 130-150 ms and a half second at 93-97 frames: it is the run's
  own end. At the time limit the runtime writes every thread's stack (`hangdump::dumpNow`, each thread held meanwhile).
  It is not in play (`--time-limit 0`).

Other screen rates (November 17). The only screen attached is 120 Hz, and its rate was left alone, so these are not real
60 and 144 Hz screens:

- A 60 Hz pace: vsync with a frame every two refreshes (`GODHAND_ENGINE_SWAP=2`, a test switch). It showed a fault: an
  update still waiting for its start was replaced by the next one, and with one frame per update the frames can fall
  just before the starts, so in some seconds only half of the updates were shown (24-60 a second, 204 repeated frames
  in 40 s). An update now takes its place when the next one arrives, whatever the time. After: 60.3 frames a second,
  59.7 updates shown, no repeated frame, a frame's step 0.99 updates with spread 0.05 (the driver does not hold two
  refreshes exactly: some half seconds have 61 frames). At 120 nothing changed (119.7, spread 0.016).
  In-between frames give nothing at this rate and cost up to one update of delay, so they now turn off by themselves
  when the screen is not faster than the game: the screen's rate (with vsync; else `GODHAND_ENGINE_FPS`) times the
  time between updates is at most 1.15 frames per update. Each frame then waits for its update (up to 50 ms) and shows
  it whole, as the window does without the view's own rate (`PS2X_PRESENT_SYNC`). Just showing the newest update at
  each frame would not do: two near-equal rates repeat one update and skip the next. At the 60 Hz pace in play: 59.8
  frames a second from 59.8 updates, every step 1.000 (spread 0.000), no repeated frame, 1-2 late frames in 45 s. In
  the part with 30 updates a second they come back on (60 frames from 30 updates, step 0.50), also in the cutscene. At
  120 nothing changed (119.7, spread 0.015, 0.16 late frames a second). The once-a-half-second timing line ends with
  `in-between frames on|off (n frames per update)`. After one update over about 66 ms late they are on for a few
  updates (the beat's time between updates grows past 1.15): not seen in the runs.
- 144 frames a second: `GODHAND_ENGINE_FPS=144` without vsync (raylib's limit). 140.6 frames a second from 59.7
  updates, a frame's step 0.425 updates, spread 0.023. With vsync on a 144 Hz screen the code path is the 120 Hz one;
  that was not run.

What continues what, after the owner watched it (November 17): "a few problems with certain characters geometry, some
enemies glitch out sometimes". Found with the per-update log (`GODHAND_ENGINE_TIMING=2`) in the alley fight:

- A character was matched batch by batch, each by its first vertex on the screen. A batch whose vertex is next to the
  camera crosses more than 128 pixels in one update and was left where the newer update has it while the rest of the
  character was drawn in between (183 times in 46 s of fighting), and with two enemies of one kind a batch could
  continue the other enemy's (24-100 times). Now a character is one thing: its first batch picks the older character
  by the bone matrices (the smallest change), the other batches go with that one without the distance limit, and if
  one of them has no partner the whole character stays as the newer update has it (about 30 times in 46 s).
- About 100 stage pieces an update were never continued: the game scrolls their textures, and the mark took the
  texture coordinates. They stood where the newer update has them while everything else was in between, so they shook
  against the scene when the camera moved. A stage piece is now known by its positions alone.
- A stage piece or character there is only one of is continued however far it went on the screen.
- A job still not continued takes the matrices of a continued job that has the same ones in the newer update (it helps
  little: the pieces have matrices of their own).
- In the fight now: 1,203 of 1,210 jobs continued per update (before: 1,044 of 1,111); not continued 0.9 stage pieces,
  3.5 character batches and 2.0 others. 119.7 frames a second, spread 0.016.
- `GODHAND_ENGINE_SHOW_FPS=1` (set in `Start-Engine-View.cmd`): the view's frames and the updates they show, top left.
  Maximized (2560 x 1359) in the fight: 120 frames a second from 60 updates, every second but the run's last.
- The timing line now counts the frame's draw calls: 600-660 in 350-380 groups in the fight, with the GPU 6.3 ms over
  a frame at 800 x 450 (of 8.3 ms at 120). That is the next thing to bring down.

Speed after the owner played two stages with it (November 17: "works great, but a few dips here and there randomly",
and "kinda laggy" in R1 moves like the God Stomp and in the Cobra Twist). Measured in the alley fight; the saves for the
test runs are a copy from before that play (`compare_run.ps1 -Saves`), because the route loads the test build's save.

- Where a frame's time goes, native view alone, vsync off: at 800 x 450 the GPU takes 2.7 ms over a frame, at
  2560 x 1359 3.8 ms on average and up to 6.8 ms. Without a limit the full-size fight runs at 150-230 frames a second
  and falls to 109-130 in its heaviest moments: no room left there for a close-up. With vsync it holds 120, with about
  one frame a second that takes two refreshes in those moments.
- By part (`GODHAND_ENGINE_CYCLE=1`, full size): clearing and laying the picture into the window 0.65 ms, the stage
  1.1 ms more, both character programs 0.3 ms, ready-made primitives (effects, the game's passes over the picture)
  2.0-2.5 ms with only 50-67 draw calls. That last part is the next thing to look into.
- The alpha test's second pass is left out when no pixel of the group can fail (the lowest texel alpha and the lowest
  vertex alpha, through the texture function, pass a "greater" or "not less" test): 552 draw calls a frame became 399
  and the frame 13% cheaper (4.30 to 3.76 ms with the wait for the GPU, 800 x 450). Against the original the still
  frames read 1.0 as before. `GODHAND_ENGINE_SECOND_PASS=1` draws it always.
- Two causes of dips removed, neither measured in play: the tracker's store of textures was emptied whole when it
  reached 2,048 (every texture on the screen was then read out of GS memory again at once; now only what nothing holds
  goes), and the view freed a decoded texture after 600 frames, which is five seconds at 120 (now a minute).
- The texture tracker's time is the uploads: the game sends 100 MB of texture data a second (1.8 MB an update), which
  takes 2.1-2.7 ms an update to put into the copy of GS memory; reading textures back out is under 0.4 ms
  (`GODHAND_ENGINE_TEX_STATS=1` prints both every two seconds). Not made faster yet.
- The R1 moves and the Cobra Twist could not be played by the pad script. `Start-Engine-View.cmd` now keeps the view's
  once-a-second line in `build\engine\bin\engine-view.log` (frames, updates, the longest frame, updates shown without
  frames in between), so the next play session shows what those moments are.

The owner's next session with that build (`engine-view.log`, 96 seconds in a stage, maximized, with R1 moves): "running
almost flawlessly". 119.5 frames a second on average from a steady 60 updates; 4 seconds under 118 (114, 108, 95 at the
end); three frames of 28-56 ms; 15 updates in all shown without frames in between.

- In 67 of the 96 seconds one frame ends 17-19 ms after the one before, though 120 are counted: the driver takes
  frames ahead and then holds one swap for two refreshes. Borderless fullscreen (`compare_run.ps1 -Fullscreen`) is the
  same (26 of 37 seconds against 24 of 37 in the window). With the wait for the GPU after each frame
  (`GODHAND_ENGINE_TIMING=1`) there is no such frame, and a frame's step is as even at full size as at 800 x 450
  (spread 0.017).
- Tried and taken out again: a beat over the draw times that passes over one late frame. It made the steps less even
  (spread 0.052 against 0.017, worst step 0.22 against 0.08 of an update).
- The 20-56 ms frames (found with the `[engine-hitch]` line: with `GODHAND_ENGINE_SHOW_FPS=1`, a frame that ends over
  20 ms after the one before says what it spent on matching, vertex buffers and new textures). In the alley fight at
  full size every one of them had new textures in it: 13 textures 13 ms, 2 textures 9 ms, 5 textures 8 ms, and once
  7 ms for a larger vertex buffer.
  - The decoding moved to where the tracker reads a texture out of GS memory (`TextureRef::rgba`, on the VU thread).
    That alone changed little: 2 textures still cost 9 ms.
  - The cost was sending a texture to the GPU between the frame's draw calls: 8-9 ms for the first one whatever its
    size (they are 64 x 64), the driver finishing what is queued. A new update's textures are now sent before its
    first draw call. raylib's line per texture is off (`SetTraceLogLevel(LOG_WARNING)`): into the console window
    `Start-Engine-View.cmd` opens it is slow.
  - The vertex buffers start with room for 300,000 vertices.
  - After: no long frame with textures in it. Two frames of 25-32 ms are left in a run, with 2-3 ms of them in the
    view: outside it, and at the test script's screenshots (not checked further).

Not done or not checked:

- An in-between frame cannot be compared with the original, which has none. They were looked at in screenshots (no
  torn or misplaced geometry seen); nobody has watched it move yet.
- Vsync only on the 120 Hz screen (above: what stood in for 60 and 144 Hz). Fullscreen was not run. The delay saved
  with in-between frames off was not measured (it follows from the code: an update is shown at the first frame after
  it arrives).
- Only the Stage 2 alley, its opening cutscene and the screens on the way. No other cutscene, no menus beyond passing
  through. The alley route was not run again after the beat change (the play after the cutscene was).
- Characters skinned on the CPU (`GODHAND_ENGINE_GPU_SKIN=0`) are not drawn in between.
- Vertex colors and texture coordinates of ready-made primitives are the newer update's (a fading effect steps at 60).
- A pass that reads its own last picture would run twice per update; none is known in this game.

### Next steps

0. Stage 0 above. Still to add: the other benchmark scenes (a Boss Rush fight, a stage room, the menus, a cutscene) and a
   clean speed baseline of the native view alone.
1. A scene where the glow shows, to verify it; the distance blur's depth-to-alpha steps; the HD
   texture pack on the native side. The emulated VU1 and GS work still runs underneath: turning it off is the real speed gain.
3. Draw the models natively in their own window from the capture, side by side with the game.
4. In-between frames are in (above), cuts checked in one cutscene, vsync pacing done. Left: watch them in motion.
   Build every shader before the game starts, behind a loading bar, so nothing compiles during play (owner's request).
5. Effects, the HUD, the stages, then replace the PS2 picture entirely.
6. The owner's list of final steps (renderer options, launcher, in-game menu, and three rules): docs/FINAL_STEPS.md.
