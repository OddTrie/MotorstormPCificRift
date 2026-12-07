# Unattended race capture on monitor 3: auto-presses X into a race, screenshots the game
# window only (tools\gameshot.ps1) every -Every seconds into analysis\shots\<Name>\, then stops the game.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\capture_race.ps1 -Name glyphs -Seconds 70
# Extra env (TEX_DUMPCS, PAD_GLYPHS, ...) is passed through from the caller.
param([string]$Name = "cap", [int]$Seconds = 70, [double]$Every = 2, [string]$AutoCross = "18000,5,3000,120000", [string]$Hdd0Root = "", [string]$VfsRoot = "")
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Shots = Join-Path $Root "analysis\shots\$Name"
if (-not $Hdd0Root) { $Hdd0Root = Join-Path $Root "analysis\boot\hdd0-$Name" }
New-Item -ItemType Directory -Force -Path $Hdd0Root | Out-Null
New-Item -ItemType Directory -Force $Shots | Out-Null
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
. (Join-Path $PSScriptRoot "gameshot.ps1")
$scr = [System.Windows.Forms.Screen]::AllScreens | Where-Object { $_.DeviceName -eq '\\.\DISPLAY3' } | Select-Object -First 1
if (-not $scr) { throw "no DISPLAY3" }
$b = $scr.Bounds
if (-not $env:PAD_AUTO_CROSS) { $env:PAD_AUTO_CROSS = $AutoCross }
$env:PS3_WINDOW_POS = "$($b.X),$($b.Y)"
# Same race env as tools\play.ps1 (the race FIFO needs SEMAPHORE_ACQUIRE waits).
if (-not $env:GCM_SEMA_ACQUIRE) { $env:GCM_SEMA_ACQUIRE = "1" }
if (-not $env:GCM_SEMA_ACQUIRE_MS) { $env:GCM_SEMA_ACQUIRE_MS = "2000" }
if (-not $env:PS3_VERBOSE) { $env:PS3_VERBOSE = "0" }
if (-not $env:PS3_VOLUME) { $env:PS3_VOLUME = "10" }
# Prefer the extracted game tree, which avoids depending on the Storage module.
$iso = $null; $mounted = $false
$disc = Join-Path $Root "analysis\disc-extracted"
# -VfsRoot F:\ uses a mounted disc (the extracted tree has no audio folder: races are silent).
if ($VfsRoot) { $vfs = $VfsRoot }
elseif (Test-Path -LiteralPath (Join-Path $disc "PS3_GAME\USRDIR")) { $vfs = $disc }
else {
    $iso = (Get-ChildItem -Path $Root -Filter "MotorStorm - Pacific Rift*.dec.iso" | Select-Object -First 1).FullName
    if (-not $iso) { throw "no extracted disc tree or MotorStorm - Pacific Rift*.dec.iso in $Root" }
    try { Import-Module Storage -ErrorAction Stop }
    catch { throw "Windows could not load the Storage module needed to mount '$iso'. The extracted-tree fallback was not found at '$disc'. Extract the disc to analysis\disc-extracted and rerun. Storage error: $($_.Exception.Message)" }
    $img = Get-DiskImage -ImagePath $iso
    if (-not $img.Attached) { $img = Mount-DiskImage -ImagePath $iso -PassThru; $mounted = $true }
    $letter = ($img | Get-Volume).DriveLetter
    if (-not $letter) { throw "mounted MotorStorm disc has no drive letter" }
    $vfs = "${letter}:\"
}
$job = Start-Job -ArgumentList $Root, $Name, ($Seconds + 15), $vfs, $Hdd0Root -ScriptBlock {
    param($r, $n, $s, $v, $h)
    & (Join-Path $r "tools\run_boot.ps1") -Name $n -Seconds $s -Screen 3 -VfsRoot $v -Hdd0Root $h
}
$t0 = Get-Date; $k = 0; $fpsSamples = [System.Collections.Generic.List[string]]::new()
while (((Get-Date) - $t0).TotalSeconds -lt $Seconds) {
    Start-Sleep -Milliseconds ([int]($Every * 1000))
    Save-GameShot (Join-Path $Shots ("{0:D3}.png" -f $k)) | Out-Null
    $gp = Get-Process MotorStormPR -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($gp) { $fpsSamples.Add(("{0:N2}`t{1}" -f ((Get-Date) - $t0).TotalSeconds, $gp.MainWindowTitle)) }
    $k++
}
Get-Process MotorStormPR -ErrorAction SilentlyContinue | Stop-Process -Force
Wait-Job $job -Timeout 30 | Out-Null; Receive-Job $job; Remove-Job $job -Force
if ($mounted) { Dismount-DiskImage -ImagePath $iso | Out-Null }
Set-Content -LiteralPath (Join-Path $Root "analysis\boot\$Name.fps.tsv") -Value (@("seconds`twindow_title") + $fpsSamples) -Encoding utf8
"shots: $k in $Shots; FPS samples: $($fpsSamples.Count)"
