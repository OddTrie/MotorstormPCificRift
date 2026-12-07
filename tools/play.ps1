# Play: mount the ISO, run the game at full volume in a normal window, unmount on exit.
#   play.bat  (or: powershell -NoProfile -ExecutionPolicy Bypass -File tools\play.ps1)
param([int]$Volume = 100)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$iso = (Get-ChildItem -Path $Root -Filter "MotorStorm - Pacific Rift*.dec.iso" | Select-Object -First 1).FullName
if (-not $iso) { throw "no 'MotorStorm - Pacific Rift*.dec.iso' in $Root" }

$img = Get-DiskImage -ImagePath $iso
$mounted = $false
if (-not $img.Attached) { $img = Mount-DiskImage -ImagePath $iso -PassThru; $mounted = $true }
try {
    $drive = ($img | Get-Volume).DriveLetter
    if (-not $drive) { throw "ISO mounted but has no drive letter" }
    $env:PS3_VFS_ROOT = "${drive}:\"
    $env:PS3_HDD0_ROOT = Join-Path $Root "hdd0"; New-Item -ItemType Directory -Force $env:PS3_HDD0_ROOT | Out-Null
    $env:PS3_HDD1_ROOT = Join-Path $Root "hdd1"; New-Item -ItemType Directory -Force $env:PS3_HDD1_ROOT | Out-Null
    $env:PS3_TITLE = "MotorStormPR"
    $env:PS3_VOLUME = "$Volume"
    $env:PS3_VERBOSE = "0"
    $logs = Join-Path $Root "analysis\play"; New-Item -ItemType Directory -Force $logs | Out-Null
    "MotorStorm PR: disc ${drive}:, volume $Volume%, logs in $logs"
    # Debug console: write a command to debug.txt, read debug.txt.out. Each race load
    # (any events/*.race but default.race) gets an automatic `threads` dump at +45s and +120s,
    # and `cap 500 4 90` captures the first race frames (>= 500 draws) to analysis\play\rsxcap.
    $dbg = Join-Path $logs "debug.txt"
    Remove-Item $dbg, "$dbg.out" -ErrorAction SilentlyContinue
    $env:PS3_DEBUG = $dbg
    $env:RSX_CAP_DIR = Join-Path $logs "rsxcap"
    # Shader dumps are opt-in: set VP_DUMPALL=1 and/or FP_PICK=<hex addresses>
    # before launching. FP_PICK also forces address-keyed pipeline caching,
    # preventing equivalent fragment programs from sharing their PSOs.
    # Race crash (2026-11-04): the RSX must wait on SEMAPHORE_ACQUIRE. The race FIFO acquires a
    # label, then runs a 180-word placeholder an SPU fills once it releases that label; walking
    # past it unfilled lands mid-command and the FIFO derails (JUMP to 0x1F800000, resync, crash).
    if (-not $env:GCM_SEMA_ACQUIRE) { $env:GCM_SEMA_ACQUIRE = "1" }
    if (-not $env:GCM_SEMA_ACQUIRE_MS) { $env:GCM_SEMA_ACQUIRE_MS = "2000" }
    $errLog = Join-Path $logs "play.err.log"
    $watch = Start-Job -ArgumentList $errLog, $dbg -ScriptBlock {
        param($errLog, $dbg)
        $seen = 0; $due = @(); $cap = $null; $rw = $null
        while ($true) {
            Start-Sleep 5
            $n = 0
            try { $n = @(Select-String -Path $errLog -Pattern "events/(?!default)\w+\.race'" -EA Stop).Count } catch {}
            if ($n -gt $seen) { $seen = $n; $now = Get-Date; $due += $now.AddSeconds(45), $now.AddSeconds(120)
                # PLAY_NOCAP=1: skip the race capture and rwatch (they stall the render thread).
                if (-not $env:PLAY_NOCAP) { $cap = $now.AddSeconds(5); $rw = $now.AddSeconds(30) } }
            if ($cap -and $cap -le (Get-Date)) { Set-Content $dbg "cap 500 4 90" -Encoding ascii; $cap = $null; Start-Sleep 1 }
            # Who touches the adaptation targets (07EBA600, 02903600 in local memory)?
            if ($rw -and $rw -le (Get-Date)) { Set-Content $dbg "rwatch C7EBA600 C2903600" -Encoding ascii; $rw = $null; Start-Sleep 1 }
            foreach ($t in @($due | Where-Object { $_ -le (Get-Date) })) {
                Set-Content $dbg "threads" -Encoding ascii
                $due = @($due | Where-Object { $_ -ne $t })
            }
        }
    }
    $p = Start-Process -FilePath (Join-Path $Root "build\MotorStormPR.exe") `
        -ArgumentList "`"$(Join-Path $Root 'game\EBOOT.elf')`"" -WorkingDirectory $Root -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $logs "play.out.log") `
        -RedirectStandardError  (Join-Path $logs "play.err.log")
    $p.WaitForExit()
    "exited ($($p.ExitCode))"
} finally {
    if ($watch) { Stop-Job $watch; Remove-Job $watch }
    if ($mounted) { Dismount-DiskImage -ImagePath $iso | Out-Null }
}
