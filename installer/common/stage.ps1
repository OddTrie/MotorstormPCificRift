# Stages what both installers ship into <Stage>: the port's source with no game code or data.
# The install folder mirrors the repo root (the launcher finds it by tools\play60.ps1).
# The player's PC rebuilds recompiled\ and spu\ from their own EBOOT (installer\common\regen_*.py).
#
#   . stage.ps1; Invoke-Stage -Stage <dir> -Version 0.1.11
$ErrorActionPreference = "Stop"

function Copy-Tree([string]$from, [string]$to, [string[]]$xd = @(), [string[]]$xf = @()) {
    $a = @($from, $to, "/E", "/NJH", "/NJS", "/NP", "/NFL", "/NDL")
    if ($xd) { $a += "/XD"; $a += $xd }
    if ($xf) { $a += "/XF"; $a += $xf }
    robocopy @a | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "Copying $from failed" }
}

function Invoke-Stage([string]$Stage, [string]$Version) {
    $repo = Resolve-Path "$PSScriptRoot\..\.."
    if (Test-Path $Stage) { Remove-Item -Recurse -Force $Stage }
    New-Item -ItemType Directory -Force $Stage | Out-Null

    foreach ($f in "CMakeLists.txt", "README.md", "app.rc", "play.bat", "MotorStormLauncher.exe", "recomplauncher.json") {
        Copy-Item "$repo\$f" $Stage
    }
    Copy-Item "$repo\ps3recomp\LICENSE" "$Stage\LICENSE.txt"
    $junk = "__pycache__", ".git", ".github"
    # Backups and logs from development.
    $jf = "*.bak*", "*.pre?*", "*.orig", "*.log", "*.err", "*.mixbak", "*.diff", "*.patch", "build_log.txt"
    # Not finished, so not shipped: the trainer (its cheats do not work yet), the custom track (and the tools only it uses) and low_cpu_ai.
    $wipMods = "example_trainer", "example_custom_track", "low_cpu_ai", "test_cam_noshake", "test_poslog"
    $wipTools = "navonline.ps1", "rpk_surface.py", "rpk_props.py", "track_logic.py",
        "track_audio.py", "ppu_promote.py", "spu_promote.py", "scan_boost.py", "memscan.py", "deck_order.py"
    Copy-Tree "$repo\src" "$Stage\src" $junk $jf
    Copy-Tree "$repo\third_party" "$Stage\third_party" $junk
    Copy-Tree "$repo\assets" "$Stage\assets" $junk ($jf + "cut*.py", "tag*.py", "recomp_logo_v*.png")
    Copy-Tree "$repo\tools" "$Stage\tools" ($junk + "pydeps", "lobby", "patches") ($jf + $wipTools)
    # The toolkit: its source (the runtime CMake builds) and the SDK's lifting tools. pkg_extract.py
    # holds Sony's PKG keys and is never shipped.
    Copy-Tree "$repo\ps3recomp" "$Stage\ps3recomp" ($junk + "docs", "tests", "scratch") ($jf + "pkg_extract.py")
    Copy-Tree "$repo\ps3recomp-v0.18.0-win-x64" "$Stage\ps3recomp-v0.18.0-win-x64" ($junk + "docs") "pkg_extract.py"
    # Mods: the code only. files\ holds content built from the disc (each mod's build.py makes it).
    Copy-Tree "$repo\mods" "$Stage\mods" ($junk + $wipMods + "_cache", "test", "files") ($jf + "mods.toml", "expect.lua")
    # The docs must not mention mods that are not there.
    foreach ($f in "README.md", "mods\README.md") {
        $t = [IO.File]::ReadAllText("$Stage\$f")
        $t = $t -replace '(?m)^\| `(example_trainer|example_custom_track)` \|.*\r?\n', ''
        $t = $t -replace '(?s) `example_custom_track` shows the whole thing.*?\(passed in game\)\.', ''
        $t = $t -replace '(?m)^- \*\*Trainer\*\*:.*\r?\n', ''
        if ($t -match 'example_trainer|example_custom_track|low_cpu_ai') { throw "$f still mentions a mod that is not shipped" }
        [IO.File]::WriteAllText("$Stage\$f", $t, (New-Object Text.UTF8Encoding $false))
    }
    $mods = Get-ChildItem "$Stage\mods" -Directory | Where-Object { $_.Name -notlike "_*" } | ForEach-Object { "`"$($_.Name)`" = false" }
    Set-Content "$Stage\mods\mods.toml" (@(
        "# MotorStorm PCific Rift mods. Written by the game; edit freely while it is closed.",
        "# Mods load top to bottom: when two replace the same file, the lower one wins.",
        "# F10 in game toggles mods and cheats.", "", "[mods]") + $mods + @("", "[cheats]")) -Encoding ascii
    Set-Content "$Stage\launcher.ini" "[launcher]`r`ndisplay=`r`nfps=30`r`nvolume=100`r`nres_scale=1`r`nfxc_o3=1`r`nrecomp_logo=1`r`nfullscreen=0`r`nname=" -Encoding ascii
    # Addresses and names only: what the lifter needs besides the EBOOT.
    New-Item -ItemType Directory -Force "$Stage\analysis", "$Stage\spu", "$Stage\installer" | Out-Null
    Copy-Item "$repo\analysis\EBOOT.functions.json", "$repo\analysis\EBOOT.imports.json" "$Stage\analysis"
    # SPU workload fingerprints and names; the lifted code is regenerated.
    # edgezlib_hle.h is the port's own inflate, hooked in by regen_spu.py.
    Copy-Item "$repo\spu\spu_workloads.c", "$repo\spu\edgezlib_hle.h" "$Stage\spu"
    # game.profdata is made on the player's PC from game.proftext (by their own llvm-profdata), never shipped.
    Copy-Tree "$repo\installer\common" "$Stage\installer\common" $junk ("make_spu_recipe.py", "game.profdata")
    # Online (src/online/ms_lobby.cpp): the EOS SDK headers the build needs, the runtime DLL, Epic's
    # third-party notices, and the product's client credentials (eos.ini, copied next to the exe).
    $eos = Resolve-Path "$repo\..\EOS"
    $eosTo = "$Stage\third_party\eos-sdk"
    Copy-Tree "$eos\SDK\Include" "$eosTo\SDK\Include"
    New-Item -ItemType Directory -Force "$eosTo\SDK\Bin" | Out-Null
    Copy-Item "$eos\SDK\Bin\EOSSDK-Win64-Shipping.dll" "$eosTo\SDK\Bin"
    if (Test-Path "$eos\ThirdPartyNotices") { Copy-Tree "$eos\ThirdPartyNotices" "$eosTo\ThirdPartyNotices" }
    $ini = "$repo\build\eos.ini"
    if (-not (Select-String -Path $ini -Pattern '^ClientSecret=\S' -Quiet)) { throw "build\eos.ini has no credentials" }
    Copy-Item $ini "$Stage\eos.ini"
    Set-Content "$Stage\version.txt" $Version -Encoding ascii
    Test-Stage $Stage
}

# RecompLauncher's portable archive of a staged folder (DEVELOPERS.md in elripalda/RecompLauncher):
# recomplauncher.json at the top, and nothing the player changes, since an update unpacks over the
# game's folder: launcher.ini is written by the launcher (config "new") and mods.toml by the game.
function New-PortableCopy([string]$Stage, [string]$To) {
    if (Test-Path $To) { Remove-Item -Recurse -Force $To }
    Copy-Tree $Stage $To
    Remove-Item -Force "$To\launcher.ini", "$To\mods\mods.toml" -ErrorAction SilentlyContinue
    if (-not (Test-Path "$To\recomplauncher.json")) { throw "recomplauncher.json is missing from the stage" }
    Test-Stage $To | Out-Null
}

# No game code, no game data, no keys.
function Test-Stage([string]$Stage) {
    $Stage = (Resolve-Path $Stage).Path.TrimEnd("\\")
    $allowed = "EBOOT.functions.json", "EBOOT.imports.json"
    $bad = Get-ChildItem -Recurse -File $Stage | Where-Object {
        ($_.Name -match '^(EBOOT\..*|.*\.(iso|psarc|pkg|rap|edat|sdat|self|sprx|elf|rpk|pic)|PARAM\.SFO|pkg_extract\.py|ppu_recomp.*|spu_recomp\..*|jobmods_.*|fmod_dsp_.*|expect\.lua)$' -and $_.Name -notin $allowed) -or
        ($_.FullName.Substring($Stage.Length) -match '\\(recompiled|hdd0|hdd1|gamedata|game|fw_hle|build|_cache|lobby|fmod_dsp_[A-E])\\')
    }
    $keys = Get-ChildItem -Recurse -File $Stage -Include *.py, *.c, *.h, *.cpp, *.txt, *.json |
        Select-String -List -Pattern 'PS3_GPKG_KEY|PSP_PKG_KEY|2e7b71d7c9c9a14e|07f2c68290b50d2c' |
        Select-Object -ExpandProperty Path
    $all = @($bad.FullName) + @($keys) | Where-Object { $_ } | Sort-Object -Unique
    if ($all) { $all | Select-Object -First 20; throw "The installer must not contain game code, game data or keys (above)." }
    "Staged {0:N0} MB, no game files" -f ((Get-ChildItem -Recurse -File $Stage | Measure-Object Length -Sum).Sum / 1MB)
}
