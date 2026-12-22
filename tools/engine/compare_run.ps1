# Comparison run (docs/ENGINE.md, stage 0): starts the test build with the original picture in the left half of the window and
# the native renderer in the right half, plays the scripted route into the Stage 2 alley, and saves the window's inside as
# c_<second>.bmp every 4 s from second 56 (-From <second>: earlier, for the title screen, the menus and the loading screens). tools\engine\compare_views.py turns those into accuracy numbers.
#   powershell -File tools\engine\compare_run.ps1 -Bin build\engine\bin -OutDir <folder> [-Seconds 96] [-Saves <memcards folder>] [-NativeOnly | -Pcsx2Only]
# -Fullscreen: the window starts borderless over the whole screen and is left at that size (for pacing numbers; screenshots then are the whole screen).
param([string]$Bin, [string]$OutDir, [int]$Seconds = 96, [string]$Saves = "", [int]$HalfWidth = 800, [int]$Height = 450, [int]$From = 56, [int]$Every = 4, [switch]$NativeOnly, [switch]$Pcsx2Only, [switch]$Cutscene, [switch]$Vsync, [switch]$Fullscreen)
if (-not (Test-Path "$Bin\Level Die.exe")) { "ABORT: no Level Die.exe in $Bin"; exit 1 }
$Bin = (Resolve-Path $Bin).Path
if (Get-Process godhand -ErrorAction SilentlyContinue) { "ABORT: game running"; exit 1 }
New-Item -ItemType Directory -Force "$OutDir\mc" | Out-Null
# The run uses a copy of the saves, so a test never changes the real ones.
if (-not $Saves) { $Saves = "$Bin\memcards" }
Copy-Item "$Saves\*" "$OutDir\mc" -Recurse -Force
$steps = @()
foreach ($t in 12,14,16,18,20,22,24) { $b = if ($t % 4 -eq 0) { 'start' } else { 'cross' }; $steps += "${t}:${b}:0.2" }
foreach ($t in 28,30,32,34,36,38,40,42) { $steps += "${t}:cross:0.2" }
if (-not $Cutscene) { foreach ($t in 46,50,54) { $steps += "${t}:start:0.1" } } # -Cutscene: the Stage 2 opening plays to its end
if ($env:P1_EXTRA) { $steps += $env:P1_EXTRA }
# PAD_SCRIPT_ONLY: this button list instead of the route above (time:button:seconds, comma-separated).
if ($env:PAD_SCRIPT_ONLY) { $steps = $env:PAD_SCRIPT_ONLY -split ',' }
$env:PS2X_PAD_SCRIPT = ($steps | Where-Object { $_ }) -join ','; $env:GODHAND_MC_DIR = "$OutDir\mc"; $env:GODHAND_CONTROLS_FILE = "$OutDir\controls.ini"
# 60 updates a second unless GODHAND_BENCH_FPS says otherwise (120: the experimental mode that runs the logic twice a frame).
$env:GODHAND_SPLASH = '0' # the splash would be the first window found and sized
$env:GODHAND_START_FULLSCREEN = if ($Fullscreen) { '1' } else { '0' }; $env:GODHAND_FPS = if ($env:GODHAND_BENCH_FPS) { $env:GODHAND_BENCH_FPS } else { '60' }
# Both renderers on, side by side, each stretched to its half. The FPS text would only be on the original half: off.
$env:GODHAND_ENGINE_CAPTURE = '1'; $env:GODHAND_ENGINE_OVERLAY = '0'; $env:GODHAND_ENGINE_VIEW = '1'
# -NativeOnly: the native renderer alone in the window, for speed numbers (tools/engine/bench_summary.py on compare.log).
$env:GODHAND_ENGINE_COMPARE = if ($NativeOnly) { '0' } else { '1' }
# -Pcsx2Only: PCSX2's renderer alone, no native view (the baseline the native view is measured against).
if ($Pcsx2Only) { $env:GODHAND_ENGINE_CAPTURE = '0'; $env:GODHAND_ENGINE_VIEW = '0'; $env:GODHAND_ENGINE_COMPARE = '0' }
# The original half without the HD texture pack: the native half reads the game's own textures, and the two must show the
# same ones to be compared (GODHAND_COMPARE_HD=1 keeps the pack on).
if ($env:GODHAND_COMPARE_HD -ne '1') { $env:PS2X_PCSX2_TEXTURES = '0' }
$env:PS2X_PCSX2_STRETCH = '1'; $env:PS2X_SHOW_FPS = '0'; $env:PS2X_PCSX2_VSYNC = '0'; $env:PS2X_VSYNC = if ($Vsync) { '1' } else { '0' } # -Vsync: the window waits for the screen
$p = Start-Process "$Bin\Level Die.exe" -ArgumentList '--window' -WorkingDirectory $Bin -RedirectStandardError "$OutDir\compare.log" -RedirectStandardOutput "$OutDir\compare.log.out" -PassThru
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class CmpWin {
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int w, int t, uint f);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref P p);
  public struct R { public int L, T, Rt, B; } public struct P { public int X, Y; } }
"@
$start = Get-Date
for ($i = 0; $i -lt 30 -and $p.MainWindowHandle -eq 0; $i++) { Start-Sleep 1; $p.Refresh() }
$h = $p.MainWindowHandle
# Size the window so its inside is exactly 2 x HalfWidth by Height (the frame's own size is measured, not assumed).
$insideWidth = if ($NativeOnly -or $Pcsx2Only) { $HalfWidth } else { 2 * $HalfWidth } # one picture, or two side by side
$c = New-Object CmpWin+R # also needed with -Fullscreen, where the sizing below is skipped
if (-not $Fullscreen) {
[void][CmpWin]::SetWindowPos($h, [IntPtr](-1), 40, 40, $insideWidth + 16, $Height + 39, 0x0)
$w = New-Object CmpWin+R; $c = New-Object CmpWin+R
[void][CmpWin]::GetWindowRect($h, [ref]$w); [void][CmpWin]::GetClientRect($h, [ref]$c)
$frameW = ($w.Rt - $w.L) - $c.Rt; $frameH = ($w.B - $w.T) - $c.B
[void][CmpWin]::SetWindowPos($h, [IntPtr](-1), 40, 40, $insideWidth + $frameW, $Height + $frameH, 0x0) }
for ($s = $From; $s -lt ($Seconds - 3); $s += $Every) {
  while (((Get-Date) - $start).TotalSeconds -lt $s) { Start-Sleep -Milliseconds 200 }
  if ($p.HasExited) { break }
  [void][CmpWin]::GetClientRect($h, [ref]$c); $o = New-Object CmpWin+P; [void][CmpWin]::ClientToScreen($h, [ref]$o)
  if ($c.Rt -lt 2 -or $c.B -lt 1) { continue }
  $bmp = New-Object System.Drawing.Bitmap $c.Rt, $c.B, ([System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
  $g = [System.Drawing.Graphics]::FromImage($bmp); $g.CopyFromScreen($o.X, $o.Y, 0, 0, $bmp.Size); $g.Dispose()
  $bmp.Save((Join-Path $OutDir "c_$s.bmp"), [System.Drawing.Imaging.ImageFormat]::Bmp); $bmp.Dispose()
}
# The game has no time limit of its own: the run is stopped here at -Seconds.
while (-not $p.HasExited -and ((Get-Date) - $start).TotalSeconds -lt $Seconds) { Start-Sleep -Milliseconds 200 }
if (-not $p.HasExited) { [void]$p.CloseMainWindow(); $p.WaitForExit(10000) | Out-Null }
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
"exit: $($p.HasExited)"
