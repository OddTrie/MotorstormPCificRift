# Restores the main window of process -ProcId and moves it to the top-left of monitor -Screen (1-based, Screen.AllScreens order).
# -TitleLike: instead, move the first window of any process whose title matches (e.g. the console host).
# -Minimize: just minimise that window (used when no -Screen is given).
param([int]$ProcId, [int]$Screen = 3, [int]$WaitSeconds = 60, [string]$TitleLike = "", [switch]$Minimize, [int]$OffsetX = 0)
Add-Type -AssemblyName System.Windows.Forms
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class W {
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
}
'@
$all = [System.Windows.Forms.Screen]::AllScreens
if ($Screen -lt 1 -or $Screen -gt $all.Count) { "movewin: no screen $Screen"; exit 1 }
$b = $all[$Screen - 1].Bounds
$h = [IntPtr]::Zero
for ($i = 0; $i -lt $WaitSeconds * 4; $i++) {
  if ($TitleLike) { $p = Get-Process | Where-Object { $_.MainWindowTitle -like $TitleLike } | Select-Object -First 1 }
  else { $p = Get-Process -Id $ProcId -ErrorAction SilentlyContinue
         if (-not $p) { "movewin: process gone"; exit 1 } }
  if (-not $p) { Start-Sleep -Milliseconds 250; continue }
  if ($p.MainWindowHandle -ne [IntPtr]::Zero) { $h = $p.MainWindowHandle; break }
  Start-Sleep -Milliseconds 250
}
if ($h -eq [IntPtr]::Zero) { "movewin: no window"; exit 1 }
if ($Minimize) { [W]::ShowWindow($h, 7) | Out-Null; "movewin: minimised"; exit 0 }   # SW_SHOWMINNOACTIVE
[W]::ShowWindow($h, 9) | Out-Null   # SW_RESTORE
[W]::SetWindowPos($h, [IntPtr]::Zero, $b.X + $OffsetX, $b.Y, 0, 0, 0x0001 -bor 0x0004 -bor 0x0010) | Out-Null  # NOSIZE|NOZORDER|NOACTIVATE
"movewin: moved to screen $Screen ($($b.X),$($b.Y))"
