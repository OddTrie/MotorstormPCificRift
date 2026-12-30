# Launch the current 60 FPS target without unattended input or capture diagnostics.
param([ValidateRange(0,100)][int]$Volume=100,[string]$Display='',[ValidateSet(30,60)][int]$Fps=60,[ValidateSet("1","1.5","2","2.5","3","3.5","4")][string]$ResScale="1",[ValidateSet(0,1)][int]$FxcO3=1,[ValidateSet(0,1)][int]$RecompLogo=1,[ValidateSet(0,1)][int]$Fullscreen=0,[ValidateRange(0,4)][int]$VSync=1)
$ErrorActionPreference='Stop'
# A dump made to a FAT32 drive splits each file over 4 GB into name.66600, name.66601, ...; the game
# opens the whole file (ms2.psarc). Joins the parts back, then deletes them (as installer\windows\build_game.ps1 does).
function Join-SplitDump([string]$Dir) {
    foreach($f in @(Get-ChildItem -LiteralPath $Dir -Recurse -File -Filter '*.66600' -ErrorAction SilentlyContinue)) {
        $base=$f.FullName.Substring(0,$f.FullName.Length-6)
        if(Test-Path -LiteralPath $base) {continue}
        $parts=@(); for($i=0;$i -lt 100;$i++) {$p=$base+'.666'+$i.ToString('00'); if(-not(Test-Path -LiteralPath $p)) {break}; $parts+=$p}
        $total=($parts | ForEach-Object {(Get-Item -LiteralPath $_).Length} | Measure-Object -Sum).Sum
        Write-Host "== Joining the $($parts.Count) parts of $base (a FAT32 dump splits files over 4 GB). This takes a minute, once."
        $tmp="$base.joining"
        try {
            $out=[IO.File]::Create($tmp)
            try {foreach($p in $parts) {$in=[IO.File]::OpenRead($p); try {$in.CopyTo($out,4MB)} finally {$in.Close()}}} finally {$out.Close()}
            if((Get-Item -LiteralPath $tmp).Length -ne $total) {throw 'short file'}
        } catch {
            Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
            throw "Could not join the parts of $base ($($_.Exception.Message)). It needs $([Math]::Ceiling($total/1GB)) GB free on that drive."
        }
        Move-Item -LiteralPath $tmp $base
        foreach($p in $parts) {Remove-Item -LiteralPath $p -Force}
    }
}
$root=Split-Path -Parent $PSScriptRoot
$logs=Join-Path $root ('analysis\play60\'+(Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $logs -Force | Out-Null
$mounted=$false; $iso=$null; $game=$null
try {
    $exe=Join-Path $root 'build\MotorStormPR.exe'
    $elf=Join-Path $root 'game\EBOOT.elf'
    if(-not(Test-Path -LiteralPath $exe) -or -not(Test-Path -LiteralPath $elf)) {throw 'Build executable or game EBOOT is missing'}
    if(Get-Process MotorStormPR -ErrorAction SilentlyContinue) {throw 'MotorStorm is already running'}
    # The installer writes the player's disc to disc.txt: a folder, its PS3_DISC.SFB,
    # its PS3_GAME, or a decrypted .iso.
    $want=$null; $disc=Join-Path $root 'game\disc'
    $dtxt=Join-Path $root 'disc.txt'
    if(Test-Path -LiteralPath $dtxt) {
        $want=(Get-Content -LiteralPath $dtxt -TotalCount 1).Trim()
        # A file in the disc folder (PS3_DISC.SFB) stands for the folder, as in build_game.ps1.
        if((Test-Path -LiteralPath $want -PathType Leaf) -and $want -notmatch '\.iso$') {$want=Split-Path -Parent $want}
        if((Split-Path -Leaf $want) -eq 'PS3_GAME') {$want=Split-Path -Parent $want}
        if(Test-Path -LiteralPath $want -PathType Container) {$disc=$want}
    }
    if(-not(Test-Path -LiteralPath (Join-Path $disc 'PS3_GAME\USRDIR'))) {
        if($want -and (Test-Path -LiteralPath $want -PathType Leaf)) {$iso=$want} else {$iso=(Get-ChildItem -LiteralPath $root -Filter 'MotorStorm - Pacific Rift*.dec.iso' -File | Select-Object -First 1).FullName}
        if(-not $iso) {throw 'Extracted disc tree and disc ISO are missing'}
        $image=Get-DiskImage -ImagePath $iso
        if(-not $image.Attached) {$image=Mount-DiskImage -ImagePath $iso -PassThru; $mounted=$true}
        $letter=($image | Get-Volume).DriveLetter
        if(-not $letter) {throw 'Mounted disc has no drive letter'}
        $disc="$letter`:\"
    }
    if(-not $iso) {Join-SplitDump (Join-Path $disc 'PS3_GAME')}
    Add-Type -AssemblyName System.Windows.Forms
    $screen=$null; if($Display) {$screen=[System.Windows.Forms.Screen]::AllScreens | Where-Object {$_.DeviceName -like ('*'+$Display)} | Select-Object -First 1}
    if(-not $screen) {$screen=[System.Windows.Forms.Screen]::PrimaryScreen}
    # These are diagnostics or unattended input; normal play starts clean.
    foreach($entry in @(Get-ChildItem Env:)) {
        if($entry.Name -match '^(PAD_AUTO|PS3_SAMPLE|PPU_POKE)' -or $entry.Name -in @('PERF','PS3_FTRACE','PS3_FTRACE_OUT','PS3_WAIT_OBJ','SPU_ASYNCPROF','SPU_JOBPROF','VP_DUMPALL','FP_PICK','RWATCH_CLOCK','MOTORSTORM_CLOCK','VTX_FETCH_CHECK','VTX_CACHE_CHECK','LLVM_PROFILE_FILE')) {
            Remove-Item ('Env:'+$entry.Name) -ErrorAction SilentlyContinue
        }
    }
    Add-Type -TypeDefinition 'using System; using System.Runtime.InteropServices; using System.Text; public static class MotorstormPlayWindow { [StructLayout(LayoutKind.Sequential)] public struct Rect {public int L,T,R,B;} [StructLayout(LayoutKind.Sequential)] public struct Point {public int X,Y;} public delegate bool EnumProc(IntPtr h,IntPtr p); [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f,IntPtr p); [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h,out uint p); [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h,out Rect r); [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h,ref Point p); [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h,StringBuilder s,int n); [DllImport("user32.dll",EntryPoint="GetWindowLongPtrW")] public static extern IntPtr GetStyle(IntPtr h,int n); [DllImport("user32.dll",EntryPoint="SetWindowLongPtrW")] public static extern IntPtr SetStyle(IntPtr h,int n,IntPtr v); [DllImport("user32.dll")] public static extern bool ShowWindowAsync(IntPtr h,int c); [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h,IntPtr after,int x,int y,int w,int z,uint flags); public static IntPtr Find(uint pid,string wantedClass) {IntPtr result=IntPtr.Zero;EnumWindows(delegate(IntPtr h,IntPtr unused){uint p;var name=new StringBuilder(128);GetWindowThreadProcessId(h,out p);GetClassName(h,name,name.Capacity);if(p==pid&&String.Equals(name.ToString(),wantedClass,StringComparison.Ordinal)){result=h;return false;}return true;},IntPtr.Zero);return result;} }'
    $env:PS3_VFS_ROOT=$disc
    $env:PS3_HDD0_ROOT=Join-Path $root 'hdd0'
    $env:PS3_HDD1_ROOT=Join-Path $root 'hdd1'
    foreach($dir in @($env:PS3_HDD0_ROOT,$env:PS3_HDD1_ROOT)) {New-Item -ItemType Directory -Path $dir -Force | Out-Null}
    $env:PS3_TITLE='MotorStormPR'; $env:PS3_VOLUME="$Volume"; $env:PS3_VERBOSE='0'
    $env:PS3_WINDOW_POS="$($screen.Bounds.X+40),$($screen.Bounds.Y+40)"
    # Normal play must own focus; NOACTIVATE was only useful for unattended
    # performance runs and could leave the renderer throttled in the background.
    $env:PS3_WINDOW_NOACTIVATE='0'
    # Borderless window covering the chosen monitor.
    if($Fullscreen) {$env:PS3_FULLSCREEN='1'} else {Remove-Item Env:PS3_FULLSCREEN -ErrorAction SilentlyContinue}
    # Sound: FMOD's runtime-loaded DSP plugins run through the SPU interpreter;
    # music streams are decoded by the MP3 HLE.
    $env:SPU_INTERP_UNLIFTED='1'; $env:MS_MP3_HLE='decode'
    $env:PS3_DEV_FLASH=Join-Path $root 'fw_hle\dev_flash'
    $env:MOTORSTORM_FPS="$Fps"; $env:SPU_FLOAT_RZ='1'
    # launcher.ini language (the launcher's Language list): auto = the system language.
    $lang=''; $lini=Join-Path $root 'launcher.ini'
    if(Test-Path -LiteralPath $lini) {foreach($l in Get-Content -LiteralPath $lini) {if($l -match '^\s*language\s*=\s*([A-Za-z-]+)\s*$') {$lang=$Matches[1]}}}
    if($lang -and $lang -ne 'auto') {$env:PS3_LANG=$lang}
    $env:D3D12_VSYNC="$VSync"
    $env:VTX_DECODE_SIMD='1'; $env:VTX_DECODE_WHOLE='1'
    $env:VTX_PAGE_CACHE='1'
    $env:FIFOCALL='1'; $env:GCM_SEMA_ACQUIRE='1'; $env:GCM_SEMA_ACQUIRE_MS='2000'
    $env:RSX_VP_BULK='1'; $env:GCM_FAST_FLIP='1'; $env:GCM_TICK_LEGACY='0'; $env:GCM_IDLE_WAIT_MS='1'
    $env:VTX_STAGE='1'; $env:SRV_USED='0'; $env:VP_CB_USED='1'
    $env:VTX_GPU_NORMAL='1'
    # PSO_DISK_CACHE gave no measurable gain; leave it at the engine default (off).
    Remove-Item Env:PSO_DISK_CACHE -ErrorAction SilentlyContinue
    $env:RSX_RES_SCALE="$ResScale"; $env:FXC_O3="$FxcO3"; $env:MS_RECOMP_LOGO="$RecompLogo"
    $env:USLEEP_LOCKREADY='0'; $env:USLEEP_LOCKWAKE='1'; $env:MOTORSTORM_JOB_POLL_US='30'
    $env:PS3_DEBUG=Join-Path $logs 'debug.txt'
    $env:RSX_CAP_DIR=Join-Path $logs 'rsxcap'
    $game=Start-Process -FilePath $exe -ArgumentList ('"'+$elf+'"') -WorkingDirectory $root -WindowStyle Hidden -RedirectStandardOutput (Join-Path $logs 'play.out.log') -RedirectStandardError (Join-Path $logs 'play.err.log') -PassThru
    @{pid=$game.Id;started=(Get-Date).ToUniversalTime().ToString('o');monitor=$screen.DeviceName;fps_target=$Fps;spu_float_rz=1;gpu_normal=1;vtx_stage=1;vp_cb_sparse=1;volume=$Volume;res_scale=$ResScale;fxc_o3=$FxcO3;recomp_logo=$RecompLogo;fullscreen=$Fullscreen} | ConvertTo-Json | Set-Content (Join-Path $logs 'run.json') -Encoding utf8
    # Put the renderer in the foreground for gameplay. Benchmarks use their own
    # no-focus launch path so they do not interrupt a user's desktop work.
    $windowReady=$false
    # Up to 2 minutes: a first start from a slow (USB, network, spun-down) drive can take
    # well over the 30 s this used to allow, and stopping the game then lost its log (GitHub #17).
    for($attempt=0;$attempt -lt 240 -and -not $game.HasExited;$attempt++) {
        # The renderer registers this exact class. Do not mistake the process's
        # large console window for the D3D12 game window.
        $console=[MotorstormPlayWindow]::Find([uint32]$game.Id,'ConsoleWindowClass')
        if($console -ne [IntPtr]::Zero) {[MotorstormPlayWindow]::ShowWindowAsync($console,0) | Out-Null}
        $window=[MotorstormPlayWindow]::Find([uint32]$game.Id,'ps3recomp_d3d12')
        if($window -ne [IntPtr]::Zero) {
            if(-not $Fullscreen) {[MotorstormPlayWindow]::SetWindowPos($window,[IntPtr]::Zero,($screen.Bounds.X+40),($screen.Bounds.Y+40),0,0,0x0015) | Out-Null}
            $rect=New-Object MotorstormPlayWindow+Rect
            $point=New-Object MotorstormPlayWindow+Point
            if(-not [MotorstormPlayWindow]::GetClientRect($window,[ref]$rect) -or -not [MotorstormPlayWindow]::ClientToScreen($window,[ref]$point)) {throw 'Game window bounds unavailable'}
            if($point.X -lt $screen.Bounds.Left -or $point.Y -lt $screen.Bounds.Top -or $point.X+$rect.R-$rect.L -gt $screen.Bounds.Right -or $point.Y+$rect.B-$rect.T -gt $screen.Bounds.Bottom) {throw "Game window is outside ${Display}: client=$($point.X),$($point.Y),$($rect.R-$rect.L),$($rect.B-$rect.T); monitor=$($screen.Bounds)"}
            $style=[MotorstormPlayWindow]::GetStyle($window,-20).ToInt64()
            [MotorstormPlayWindow]::SetStyle($window,-20,[IntPtr](($style -band (-bnot 0x08000000)) -bor 0x00040000)) | Out-Null
            [MotorstormPlayWindow]::SetWindowPos($window,[IntPtr]::Zero,0,0,0,0,0x0037) | Out-Null
            [MotorstormPlayWindow]::ShowWindowAsync($window,1) | Out-Null
            $windowReady=$true
            "client=$($point.X),$($point.Y),$($rect.R-$rect.L),$($rect.B-$rect.T); monitor=$($screen.DeviceName)" | Set-Content (Join-Path $logs 'window-ready.txt') -Encoding ascii
            break
        }
        Start-Sleep -Milliseconds 500
        $game.Refresh()
    }
    if(-not $windowReady -and -not $game.HasExited) {throw 'Game window did not become available within 2 minutes'}
    $game.WaitForExit()
    "exit_code=$($game.ExitCode)" | Set-Content (Join-Path $logs 'exit.txt') -Encoding ascii
} catch {
    $launchFailure=$_
    if($game) { $game.Refresh(); if(-not $game.HasExited) {Stop-Process -Id $game.Id -Force; $game.WaitForExit()} }
    $launchFailure | Out-String | Set-Content (Join-Path $logs 'startup-error.txt') -Encoding utf8
    throw
} finally {
    if($game) { $game.Refresh(); if(-not $game.HasExited) {Stop-Process -Id $game.Id -Force; $game.WaitForExit()} }
    if($mounted -and $iso) {Dismount-DiskImage -ImagePath $iso | Out-Null}
    # The last run's output, at a fixed place: RecompLauncher sends the newest .log in analysis\play60 with a crash report.
    try { Get-Content -LiteralPath (Join-Path $logs 'play.out.log'),(Join-Path $logs 'play.err.log'),(Join-Path $logs 'startup-error.txt') -ErrorAction SilentlyContinue |
        Set-Content -LiteralPath (Join-Path $root 'analysis\play60\latest.log') -Encoding utf8 } catch {}
}
