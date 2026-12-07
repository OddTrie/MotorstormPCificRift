# Dot-source this, then: Save-GameShot <path.png>
# Saves only the game's client area (no desktop, no title bar, even if covered). Whatever is drawn
# on top of it, such as the F10 mod menu popup, is included. The game window is
# the process's largest visible top-level window, so the menu popup (which
# Get-Process can report as MainWindowHandle) is never picked by mistake.
# Returns $false when there's no game window.
Add-Type -AssemblyName System.Drawing
if (-not ('GameWin' -as [type])) {
Add-Type @'
using System; using System.Collections.Generic; using System.Runtime.InteropServices;
public static class GameWin {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
  delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  public static IntPtr Largest(uint pid) {
    IntPtr best = IntPtr.Zero; long area = 0;
    EnumWindows((h, l) => {
      uint p; GetWindowThreadProcessId(h, out p);
      if (p != pid || !IsWindowVisible(h) || IsIconic(h)) return true;
      RECT r; if (!GetClientRect(h, out r)) return true;
      long a = (long)(r.R - r.L) * (r.B - r.T);
      if (a > area) { area = a; best = h; }
      return true;
    }, IntPtr.Zero);
    return best;
  }
}
'@
}
function Save-GameShot([string]$Path, [string]$Process = "MotorStormPR", [int]$ProcId = 0) {
    if ($ProcId) { $p = Get-Process -Id $ProcId -ErrorAction SilentlyContinue }
    else { $p = Get-Process $Process -ErrorAction SilentlyContinue | Select-Object -First 1 }
    if (-not $p) { return $false }
    $h = [GameWin]::Largest([uint32]$p.Id)
    if ($h -eq [IntPtr]::Zero) { return $false }
    $r = New-Object GameWin+RECT
    if (-not [GameWin]::GetClientRect($h, [ref]$r)) { return $false }
    $w = $r.R - $r.L; $ht = $r.B - $r.T
    if ($w -le 0 -or $ht -le 0) { return $false }
    $o = New-Object GameWin+POINT
    [GameWin]::ClientToScreen($h, [ref]$o) | Out-Null
    $bmp = New-Object System.Drawing.Bitmap $w, $ht
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    # PrintWindow(PW_CLIENTONLY | PW_RENDERFULLCONTENT) reads the window's own surface, so
    # another window covering the game doesn't end up in the shot. Screen copy is the fallback.
    $hdc = $g.GetHdc(); $ok = [GameWin]::PrintWindow($h, $hdc, 3); $g.ReleaseHdc($hdc)
    if (-not $ok) { try { $g.CopyFromScreen($o.X, $o.Y, 0, 0, $bmp.Size) } catch {} }
    $g.Dispose()
    $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
    return $true
}
