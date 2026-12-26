# Builds the Windows installer, MotorStormPR-<version>-windows-x64-setup.exe, and the same files as a
# portable zip for RecompLauncher, MotorStormPR-<version>-windows-x64.zip, in installer\dist.
# Stages the port's source (common\stage.ps1, which checks no game code, data or keys go in),
# adds build_game.ps1 and runs Inno Setup 6 (winget install JRSoftware.InnoSetup).
#
#   powershell -ExecutionPolicy Bypass -File package_windows.ps1 [-Version 0.1.17]
param([string]$Version = "0.1.17")
$ErrorActionPreference = "Stop"

$installer = Resolve-Path "$PSScriptRoot\.."
$stage = Join-Path $installer "out\stage\windows"
$dist = Join-Path $installer "dist"
$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw "Inno Setup 6 was not found (winget install JRSoftware.InnoSetup)." }

. "$installer\common\stage.ps1"
Write-Host "== Staging $stage"
Invoke-Stage -Stage $stage -Version $Version
New-Item -ItemType Directory -Force "$stage\installer\windows" | Out-Null
Copy-Item "$PSScriptRoot\build_game.ps1" "$stage\installer\windows"
Test-Stage $stage | Out-Null

Write-Host "== Inno Setup"
New-Item -ItemType Directory -Force $dist | Out-Null
# Antivirus scanning the half-written setup.exe can make ISCC fail (EndUpdateResource); a retry passes.
for ($try = 1; $try -le 3; $try++) {
    & $iscc /Q "/DAppVersion=$Version" "/DStage=$stage" "/DOutputDir=$dist" "$PSScriptRoot\MotorStorm.iss"
    if ($LASTEXITCODE -eq 0) { break }
    if ($try -lt 3) { Write-Warning "ISCC failed (attempt $try of 3), retrying..."; Start-Sleep -Seconds 3 }
}
if ($LASTEXITCODE -ne 0) { throw "ISCC failed. If it says EndUpdateResource, exclude $dist from your antivirus." }
Get-ChildItem "$dist\MotorStormPR-$Version-windows-x64-setup.exe" | ForEach-Object { "Built {0} ({1:N0} MB)" -f $_.FullName, ($_.Length / 1MB) }

# RecompLauncher doesn't run installers: the same files as a portable zip, recomplauncher.json at the
# top. MotorStormLauncher.exe --prepare builds the game (build_game.ps1), and the same exe plays it.
Write-Host "== Portable zip"
$portable = Join-Path $installer "out\portable\windows"
New-PortableCopy -Stage $stage -To $portable
$zip = Join-Path $dist "MotorStormPR-$Version-windows-x64.zip"
Remove-Item $zip -ErrorAction SilentlyContinue
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($portable, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
"Built {0} ({1:N0} MB)" -f $zip, ((Get-Item $zip).Length / 1MB)
