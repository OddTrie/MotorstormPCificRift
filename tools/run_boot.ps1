# One boot test: run minimised with a timeout, logs to analysis/boot/, kill the PID we started.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_boot.ps1 -Name run01 -Seconds 60
param([string]$Name = "run", [int]$Seconds = 60, [string]$VfsRoot = "F:\", [string]$Hdd0Root = "", [switch]$NoMute, [switch]$Mute, [int]$Screen = 0, [string]$Volume = "1", [int]$OffsetX = 0)
# Muting the PC is opt-in (-Mute): the user asked on 2026-11-02 not to have their PC muted.
if (-not $Mute) { $NoMute = $true }
$Root = Split-Path -Parent $PSScriptRoot
$Out  = Join-Path $Root "analysis\boot"
New-Item -ItemType Directory -Force $Out | Out-Null

if (-not $env:PS3_VOLUME) { $env:PS3_VOLUME = $Volume }; "volume: $($env:PS3_VOLUME)%"
if ($NoMute) { "mute: skipped (-NoMute)" } else {
$m = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "mute.ps1")
"mute: $m"
if ($m -notmatch "muted=True$") { throw "could not confirm mute; not running" }
}

$env:PS3_VFS_ROOT = $VfsRoot
# /dev_hdd0 must be writable host storage: under the ISO it reports 0 KB free
# and MotorStorm loops on "insufficient space on the HDD (52MB)".
if (-not $Hdd0Root) { $Hdd0Root = Join-Path $Root "hdd0" }
New-Item -ItemType Directory -Force $Hdd0Root | Out-Null
$env:PS3_HDD0_ROOT = $Hdd0Root
"hdd0: $Hdd0Root"
# /dev_hdd1 is the game's scratch cache (it copies kab_plain.ttf there with
# O_CREAT); unset, it maps onto the read-only ISO and the font never opens.
$Hdd1Root = Join-Path $Root "hdd1"
New-Item -ItemType Directory -Force $Hdd1Root | Out-Null
$env:PS3_HDD1_ROOT = $Hdd1Root
# No Sony firmware here: /dev_flash/sys/external/flashMP3.pic comes from our own
# stand-in (tools/make_flashmp3_stub.py). MS_MP3_HLE=skip runs the stub as-is,
# =decode lets the runtime replace it with the minimp3 host decoder; unset = old
# behaviour (file missing, Multistream fails its MP3 init).
if ($env:MS_MP3_HLE -and -not $env:PS3_DEV_FLASH) {
    $Fw = Join-Path $Root "fw_hle\dev_flash"
    if (-not (Test-Path (Join-Path $Fw "sys\external\flashMP3.pic"))) {
        & C:\Python314\python.exe -I (Join-Path $PSScriptRoot "make_flashmp3_stub.py") | Out-Null
    }
    $env:PS3_DEV_FLASH = $Fw
    # Multistream (SPU image 1) loads its DSP/codec plugins into BSS at runtime
    # (LS 0x35F10..0x38AD0) and calls them through a table; no lift can exist,
    # so let the runtime interpret them instead of ending the job (run21).
    if (-not $env:SPU_INTERP_UNLIFTED) { $env:SPU_INTERP_UNLIFTED = "1" }
    "mp3: MS_MP3_HLE=$env:MS_MP3_HLE dev_flash=$Fw interp_unlifted=$env:SPU_INTERP_UNLIFTED"
}
$env:PS3_TITLE = "MotorStormPR"
$env:PS3_STDIO_UNBUFFERED = "1"
# -Screen N: the game creates its window late, so tell it where to open it.
Remove-Item Env:PS3_WINDOW_POS -ErrorAction SilentlyContinue
if ($Screen) {
    Add-Type -AssemblyName System.Windows.Forms
    $all = [System.Windows.Forms.Screen]::AllScreens
    if ($Screen -le $all.Count) { $b = $all[$Screen - 1].Bounds; $env:PS3_WINDOW_POS = "$($b.X + 40 + $OffsetX),$($b.Y + 40)" }
}
# The exe is a console program, so Start-Process gave it an empty console window
# that sat next to the game. Run it through a cmd with CREATE_NO_WINDOW instead:
# the console stays hidden, the redirects still write the logs, and the game
# window shows as usual. $p is the cmd; its exit code is the game's.
$Exe = Join-Path $Root "build\MotorStormPR.exe"
$si = New-Object System.Diagnostics.ProcessStartInfo
$si.FileName = $env:ComSpec
$si.Arguments = "/d /s /c `"`"$Exe`" `"$(Join-Path $Root 'game\EBOOT.elf')`" 1>`"$(Join-Path $Out "$Name.out.log")`" 2>`"$(Join-Path $Out "$Name.err.log")`"`""
$si.WorkingDirectory = $Root
$si.UseShellExecute = $false
$si.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($si)
$gid = $null
for ($i = 0; $i -lt 40 -and -not $gid -and -not $p.HasExited; $i++) {
    $gid = (Get-CimInstance Win32_Process -Filter "ParentProcessId=$($p.Id) AND Name='MotorStormPR.exe'" -ErrorAction SilentlyContinue | Select-Object -First 1).ProcessId
    if (-not $gid) { Start-Sleep -Milliseconds 250 }
}
"pid=$gid (cmd $($p.Id), hidden console)"
# -Screen N: show the game window on monitor N; otherwise minimise it.
if ($gid) {
    if ($Screen) { & (Join-Path $PSScriptRoot "movewin.ps1") -ProcId $gid -Screen $Screen -OffsetX $OffsetX }
    else { & (Join-Path $PSScriptRoot "movewin.ps1") -ProcId $gid -Minimize }
}
if (-not $p.WaitForExit($Seconds * 1000)) {
    "timeout after $Seconds s; stopping pid $gid"
    if ($gid) { Stop-Process -Id $gid -Force -ErrorAction SilentlyContinue }
    if (-not $p.WaitForExit(10000)) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
} else { "exit code: $($p.ExitCode)" }
if (-not $NoMute) {
$m2 = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "mute.ps1")
"mute after: $m2"
}
