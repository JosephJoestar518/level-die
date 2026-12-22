# Scripted test run: starts the game in a window with a pad script, takes screenshots every 4 s from 56 s on, and keeps the
# log. Settings come from the environment (GODHAND_*, PS2X_*). P1_EXTRA adds pad steps for player 1.
#   powershell -File tools\test\scripted_run.ps1 -Bin build\engine\bin -OutDir <folder> -Seconds 90 [-Saves <memcards folder>]
param([string]$Bin, [string]$OutDir, [int]$Seconds = 92, [string]$Saves = "")
if (-not (Test-Path "$Bin\Level Die.exe")) { "ABORT: no Level Die.exe in $Bin"; exit 1 }
$Bin = (Resolve-Path $Bin).Path
$log = "$OutDir\fight.log"
if (Get-Process godhand -ErrorAction SilentlyContinue) { "ABORT: game running"; exit 1 }
New-Item -ItemType Directory -Force "$OutDir\mc" | Out-Null
# The run uses a copy of the saves, so a test never changes the real ones.
if (-not $Saves) { $Saves = "$Bin\memcards" }
Copy-Item "$Saves\*" "$OutDir\mc" -Recurse -Force
$steps = @()
foreach ($t in 12,14,16,18,20,22,24) { $b = if ($t % 4 -eq 0) { 'start' } else { 'cross' }; $steps += "${t}:${b}:0.2" }
foreach ($t in 28,30,32,34,36,38,40,42) { $steps += "${t}:cross:0.2" }
foreach ($t in 46,50,54) { $steps += "${t}:start:0.1" }
if ($env:P1_EXTRA) { $steps += $env:P1_EXTRA }
$env:PS2X_PAD_SCRIPT = ($steps | Where-Object { $_ }) -join ','; $env:GODHAND_MC_DIR = "$OutDir\mc"; $env:GODHAND_CONTROLS_FILE = "$OutDir\controls.ini"
$env:GODHAND_SPLASH = '0' # the splash would be the first window found and sized
$env:PS2X_PACING_STATS = '1'; $env:GODHAND_START_FULLSCREEN = '0'
$p = Start-Process "$Bin\Level Die.exe" -ArgumentList '--window' -WorkingDirectory $Bin -RedirectStandardError $log -RedirectStandardOutput "$log.out" -PassThru
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class W3 { [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int w, int t, uint f); [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r); public struct R { public int L, T, Rt, B; } }
"@
$start = Get-Date
for ($i = 0; $i -lt 30 -and $p.MainWindowHandle -eq 0; $i++) { Start-Sleep 1; $p.Refresh() }
[void][W3]::SetWindowPos($p.MainWindowHandle, [IntPtr](-1), 40, 40, 1000, 760, 0x0)
for ($s = 56; $s -lt ($Seconds - 3); $s += 4) {
  while (((Get-Date) - $start).TotalSeconds -lt $s) { Start-Sleep -Milliseconds 200 }
  $r = New-Object W3+R; [void][W3]::GetWindowRect($p.MainWindowHandle, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.Rt - $r.L), ($r.B - $r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp); $g.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size); $g.Dispose()
  $bmp.Save((Join-Path $OutDir "s_$s.png")); $bmp.Dispose()
}
# The game has no time limit of its own: the run is stopped here at -Seconds.
while (-not $p.HasExited -and ((Get-Date) - $start).TotalSeconds -lt $Seconds) { Start-Sleep -Milliseconds 200 }
if (-not $p.HasExited) { [void]$p.CloseMainWindow(); $p.WaitForExit(10000) | Out-Null }
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
"exit: $($p.HasExited)"
