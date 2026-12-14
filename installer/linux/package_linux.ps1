# Builds the Linux installer, MotorStormPR-<version>-linux-x64.run, and the same files as a portable
# .tar.xz for RecompLauncher, MotorStormPR-<version>-linux-x64.tar.xz, in installer\dist.
# A .run is a small sh header plus a tar.gz of the staged source (common\stage.ps1: no game code,
# data or keys). Running it unpacks to a temp folder and runs installer/linux/install.sh.
# Scripts are started with bash explicitly, since Windows tar keeps no executable bits.
#
#   powershell -ExecutionPolicy Bypass -File package_linux.ps1 [-Version 0.1.11]
param([string]$Version = "0.1.11")
$ErrorActionPreference = "Stop"

$installer = Resolve-Path "$PSScriptRoot\.."
$stage = Join-Path $installer "out\stage\linux"
$dist = Join-Path $installer "dist"
. "$installer\common\stage.ps1"
Write-Host "== Staging $stage"
Invoke-Stage -Stage $stage -Version $Version
# Windows-only pieces stay out; the Windows build script stays too (harmless, small).
# MotorStormLauncher.exe stays: launch.sh --launcher runs it under Proton (the Launcher menu entry).
Remove-Item -Force "$stage\play.bat" -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$stage\installer\linux" | Out-Null
foreach ($f in "build_game.sh", "install.sh", "launch.sh", "join_split.sh", "uninstall.sh", "xwin-toolchain.cmake", "setup.py", "pytools.py", "MotorStormPR.sh") {
    # LF line endings: bash rejects CRLF.
    $t = [IO.File]::ReadAllText("$PSScriptRoot\$f") -replace "`r`n", "`n"
    [IO.File]::WriteAllText("$stage\installer\linux\$f", $t, (New-Object Text.UTF8Encoding $false))
}
# RecompLauncher's program, at the top of the folder: --prepare builds, otherwise it plays.
Move-Item "$stage\installer\linux\MotorStormPR.sh" "$stage\MotorStormPR.sh"
Test-Stage $stage | Out-Null

Write-Host "== Packing"
New-Item -ItemType Directory -Force $dist | Out-Null
$tgz = Join-Path $installer "out\linux.tar.gz"
& "$env:SystemRoot\System32\tar.exe" -czf $tgz -C $stage .
if ($LASTEXITCODE) { throw "tar failed" }
$header = @'
#!/bin/sh
# MotorStorm PCific Rift installer. Options go to install.sh (--help: see installer/linux/install.sh).
set -e
T=$(mktemp -d "${TMPDIR:-/tmp}/motorstorm-pr.XXXXXX")
trap 'rm -rf "$T"' EXIT
L=$(awk '/^__ARCHIVE__$/{print NR + 1; exit 0}' "$0")
tail -n +"$L" "$0" | tar -xzf - -C "$T"
bash "$T/installer/linux/install.sh" "$@"
exit $?
__ARCHIVE__
'@
# The here-string drops its last newline; the archive must start on the line after the marker.
$header = ($header -replace "`r`n", "`n") + "`n"
$run = Join-Path $dist "MotorStormPR-$Version-linux-x64.run"
$fs = [IO.File]::Create($run)
try {
    $h = [Text.Encoding]::ASCII.GetBytes($header)
    $fs.Write($h, 0, $h.Length)
    $b = [IO.File]::ReadAllBytes($tgz)
    $fs.Write($b, 0, $b.Length)
} finally { $fs.Close() }
Remove-Item $tgz
"Built {0} ({1:N0} MB)" -f $run, ((Get-Item $run).Length / 1MB)

# RecompLauncher doesn't run installers: the same files as a .tar.xz with recomplauncher.json at the
# top. MotorStormPR.sh --prepare builds the game (build_game.sh), and MotorStormPR.sh plays it.
Write-Host "== Portable tarball"
$portable = Join-Path $installer "out\portable\linux"
New-PortableCopy -Stage $stage -To $portable
$py = (Get-Command python -ErrorAction SilentlyContinue).Source
if (-not $py) { throw "Python is needed to pack the .tar.xz (installer\linux\pack_tarball.py)." }
$txz = Join-Path $dist "MotorStormPR-$Version-linux-x64.tar.xz"
& $py -I "$PSScriptRoot\pack_tarball.py" $portable $txz
if ($LASTEXITCODE) { throw "pack_tarball.py failed" }
"Built {0} ({1:N0} MB)" -f $txz, ((Get-Item $txz).Length / 1MB)
