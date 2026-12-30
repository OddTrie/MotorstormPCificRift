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
#
# RecompLauncher's setup step (MotorStormLauncher.exe --prepare) adds:
#   -Machine     print "progress <0..1> <text>" lines, "wrong-input game <why>" for a bad disc, and
#                the reason for a failure last
#   -IfNeeded    "progress 1 Already built" and stop when build\MotorStormPR.exe is this version's
#   -CopyDisc    copy a disc folder's PS3_GAME into game\disc too, so the game plays without it
#   -NewDisc     the player picked this disc now (the launcher): copy an .iso again even when a copy is there
#   -InstallVs   install Visual Studio Build Tools with the C++ tools when they are missing
#   -AskVs       (the launcher) stop with exit code 3 when they are missing, before anything else
param(
    [string]$Disc = "",
    [string]$Eboot = "",
    [switch]$Background,
    [switch]$Machine,
    [switch]$IfNeeded,
    [switch]$CopyDisc,
    [switch]$NewDisc,
    [switch]$InstallVs,
    [switch]$AskVs,
    [string]$Root = (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))
)
$ErrorActionPreference = "Stop"
if ($Machine) { [Console]::OutputEncoding = New-Object Text.UTF8Encoding $false }
# -Machine: the reason goes last, in one line (RecompLauncher shows a failed step's last lines).
trap { if ($Machine) { Write-Host "Building the game failed: $($_.Exception.Message)"; exit 1 } else { break } }
$ProgressPreference = "SilentlyContinue"
$EbootSha = "bbb7fe2545e54847483439f59cda54e907db23a111d7afe9a1b655624886b287"
$PythonUrl = "https://www.python.org/ftp/python/3.12.7/python-3.12.7-embed-amd64.zip"
$SevenZipUrl = "https://www.7-zip.org/a/7zr.exe"
$Rpcs3Api = "https://api.github.com/repos/RPCS3/rpcs3-binaries-win/releases/latest"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$script:stepText = ""
function Prog([int]$p) {
    if ($Machine) { Write-Host ("progress {0} {1}" -f ($p / 100).ToString("0.00", [Globalization.CultureInfo]::InvariantCulture), $script:stepText) }
    else { Write-Host "PROGRESS $p" }
}
function Step([string]$t, [int]$p) { $script:stepText = $t; if (-not $Machine) { Write-Host "STEP $t" }; Prog $p }
# A disc the player picked that is wrong: RecompLauncher marks the pick and asks again.
# The game's code needs AVX2, so stop before anything is copied or downloaded. Windows before 10 2004 does not
# report AVX2, so there it is not taken for a missing one. MSPR_CPU_TEST=old: a test pretends it is missing.
Add-Type -Namespace W -Name K -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint f);'
function Test-Cpu {
    if ($env:MSPR_CPU_TEST -ne "old" -and ([W.K]::IsProcessorFeaturePresent(40) -or [Environment]::OSVersion.Version.Build -lt 19041)) { return }
    $cpu = try { "$((Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0').ProcessorNameString)".Trim() } catch { "unknown" }
    throw "This PC's processor ($cpu) isn't supported, so the game can't be built here. It needs a processor with AVX2."
}
function Stop-Input([string]$why) { if ($Machine) { Write-Host "wrong-input game $why" }; throw $why }
# Remove-Item -Recurse on a big tree fails now and then ("directory is not empty") while
# antivirus, the search indexer or an Explorer window still holds a file in it: retry, then rd.
function Remove-Tree([string]$Path, [switch]$Soft) {
    for ($i = 0; ($i -lt 5) -and (Test-Path -LiteralPath $Path); $i++) {
        if ($i) { Start-Sleep -Seconds 2 }
        try { Remove-Item -LiteralPath $Path -Recurse -Force -ErrorAction Stop } catch {}
        if (Test-Path -LiteralPath $Path -PathType Container) { cmd /c "rd /s /q `"$Path`" 2>nul" }
    }
    if (Test-Path -LiteralPath $Path) {
        $msg = "Could not delete $Path : a file in it is in use (an Explorer window, antivirus or the search indexer). Close it, or restart the PC, and run Rebuild game again."
        if ($Soft) { Write-Host $msg } else { throw $msg }
    }
}
# A dump made to a FAT32 drive (multiMAN, webMAN) splits each file over 4 GB into name.66600,
# name.66601, ... The game opens the whole file (ms2.psarc), so join the parts back, then delete them.
# tools\play60.ps1 has a copy of this, for installs built before it.
function Join-SplitDump([string]$Dir) {
    foreach ($f in @(Get-ChildItem -LiteralPath $Dir -Recurse -File -Filter "*.66600" -ErrorAction SilentlyContinue)) {
        $base = $f.FullName.Substring(0, $f.FullName.Length - 6)
        if (Test-Path -LiteralPath $base) { continue }
        $parts = @(); for ($i = 0; $i -lt 100; $i++) { $p = $base + ".666" + $i.ToString("00"); if (-not (Test-Path -LiteralPath $p)) { break }; $parts += $p }
        $total = ($parts | ForEach-Object { (Get-Item -LiteralPath $_).Length } | Measure-Object -Sum).Sum
        Write-Host "Joining the $($parts.Count) parts of $base (a FAT32 dump splits files over 4 GB)"
        $tmp = "$base.joining"
        try {
            $out = [IO.File]::Create($tmp)
            try { foreach ($p in $parts) { $in = [IO.File]::OpenRead($p); try { $in.CopyTo($out, 4MB) } finally { $in.Close() } } } finally { $out.Close() }
            if ((Get-Item -LiteralPath $tmp).Length -ne $total) { throw "short file" }
        } catch {
            Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
            throw "Could not join the parts of $base ($($_.Exception.Message)). It needs $([Math]::Ceiling($total / 1GB)) GB free on that drive."
        }
        Move-Item -LiteralPath $tmp $base
        foreach ($p in $parts) { Remove-Item -LiteralPath $p -Force }
    }
}
# The newest RPCS3 build's .7z. GitHub's API answers 60 questions an hour per internet connection, which
# RecompLauncher, a shared connection or a VPN can use up: then its download page says the same.
function Get-Rpcs3Url {
    try {
        $rel = Invoke-RestMethod $Rpcs3Api -UseBasicParsing -Headers @{ "User-Agent" = "recomp-installer" }
        $a = $rel.assets | Where-Object { $_.name -like "*.7z" } | Select-Object -First 1
        if ($a) { return $a.browser_download_url }
    } catch { Write-Host "GitHub's API did not answer ($($_.Exception.Message)): using its download page." }
    $r = Invoke-WebRequest "https://github.com/RPCS3/rpcs3-binaries-win/releases/latest" -UseBasicParsing
    $tag = ($r.BaseResponse.ResponseUri.AbsolutePath -split "/")[-1]
    $page = (Invoke-WebRequest "https://github.com/RPCS3/rpcs3-binaries-win/releases/expanded_assets/$tag" -UseBasicParsing).Content
    if ($page -match 'href="(/RPCS3/rpcs3-binaries-win/releases/download/[^"]+\.7z)"') { return "https://github.com" + $Matches[1] }
    throw "No RPCS3 Windows build found in the latest release."
}
$elf = Join-Path $Root "game\EBOOT.elf"
function Test-Eboot([string]$p) { (Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLower() -eq $EbootSha }
# Refuses a disc whose EBOOT.BIN cannot be used, before its data is copied or anything is downloaded.
# True: it is already decrypted (a plain ELF).
function Test-DiscEboot([string]$bin) {
    # The disc's own ID: another disc is refused before it is written to disc.txt.
    $sfo = Join-Path (Split-Path -Parent (Split-Path -Parent $bin)) "PARAM.SFO"
    if (Test-Path -LiteralPath $sfo) {
        $ids = [regex]::Matches([Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($sfo)), '\b[BN][CLP][A-Z]{2}[0-9]{5}\b') | ForEach-Object { $_.Value } | Select-Object -Unique
        if ($ids -and $ids -notcontains "BCES00129") {
            Stop-Input "This is another disc ($($ids -join ', ')). The port needs the European MotorStorm Pacific Rift, BCES00129."
        }
    }
    $hdr = New-Object byte[] 0x100
    $fs = [IO.File]::OpenRead($bin)
    try { $n = $fs.Read($hdr, 0, $hdr.Length) } finally { $fs.Close() }
    $magic = [Text.Encoding]::ASCII.GetString($hdr, 0, 4)
    if ($magic -eq "$([char]0x7F)ELF") {
        if (-not (Test-Eboot $bin)) { Stop-Input "This is not the European disc (BCES00129) this port is built from." }
        return $true
    }
    if ($magic -ne "SCE$([char]0)") {
        Stop-Input "The disc's EBOOT.BIN is not readable as a PS3 executable. Most often the disc image is still encrypted (Redump .iso dumps are, even though their files show up): decrypt the .iso with its disc key (the .dkey from the same dump) and pick the decrypted .iso. Otherwise the dump is damaged or incomplete: dump the disc again."
    }
    # The SELF's app info says what kind of executable it is: type 8 is a PSN (NPDRM) one, which
    # needs a license key RPCS3 asks for on a console nobody sees.
    $be = { param([int]$o, [int]$len) $v = [uint64]0; for ($i = 0; $i -lt $len; $i++) { $v = ($v -shl 8) -bor $hdr[$o + $i] }; $v }
    $ai = [long](& $be 0x28 8)
    $selfType = if ($ai -gt 0 -and $ai + 16 -le $n) { [int](& $be ($ai + 12) 4) } else { 0 }
    if ($selfType -eq 8) { Stop-Input "This EBOOT.BIN is from a PSN (download) copy. The port is built from the European disc, BCES00129." }
    return $false
}
# Stops when a drive has less than this many GB free.
function Test-Space([string]$Path, [int]$Need, [string]$What) {
    if ($Path -notmatch '^[A-Za-z]:') { return }   # a network folder: not known
    $free = (New-Object IO.DriveInfo $Path.Substring(0, 1)).AvailableFreeSpace / 1GB
    if ($free -lt $Need) { throw ("Not enough space: drive {0} has {1:N1} GB free, and about $Need GB is needed. $What on that drive." -f $Path.Substring(0, 2).ToUpper(), $free) }
}
$work = Join-Path $Root "installer\work"
New-Item -ItemType Directory -Force $work, "$Root\game" | Out-Null
if ($Background) { (Get-Process -Id $PID).PriorityClass = "BelowNormal" }

if (-not (Test-Path "$Root\build\MotorStormPR.exe") -and -not (Test-Path "$Root\game\disc\PS3_GAME\USRDIR")) { Test-Space $Root 12 "The game is built" }

# ---- Disc
if (-not ($IfNeeded -and (Test-Path "$Root\build\MotorStormPR.exe"))) { Test-Cpu }

# Is this version built already? build\build-version.txt is written only once a build has finished.
$b = Join-Path $Root "build"
$stamp = Join-Path $b "build-version.txt"
$version = if (Test-Path "$Root\version.txt") { (Get-Content "$Root\version.txt" -TotalCount 1).Trim() } else { "dev" }
$isBuilt = $IfNeeded -and (Test-Path "$b\MotorStormPR.exe") -and (Test-Path $stamp) -and
    ((Get-Content $stamp -TotalCount 1).Trim() -eq $version)

# ---- Microsoft's C++ tools (clang-cl, CMake, Ninja), from any Visual Studio 2022 or newer
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsParts = "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "Microsoft.VisualStudio.Component.VC.CMake.Project", "Microsoft.VisualStudio.Component.VC.Llvm.Clang"
function Find-Vs([switch]$WithCpp) {
    if (-not (Test-Path $vswhere)) { return $null }
    $a = @("-nologo", "-latest", "-products", "*", "-version", "[17.0,", "-format", "json")
    if ($WithCpp) { $a += "-requires"; $a += $vsParts }
    $j = & $vswhere @a | Out-String
    if (-not $j.Trim()) { return $null }
    @(ConvertFrom-Json $j) | Select-Object -First 1
}
# The launcher asks the player before anything is copied, then runs this again with -InstallVs.
if ($AskVs -and -not $InstallVs -and -not $isBuilt -and -not (Find-Vs -WithCpp)) {
    Write-Host "Building needs Microsoft's C++ tools, and they are not installed."
    exit 3
}

if ($Disc) {
    if (-not (Test-Path -LiteralPath $Disc)) { Stop-Input "Not found: $Disc" }
    $Disc = (Resolve-Path -LiteralPath $Disc).Path
    $iso = (Test-Path -LiteralPath $Disc -PathType Leaf) -and $Disc -match '\.iso$'
    if (-not $iso) {
        # A file in the disc folder (PS3_DISC.SFB at its root) stands for the folder, and so does its PS3_GAME.
        if (Test-Path -LiteralPath $Disc -PathType Leaf) { $Disc = Split-Path -Parent $Disc }
        if ((Split-Path -Leaf $Disc) -eq "PS3_GAME") { $Disc = Split-Path -Parent $Disc }
        if (-not (Test-Path -LiteralPath (Join-Path $Disc "PS3_GAME\USRDIR\EBOOT.BIN"))) {
            Stop-Input "That folder holds no PS3_GAME\USRDIR\EBOOT.BIN. Pick the disc folder (the one with PS3_GAME in it) or a decrypted .iso."
        }
        [void](Test-DiscEboot (Join-Path $Disc "PS3_GAME\USRDIR\EBOOT.BIN"))
    }
    # A disc drive (an .iso the player mounted, or a real one) is copied like an .iso: its letter is
    # gone after a restart.
    if (-not $iso -and $Disc -match '^[A-Za-z]:' -and (New-Object IO.DriveInfo $Disc.Substring(0, 1)).DriveType -eq "CDRom") { $CopyDisc = $true }
    # A .iso (or, with -CopyDisc, a folder): copy only PS3_GAME (the game's data) into game\disc, so
    # the game plays without the player's copy. PS3_UPDATE (Sony's console firmware) is not needed.
    $copy = Join-Path $Root "game\disc"
    if ($iso -or $CopyDisc) {
        # A copy is already there: kept, unless it is another disc's (a bad .iso picked before this one)
        # or the player picked the disc again in the launcher (-NewDisc: the copy may be damaged).
        $done = Test-Path (Join-Path $copy "PS3_GAME\USRDIR")
        if ($NewDisc -or -not ($done -and (Test-Path $elf) -and (Test-Eboot $elf))) {
            $mine = $false; $img = $null
            try {
                if ($iso) {
                    Step "Checking the disc image" 1
                    $img = Get-DiskImage -ImagePath $Disc
                    if (-not $img.Attached) { $img = Mount-DiskImage -ImagePath $img.ImagePath -PassThru; $mine = $true }
                    $src = ($img | Get-Volume).DriveLetter + ":\PS3_GAME"
                    if (-not (Test-Path "$src\USRDIR")) { Stop-Input "The .iso holds no PS3_GAME folder. It must be a decrypted image." }
                } else {
                    Step "Checking your disc folder" 1
                    $src = Join-Path $Disc "PS3_GAME"
                }
                $bin = "$src\USRDIR\EBOOT.BIN"
                if (-not (Test-Path -LiteralPath $bin)) { Stop-Input "The disc has no PS3_GAME\USRDIR\EBOOT.BIN. The dump is incomplete: dump the disc again." }
                [void](Test-DiscEboot $bin)
                $old = "$copy\PS3_GAME\USRDIR\EBOOT.BIN"
                if ($NewDisc -or -not ($done -and (Test-Path $old) -and (Get-FileHash -LiteralPath $old).Hash -eq (Get-FileHash -LiteralPath $bin).Hash)) {
                    Step "Copying the game data from your disc" 1
                    $tmp = "$copy.tmp"
                    Remove-Tree $tmp
                    robocopy $src "$tmp\PS3_GAME" /E /NFL /NDL /NJH /NJS /NP /R:2 /W:1 | Out-Null
                    if ($LASTEXITCODE -ge 8) { throw "Copying the game data failed (robocopy $LASTEXITCODE). Is the drive full?" }
                    Remove-Tree $copy
                    Move-Item $tmp $copy
                }
            } finally { if ($mine) { Dismount-DiskImage -ImagePath $img.ImagePath | Out-Null } }
        }
        Write-Host "The game data is now in $copy. You can delete $Disc to get the space back."
        $Disc = $copy
    }
    Set-Content (Join-Path $Root "disc.txt") $Disc -Encoding utf8
} elseif (Test-Path (Join-Path $Root "disc.txt")) {
    $Disc = (Get-Content (Join-Path $Root "disc.txt") -TotalCount 1).Trim()
} elseif (Test-Path "$Root\game\disc\PS3_GAME\USRDIR\EBOOT.BIN") {
    $Disc = "$Root\game\disc"   # game\disc brought over from another copy of the port
}
if ($Disc -and $Disc -notmatch '\.iso$') {
    $t = $Disc
    if (Test-Path -LiteralPath $t -PathType Leaf) { $t = Split-Path -Parent $t }
    if ((Split-Path -Leaf $t) -eq "PS3_GAME") { $t = Split-Path -Parent $t }
    if (Test-Path -LiteralPath (Join-Path $t "PS3_GAME")) { Join-SplitDump (Join-Path $t "PS3_GAME") }
}

# ---- Already built? RecompLauncher runs its setup step again after every release.
# build\build-version.txt is written only once a build has finished, and removed before one starts.
if ($isBuilt) {
    if ($Machine) { Write-Host "progress 1 Already built" } else { Step "Already built" 100 }
    exit 0
}
Test-Cpu

# Said before anything is downloaded. Installed only once the disc is known to be right: it takes several GB.
if (-not $InstallVs -and -not (Find-Vs -WithCpp)) {
    throw "Building needs Microsoft's C++ tools (Visual Studio Build Tools 2022 with the C++ build tools and the Clang compiler), and they are not installed." +
        $(if (-not $Machine) { " Press Build game in MotorStormLauncher.exe: it installs them for you. In the Visual Studio Installer they are 'Desktop development with C++' and 'C++ Clang tools for Windows'." })
}

# ---- EBOOT.elf
if ((Test-Path $elf) -and (Test-Eboot $elf)) {
    Step "Game executable already present" 3
} elseif ($Eboot) {
    Step "Checking your EBOOT.elf" 3
    if (-not (Test-Eboot $Eboot)) { throw "That EBOOT.elf is not the BCES00129 (Europe) executable this port is built from." }
    Copy-Item -LiteralPath $Eboot $elf -Force
} else {
    if (-not $Disc) { throw "No game disc is set. Press Game disc... in MotorStormLauncher.exe and pick your decrypted .iso, or PS3_DISC.SFB in your disc folder (or give it here with -Disc)." }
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
        if (-not (Test-Path -LiteralPath $bin)) { Stop-Input "$bin not found. Pick the disc folder that holds PS3_GAME, or a decrypted .iso." }
        $dec = Join-Path $work "decrypt"
        # A locked leftover from an earlier run is left alone: decrypt in a fresh folder instead.
        Remove-Tree $dec -Soft
        if (Test-Path -LiteralPath $dec) { $dec = Join-Path $work ("decrypt-" + (Get-Date -Format "yyyyMMddHHmmss")) }
        New-Item -ItemType Directory -Force "$dec\rpcs3" | Out-Null
        Copy-Item -LiteralPath $bin "$dec\EBOOT.BIN"
    } finally { if ($mounted) { Dismount-DiskImage -ImagePath $mounted.ImagePath | Out-Null } }

    # Some dumps carry an EBOOT.BIN that is already decrypted (a plain ELF). RPCS3 skips those
    # without a word (exit 0, no EBOOT.elf), so use it as it is.
    if (Test-DiscEboot "$dec\EBOOT.BIN") {
        Step "Your EBOOT.BIN is already decrypted" 3
        Copy-Item "$dec\EBOOT.BIN" $elf -Force
        Remove-Tree $dec -Soft
    }
}
if (-not ((Test-Path $elf) -and (Test-Eboot $elf))) {
    Step "Downloading RPCS3 to decrypt EBOOT.BIN" 2
    $url = Get-Rpcs3Url
    Invoke-WebRequest $url -OutFile "$dec\rpcs3.7z" -UseBasicParsing
    Invoke-WebRequest $SevenZipUrl -OutFile "$dec\7zr.exe" -UseBasicParsing
    & "$dec\7zr.exe" x -y "-o$dec\rpcs3" "$dec\rpcs3.7z" | Out-Null
    if ($LASTEXITCODE) { throw "Unpacking RPCS3 failed" }
    Step "Decrypting EBOOT.BIN" 3
    $p = Start-Process "$dec\rpcs3\rpcs3.exe" -ArgumentList "--decrypt", "`"$dec\EBOOT.BIN`"" -WorkingDirectory "$dec\rpcs3" -Wait -PassThru -WindowStyle Hidden
    $out = Get-ChildItem $dec -Filter "EBOOT.elf" -Recurse | Select-Object -First 1
    if (-not $out) {
        # RPCS3 refuses to run from a temporary folder (it exits at once).
        if ($dec.StartsWith([IO.Path]::GetTempPath().TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)) {
            throw "RPCS3 will not run from a temporary folder ($dec). Install the game somewhere else, such as C:\Games, and build again."
        }
        throw "RPCS3 could not decrypt EBOOT.BIN (exit $($p.ExitCode)). The disc dump may be damaged: dump the disc again, or decrypt EBOOT.BIN with RPCS3 yourself (Utilities > Decrypt PS3 Binaries) and put the EBOOT.elf in the install folder's game folder ($elf)."
    }
    if (-not (Test-Eboot $out.FullName)) { Stop-Input "This is not the European disc (BCES00129) this port is built from." }
    Copy-Item $out.FullName $elf -Force
    Remove-Tree $dec -Soft
}

if (-not (Find-Vs -WithCpp)) {
    $have = Find-Vs
    # The Visual Studio Installer puts most of it on the Windows drive, whatever drive the game is on.
    Test-Space $env:SystemDrive 10 "Microsoft's C++ tools go"
    # Windows asks for administrator permission: the Visual Studio Installer needs it.
    # Only the parts the build uses (no workload, no recommended extras). The Windows SDK is not in $vsParts:
    # its name changes with each SDK, so an existing one is not looked for by name.
    $add = @(($vsParts + "Microsoft.VisualStudio.Component.Windows11SDK.26100") | ForEach-Object { "--add"; $_ }) + @("--passive", "--norestart")
    if ($have) {
        Step "Adding the C++ tools to $($have.displayName) (Windows asks for permission)" 1
        $exe = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\setup.exe"
        $a = @("modify", "--installPath", "`"$($have.installationPath)`"") + $add
    } else {
        Step "Downloading Visual Studio Build Tools" 1
        $exe = Join-Path $work "vs_BuildTools.exe"
        Invoke-WebRequest "https://aka.ms/vs/17/release/vs_BuildTools.exe" -OutFile $exe -UseBasicParsing
        Step "Installing Visual Studio Build Tools, about 4 GB (Windows asks for permission)" 1
        $a = $add + @("--wait")
    }
    try { $p = Start-Process $exe -ArgumentList $a -Verb RunAs -Wait -PassThru }
    catch { throw "Microsoft's C++ tools were not installed: Windows did not get permission ($($_.Exception.Message.Trim())). Start the build again and choose Yes." }
    Remove-Item (Join-Path $work "vs_BuildTools.exe") -ErrorAction SilentlyContinue
    if (-not (Find-Vs -WithCpp)) { throw "The Visual Studio Installer did not finish installing the C++ tools (exit $($p.ExitCode))." }
}

# ---- Python (the lifting tools need only its standard library)
$py = Join-Path $Root "tools\python\python.exe"
if (-not (Test-Path $py)) {
    Step "Downloading Python" 1
    $zip = Join-Path $work "python.zip"
    Invoke-WebRequest $PythonUrl -OutFile $zip -UseBasicParsing
    Expand-Archive $zip (Join-Path $Root "tools\python") -Force
    Remove-Item $zip -ErrorAction SilentlyContinue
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
Prog 10
& $py -I "$common\regen_ppu.py" $Root $elf $sdkTools $srcTools
if ($LASTEXITCODE) { throw "Lifting the PPU code failed" }
Prog 25

# ---- Configure
$avx2 = [W.K]::IsProcessorFeaturePresent(40)
$opt = if ($avx2) { "ON" } else { "OFF" }
$cores = [Environment]::ProcessorCount
$ramGb = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)
# The lifted files are ~150k lines each; clang needs ~3 GB per job on them.
$jobs = [Math]::Max(1, [Math]::Min($cores, [int]($ramGb / 3)))
if ($Background) { $jobs = [Math]::Max(1, [int]($jobs / 2)) }
Step "Configuring the build ($jobs jobs, AVX2 $opt)" 26
# An update builds on the old build folder, and the release's files keep their own dates, which
# can be older than the objects the last build left: ninja then links a stale object and fails
# on a symbol the new sources need (GitHub #14, 0.1.6 -> 0.1.7). When the last finished build was
# another version (or did not finish), date the shipped sources now so ninja rebuilds them. The
# lifted code is regenerated above, so only the runtime and the port's own sources are touched.
$built = if (Test-Path $stamp) { (Get-Content $stamp -TotalCount 1).Trim() } else { "" }
if ($built -ne $version -and (Test-Path $b)) {
    $now = Get-Date
    foreach ($d in @("ps3recomp", "src")) {
        Get-ChildItem (Join-Path $Root $d) -Recurse -File -Force -ErrorAction SilentlyContinue |
            Where-Object { $_.Extension -in ".c", ".cpp", ".cc", ".h", ".hpp", ".inc", ".inl", ".txt", ".cmake", ".rc", ".hlsl" } |
            ForEach-Object { try { $_.LastWriteTime = $now } catch {} }
    }
}
Remove-Item $stamp -ErrorAction SilentlyContinue
# A build folder configured from another path (the same install built on Linux as /mnt/..., or the
# folder moved or reached through another drive letter) makes CMake refuse to configure:
# "CMakeCache.txt directory ... is different" (GitHub #23). Drop that configuration; the build starts over cleanly.
$cache = Join-Path $b "CMakeCache.txt"
if (Test-Path $cache) {
    $was = (Select-String -LiteralPath $cache -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$' | Select-Object -First 1 | ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() })
    $norm = { param($p) "$p".Replace('\', '/').TrimEnd('/') }
    if ((& $norm $was) -ne (& $norm $Root)) {   # -ne ignores case, as Windows paths do
        Write-Host "The build folder was set up from $(if ($was) { $was } else { 'another folder' }): setting it up again here."
        foreach ($f in "CMakeCache.txt", "CMakeFiles", "build.ninja", ".ninja_deps", ".ninja_log", "cmake_install.cmake") {
            Remove-Item -LiteralPath (Join-Path $b $f) -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}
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
       "-DPORT_ENABLE_SPU=ON -DPORT_ENABLE_EOS=ON -DPORT_PPU_FASTMEM=ON -DPORT_SPU_AVX2=$opt -DPORT_PPU_FMA=$opt -DPORT_PPU_VMX_FMA4=$opt -DPORT_THINLTO_SPU=ON -DPORT_SPU_NATIVE_RZ=$opt " +
       "-DPORT_SPU_ASSUME_RZ=$opt -DPORT_SPU_HASWELL_TUNE=$opt `"-DRECOMP_DIR=$Root\recompiled_native`" `"-DSPU_DIR=$Root\spu_native`" $pgo"
# PORT_APP_RC=ON every time: a folder an earlier fallback (below) left without the icon gets it back.
cmd /c "call `"$Root\tools\vsenv.cmd`" && cmake $cfg -DPORT_APP_RC=ON > `"$work\configure.log`" 2>&1"
if ($LASTEXITCODE) { Get-Content "$work\configure.log" -Tail 30; throw "Configuring the build failed (installer\work\configure.log)" }

# ---- Build: ninja's [n/total] becomes PROGRESS 27..99
Step "Compiling (this is the long part)" 27
$last = -1
# One log per run (the previous one is kept), so the first error in it is this run's.
$log = Join-Path $work "build.log"
if (Test-Path $log) { Move-Item $log (Join-Path $work "build.previous.log") -Force -ErrorAction SilentlyContinue }
# Real errors, matched case-sensitively: "error:", "error C2065:", "fatal error RC1015:", "LLVM ERROR".
# Source lines a compiler quotes under a warning (" 1527 |   ...") are skipped: one holding
# "ERROR: could not load" was reported as the build error in GitHub #14.
$errPat = '(^|[\s:])(fatal )?error( [A-Z]+\d+)? ?:|LLVM ERROR|^FAILED:|out of memory|bad_alloc|crash backtrace|PLEASE submit a bug'
$srcLine = '^\s*\d*\s*\|'
# The log stays open for the whole build, shared with readers. Add-Content opened it for every line,
# and failed (ending the build with no compiler error) whenever RecompLauncher, antivirus or an
# editor was reading it at that moment. A log that cannot be written never stops the build.
function Open-BuildLog {
    for ($i = 0; $i -lt 20; $i++) {
        try {
            $f = New-Object IO.FileStream $script:log, ([IO.FileMode]::Create), ([IO.FileAccess]::Write), ([IO.FileShare]"ReadWrite, Delete")
            $w = New-Object IO.StreamWriter $f, ([Text.Encoding]::Default)
            $w.AutoFlush = $true
            return $w
        } catch { Start-Sleep -Milliseconds 250 }
        # Still held after 2 s: use a name of its own.
        if ($i -eq 8) { $script:log = Join-Path $work ("build-" + (Get-Date -Format "yyyyMMddHHmmss") + ".log") }
    }
    Write-Host "Could not write $($script:log): building without a log."
    return $null
}
function Invoke-GameBuild {
    $w = Open-BuildLog
    try {
    cmd /c "call `"$Root\tools\vsenv.cmd`" && cmake --build `"$b`" -j $jobs --target MotorStormPR 2>&1" | ForEach-Object {
        if ($w) { try { $w.WriteLine([string]$_) } catch {} }
        if ($_ -match '^\[(\d+)/(\d+)\]') {
            $p = 27 + [int](72 * [int]$Matches[1] / [int]$Matches[2])
            if ($p -ne $script:last) { Prog $p; $script:last = $p }
        } elseif ($_ -notmatch $srcLine -and $_ -cmatch $errPat) { Write-Host $_ }
    }
    $code = [int]$LASTEXITCODE
    } finally { if ($w) { try { $w.Dispose() } catch {} } }
    return $code
}
$rc = Invoke-GameBuild
# The icon and version info (app.rc) are the only step the game can do without. If the resource
# compiler is all that failed (GitHub #14), build again without them: a generic icon, same game.
# Its error stays in installer\work\build.noicon.log.
$failed = @(Select-String -LiteralPath $log -Pattern '^FAILED:' -CaseSensitive -ErrorAction SilentlyContinue | ForEach-Object { $_.Line })
if ($rc -and $failed.Count -and -not @($failed | Where-Object { $_ -notmatch 'app\.rc\.res' }).Count) {
    Write-Host "Compiling the game's icon (app.rc) failed: building without it. The game plays the same."
    Move-Item $log (Join-Path $work "build.noicon.log") -Force -ErrorAction SilentlyContinue
    cmd /c "call `"$Root\tools\vsenv.cmd`" && cmake $cfg -DPORT_APP_RC=OFF >> `"$work\configure.log`" 2>&1"
    if ($LASTEXITCODE) { Get-Content "$work\configure.log" -Tail 30; throw "Configuring the build failed (installer\work\configure.log)" }
    $rc = Invoke-GameBuild
}
if ($rc -or -not (Test-Path "$b\MotorStormPR.exe")) {
    # Repeat the first real errors at the end, where a player copies from. ninja follows each
    # FAILED: line with the command and then the tool's own output, which holds the reason:
    # show that (the command shortened).
    $lines = @(Get-Content -LiteralPath $log -ErrorAction SilentlyContinue)
    $errs = New-Object System.Collections.Generic.List[string]
    $why = $null; $nfail = 0
    for ($i = 0; $i -lt $lines.Count -and $errs.Count -lt 40; $i++) {
        $l = $lines[$i]
        if ($l -cmatch '^FAILED:') {
            if (++$nfail -gt 3) { continue }
            $errs.Add($l)
            $first = $null; $hit = $null
            for ($j = $i + 1; $j -lt $lines.Count -and $j -le $i + 30; $j++) {
                $t = $lines[$j]
                if ($t -match '^\[\d+/\d+\]|^FAILED:|^ninja: ') { break }
                if (-not $t.Trim()) { continue }   # rc.exe pads its banner with blank lines
                if ($j -eq $i + 1 -and $t.Length -gt 160) { $t = $t.Substring(0, 157) + '...' }
                $errs.Add('    ' + $t)
                if ($j -gt $i + 1 -and $t.Trim()) {
                    if (-not $first) { $first = $t.Trim() }
                    if (-not $hit -and $t -notmatch $srcLine -and $t -cmatch $errPat) { $hit = $t.Trim() }
                }
            }
            if (-not $why) { $why = if ($hit) { $hit } else { $first } }
            $i = $j - 1   # its output is shown; don't list its error lines again
        } elseif ($errs.Count -lt 12 -and $l -notmatch $srcLine -and $l -cmatch $errPat) {
            $errs.Add($l)
            if (-not $why) { $why = $l.Trim() }
        }
    }
    if ($errs.Count) { Write-Host "First errors in installer\work\build.log:"; $errs | ForEach-Object { Write-Host "  $_" } }
    if (($errs -join "`n") -match 'out of memory|bad_alloc|not enough memory|paging file') {
        Write-Host "The compiler ran out of memory. Close other programs and run Rebuild game again: it builds fewer files at once."
    }
    throw "The build failed (installer\work\build.log)$(if ($why) { ': ' + $why })"
}

# The game links the MSVC runtime dynamically; put it next to the exe so no redistributable is needed.
$vs = (cmd /v:on /c "call `"$Root\tools\vsenv.cmd`" && echo !VCToolsRedistDir!" | Select-Object -Last 1).Trim()
$crt = Get-ChildItem "$vs\x64\Microsoft.VC*.CRT" -Directory -ErrorAction SilentlyContinue | Select-Object -Last 1
if ($crt) { Copy-Item "$($crt.FullName)\*.dll" $b -Force }
# Online: the EOS credentials go next to the exe (the SDK DLL is copied there by the build).
if (Test-Path "$Root\eos.ini") { Copy-Item "$Root\eos.ini" $b -Force }
Set-Content $stamp $version -Encoding ascii
Step "Done" 100
