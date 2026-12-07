# Rebuilds the port from the decrypted EBOOT: analysis -> lift -> NID table -> configure -> build.
# Read-only inputs: game/EBOOT.elf. Nothing here touches Sony keys or decryption.
#
#   powershell -ExecutionPolicy Bypass -File tools\regen.ps1            # everything
#   powershell -ExecutionPolicy Bypass -File tools\regen.ps1 -Skip lift  # reuse recompiled/
#   powershell -ExecutionPolicy Bypass -File tools\regen.ps1 -Only build
#
# Steps: analyze, lift, nids, configure, build.
param(
    [string[]]$Skip = @(),
    [string[]]$Only = @(),
    [string]$BuildType = "Port",      # custom config: no CMake default flags, template adds -O1 for the huge lifted TUs (empty would fall back to Debug on Windows)
    [int]$ChunkLines = 150000,
    [int]$Jobs = 10                   # lifted TUs are ~148k lines; all 32 cores at once risks RAM
)
$ErrorActionPreference = "Stop"

$Root    = Split-Path -Parent $PSScriptRoot
$Python  = "C:\Python314\python.exe"
$SdkTools = Join-Path $Root "ps3recomp-v0.18.0-win-x64\tools"   # prebuilt SDK tools
$SrcTools = Join-Path $Root "ps3recomp\tools"                   # source repo (needs libs/)
$Elf     = Join-Path $Root "game\EBOOT.elf"
$An      = Join-Path $Root "analysis"
$Recomp  = Join-Path $Root "recompiled"
$Build   = Join-Path $Root "build"
$Ninja   = Join-Path $Root "tools\pydeps\bin\ninja.exe"
$VsVars  = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"

function Want($step) {
    if ($Only.Count -gt 0) { return $Only -contains $step }
    return -not ($Skip -contains $step)
}

# python -I drops the script's folder from sys.path, so sibling imports in the
# tools fail. Run each tool through runpy with its folder put back.
function Run-Tool($dir, $script, [string[]]$toolArgs) {
    $boot = "import sys,runpy,os; T=sys.argv[1]; sys.path.insert(0,T); " +
            "sys.argv=[os.path.join(T,sys.argv[2])]+sys.argv[3:]; " +
            "runpy.run_path(sys.argv[0], run_name='__main__')"
    & $Python -I -c $boot $dir $script @toolArgs
    if ($LASTEXITCODE -ne 0) { throw "$script failed ($LASTEXITCODE)" }
}

function In-VsEnv([string]$cmd) {
    cmd /c "call `"$VsVars`" >nul && $cmd"
    if ($LASTEXITCODE -ne 0) { throw "failed: $cmd" }
}

if (Want "analyze") {
    Run-Tool $SdkTools "ppu_loader.py" @($Elf, "--output", (Join-Path $An "EBOOT.loader.json"))
    # EBOOT.functions.json / EBOOT.imports.json come from the Phase 2 run (see analysis/ASSESSMENT.md).
}

if (Want "lift") {
    Remove-Item -Recurse -Force (Join-Path $Recomp "*") -ErrorAction SilentlyContinue
    Run-Tool $SdkTools "ppu_lifter.py" @($Elf,
        "--functions", (Join-Path $An "EBOOT.functions.json"),
        "--hle-stubs", (Join-Path $An "EBOOT.imports.json"),
        "--chunk-lines", "$ChunkLines",
        "--output", $Recomp)
}

if (Want "nids") {
    Run-Tool $SrcTools "gen_hle_nids.py" @("--all", "--out", (Join-Path $Recomp "ppu_hle_nids.cpp"))
}

if (Want "configure") {
    In-VsEnv ("cmake -S `"$Root`" -B `"$Build`" -G Ninja " +
        "-DCMAKE_MAKE_PROGRAM=`"$Ninja`" " +
        "-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl " +
        $(if ($BuildType) { "-DCMAKE_BUILD_TYPE=$BuildType " } else { "" }) +
        "-DPython3_EXECUTABLE=`"$Python`" " +
        "-DPORT_ENABLE_SPU=ON")         # Phase 6: SPU workloads from spu/
}

if (Want "build") {
    In-VsEnv "cmake --build `"$Build`" -j $Jobs -- -k 0"
}
