# Builds MotorStorm PCific Rift on the player's PC from their own disc. The installer runs it
# (and so does the "Rebuild game" shortcut). Nothing from the game ships with the installer:
#   1. Get the decrypted EBOOT.elf: the player's own file (-Eboot), or the disc's EBOOT.BIN
#      decrypted with the official RPCS3 (downloaded, run with --decrypt, then deleted).
#   2. Check it is the tested BCES00129 EBOOT (SHA-256).
#   3. Lift the SPU and PPU code from it (installer\common\regen_*.py, checked against hashes).
#   4. Configure and build with clang-cl (Visual Studio C++ tools).
# Prints "STEP text" and "PROGRESS n" lines for the installer's progress page.
#
#   powershell -ExecutionPolicy Bypass -File build_game.ps1 -Disc <folder or .iso> [-Eboot <EBOOT.elf>] [-Background]
param(
    [string]$Disc = "",
    [string]$Eboot = "",
    [switch]$Background,
    [string]$Root = (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
)
$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
$EbootSha = "bbb7fe2545e54847483439f59cda54e907db23a111d7afe9a1b655624886b287"
$PythonUrl = "https://www.python.org/ftp/python/3.12.7/python-3.12.7-embed-amd64.zip"
$SevenZipUrl = "https://www.7-zip.org/a/7zr.exe"
$Rpcs3Api = "https://api.github.com/repos/RPCS3/rpcs3-binaries-win/releases/latest"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Step([string]$t, [int]$p) { Write-Host "STEP $t"; Write-Host "PROGRESS $p" }
$work = Join-Path $Root "installer\work"
New-Item -ItemType Directory -Force $work, "$Root\game" | Out-Null
if ($Background) { (Get-Process -Id $PID).PriorityClass = "BelowNormal" }

# ---- Disc
if ($Disc) {
    if (-not (Test-Path -LiteralPath $Disc)) { throw "Disc not found: $Disc" }
    # A .iso: copy only PS3_GAME (the game's data) into game\disc, so the image can be deleted.
    # PS3_UPDATE (Sony's console firmware) and the rest of the image are not needed.
    $copy = Join-Path $Root "game\disc"
    if ((Test-Path -LiteralPath $Disc -PathType Leaf) -and $Disc -match '\.iso$') {
        if (-not (Test-Path (Join-Path $copy "PS3_GAME\USRDIR"))) {
            Step "Copying the game data out of the disc image" 1
            $img = Get-DiskImage -ImagePath (Resolve-Path -LiteralPath $Disc).Path
            $mine = $false
            if (-not $img.Attached) { $img = Mount-DiskImage -ImagePath $img.ImagePath -PassThru; $mine = $true }
            try {
                $src = ($img | Get-Volume).DriveLetter + ":\PS3_GAME"
                if (-not (Test-Path "$src\USRDIR")) { throw "The .iso holds no PS3_GAME folder (it must be a decrypted image)." }
                $tmp = "$copy.tmp"
                if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
                robocopy $src "$tmp\PS3_GAME" /E /NFL /NDL /NJH /NJS /NP /R:2 /W:1 | Out-Null
                if ($LASTEXITCODE -ge 8) { throw "Copying the game data failed (robocopy $LASTEXITCODE)" }
                if (Test-Path $copy) { Remove-Item -Recurse -Force $copy }
                Move-Item $tmp $copy
            } finally { if ($mine) { Dismount-DiskImage -ImagePath $img.ImagePath | Out-Null } }
        }
        Write-Host "The game data is now in $copy. You can delete $Disc to get the space back."
        $Disc = $copy
    }
    Set-Content (Join-Path $Root "disc.txt") $Disc -Encoding utf8
} elseif (Test-Path (Join-Path $Root "disc.txt")) {
    $Disc = (Get-Content (Join-Path $Root "disc.txt") -TotalCount 1).Trim()
}

# ---- Python (the lifting tools need only its standard library)
$py = Join-Path $Root "tools\python\python.exe"
if (-not (Test-Path $py)) {
    Step "Downloading Python" 1
    $zip = Join-Path $work "python.zip"
    Invoke-WebRequest $PythonUrl -OutFile $zip -UseBasicParsing
    Expand-Archive $zip (Join-Path $Root "tools\python") -Force
    Remove-Item $zip
}

# ---- EBOOT.elf
$elf = Join-Path $Root "game\EBOOT.elf"
function Test-Eboot([string]$p) { (Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLower() -eq $EbootSha }
if ((Test-Path $elf) -and (Test-Eboot $elf)) {
    Step "Game executable already present" 3
} elseif ($Eboot) {
    Step "Checking your EBOOT.elf" 3
    if (-not (Test-Eboot $Eboot)) { throw "That EBOOT.elf is not the BCES00129 (Europe) executable this port is built from." }
    Copy-Item -LiteralPath $Eboot $elf -Force
} else {
    if (-not $Disc) { throw "No disc given (-Disc) and no EBOOT.elf (-Eboot)." }
    $mounted = $null
    try {
        $tree = $Disc
        # A file in the disc folder (PS3_DISC.SFB at its root) stands for the folder.
        if ((Test-Path -LiteralPath $Disc -PathType Leaf) -and $Disc -notmatch '\.iso$') { $tree = Split-Path -Parent $Disc }
        elseif (Test-Path -LiteralPath $Disc -PathType Leaf) {
            $img = Get-DiskImage -ImagePath (Resolve-Path -LiteralPath $Disc).Path
            if (-not $img.Attached) { $img = Mount-DiskImage -ImagePath $img.ImagePath -PassThru; $mounted = $img }
            $tree = ($img | Get-Volume).DriveLetter + ":\"
        }
        if ((Split-Path -Leaf $tree) -eq "PS3_GAME") { $tree = Split-Path -Parent $tree }
        $bin = Join-Path $tree "PS3_GAME\USRDIR\EBOOT.BIN"
        if (-not (Test-Path -LiteralPath $bin)) { throw "$bin not found. Pick the disc folder that holds PS3_GAME, or a decrypted .iso." }
        $dec = Join-Path $work "decrypt"
        if (Test-Path $dec) { Remove-Item -Recurse -Force $dec }
        New-Item -ItemType Directory -Force "$dec\rpcs3" | Out-Null
        Copy-Item -LiteralPath $bin "$dec\EBOOT.BIN"
    } finally { if ($mounted) { Dismount-DiskImage -ImagePath $mounted.ImagePath | Out-Null } }

    Step "Downloading RPCS3 to decrypt EBOOT.BIN" 2
    $rel = Invoke-RestMethod $Rpcs3Api -UseBasicParsing -Headers @{ "User-Agent" = "recomp-installer" }
    $asset = $rel.assets | Where-Object { $_.name -like "*.7z" } | Select-Object -First 1
    if (-not $asset) { throw "No RPCS3 Windows build found in the latest release." }
    Invoke-WebRequest $asset.browser_download_url -OutFile "$dec\rpcs3.7z" -UseBasicParsing
    Invoke-WebRequest $SevenZipUrl -OutFile "$dec\7zr.exe" -UseBasicParsing
    & "$dec\7zr.exe" x -y "-o$dec\rpcs3" "$dec\rpcs3.7z" | Out-Null
    if ($LASTEXITCODE) { throw "Unpacking RPCS3 failed" }
    Step "Decrypting EBOOT.BIN" 3
    $p = Start-Process "$dec\rpcs3\rpcs3.exe" -ArgumentList "--decrypt", "`"$dec\EBOOT.BIN`"" -WorkingDirectory "$dec\rpcs3" -Wait -PassThru -WindowStyle Hidden
    $out = Get-ChildItem $dec -Filter "EBOOT.elf" -Recurse | Select-Object -First 1
    if (-not $out) { throw "RPCS3 did not write EBOOT.elf (exit $($p.ExitCode))." }
    if (-not (Test-Eboot $out.FullName)) { throw "The decrypted EBOOT is not the BCES00129 (Europe) executable this port is built from." }
    Copy-Item $out.FullName $elf -Force
    Remove-Item -Recurse -Force $dec
}

# ---- Lift
Step "Writing the MP3 decoder stand-in" 4
$flash = Join-Path $Root "fw_hle\dev_flash\sys\external"
New-Item -ItemType Directory -Force $flash | Out-Null
& $py -I (Join-Path $Root "tools\make_flashmp3_stub.py") (Join-Path $flash "flashMP3.pic")
if ($LASTEXITCODE) { throw "make_flashmp3_stub failed" }
$common = Join-Path $Root "installer\common"
$sdkTools = Join-Path $Root "ps3recomp-v0.18.0-win-x64\tools"
$srcTools = Join-Path $Root "ps3recomp\tools"
Step "Lifting the SPU code" 5
& $py -I "$common\regen_spu.py" $Root $elf $sdkTools
if ($LASTEXITCODE) { throw "Lifting the SPU code failed" }
Write-Host "PROGRESS 10"
& $py -I "$common\regen_ppu.py" $Root $elf $sdkTools $srcTools
if ($LASTEXITCODE) { throw "Lifting the PPU code failed" }
Write-Host "PROGRESS 25"

# ---- Configure
Add-Type -Namespace W -Name K -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint f);'
$avx2 = [W.K]::IsProcessorFeaturePresent(40)
$opt = if ($avx2) { "ON" } else { "OFF" }
$cores = [Environment]::ProcessorCount
$ramGb = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)
# The lifted files are ~150k lines each; clang needs ~3 GB per job on them.
$jobs = [Math]::Max(1, [Math]::Min($cores, [int]($ramGb / 3)))
if ($Background) { $jobs = [Math]::Max(1, [int]($jobs / 2)) }
Step "Configuring the build ($jobs jobs, AVX2 $opt)" 26
$b = Join-Path $Root "build"
# Files dated in the future (installed by 0.1.1 west of UTC+1, or copied from a PC with a clock
# ahead) make ninja regenerate build.ninja forever: "still dirty after 100 tries". Date them now.
$now = Get-Date
Get-ChildItem $Root -Recurse -File -Force -ErrorAction SilentlyContinue |
    Where-Object { $_.LastWriteTime -gt $now } |
    ForEach-Object { try { $_.LastWriteTime = $now } catch {} }
# The speed profile ships as text: an indexed .profdata from a newer LLVM (VS 2026) cannot be read
# by an older clang (VS 2022), so the player's own llvm-profdata writes it. Without it the game
# still builds, only slower. It goes where 0.1.0 shipped its .profdata, the path older build
# folders were configured with, so tools\build.cmd keeps working on them.
$prof = Join-Path $common "game.profdata"
cmd /c "call `"$Root\tools\vsenv.cmd`" && llvm-profdata merge `"$common\game.proftext`" -o `"$prof`" > `"$work\profdata.log`" 2>&1"
if ($LASTEXITCODE) {
    Write-Host "The speed profile could not be read (installer\work\profdata.log): building without it."
    Remove-Item $prof -ErrorAction SilentlyContinue
    $pgo = "-DPORT_PROFILE_MODE=OFF"
} else { $pgo = "-DPORT_PROFILE_MODE=USE `"-DPORT_PROFILE_DATA=$prof`"" }
$cfg ="-S `"$Root`" -B `"$b`" -G Ninja -DCMAKE_BUILD_TYPE=Port -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl " +
       "-DPORT_ENABLE_SPU=ON -DPORT_ENABLE_EOS=ON -DPORT_SPU_AVX2=$opt -DPORT_PPU_FMA=$opt -DPORT_PPU_VMX_FMA4=$opt -DPORT_THINLTO_SPU=ON -DPORT_SPU_NATIVE_RZ=$opt " +
       "-DPORT_SPU_ASSUME_RZ=$opt -DPORT_SPU_HASWELL_TUNE=$opt $pgo"
cmd /c "call `"$Root\tools\vsenv.cmd`" && cmake $cfg > `"$work\configure.log`" 2>&1"
if ($LASTEXITCODE) { Get-Content "$work\configure.log" -Tail 30; throw "Configuring the build failed (installer\work\configure.log)" }

# ---- Build: ninja's [n/total] becomes PROGRESS 27..99
Step "Compiling (this is the long part)" 27
$last = -1
cmd /c "call `"$Root\tools\vsenv.cmd`" && cmake --build `"$b`" -j $jobs --target MotorStormPR 2>&1" | ForEach-Object {
    Add-Content "$work\build.log" $_
    if ($_ -match '^\[(\d+)/(\d+)\]') {
        $p = 27 + [int](72 * [int]$Matches[1] / [int]$Matches[2])
        if ($p -ne $last) { Write-Host "PROGRESS $p"; $last = $p }
    } elseif ($_ -match 'error|FAILED') { Write-Host $_ }
}
if ($LASTEXITCODE -or -not (Test-Path "$b\MotorStormPR.exe")) { throw "The build failed (installer\work\build.log)" }

# The game links the MSVC runtime dynamically; put it next to the exe so no redistributable is needed.
$vs = (cmd /v:on /c "call `"$Root\tools\vsenv.cmd`" && echo !VCToolsRedistDir!" | Select-Object -Last 1).Trim()
$crt = Get-ChildItem "$vs\x64\Microsoft.VC*.CRT" -Directory -ErrorAction SilentlyContinue | Select-Object -Last 1
if ($crt) { Copy-Item "$($crt.FullName)\*.dll" $b -Force }
# Online: the EOS credentials go next to the exe (the SDK DLL is copied there by the build).
if (Test-Path "$Root\eos.ini") { Copy-Item "$Root\eos.ini" $b -Force }
Step "Done" 100
