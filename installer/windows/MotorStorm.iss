; Inno Setup script for the Windows installer (MotorStormPR-<version>-windows-x64-setup.exe).
; Built by package_windows.ps1, which stages the files and passes /DStage /DAppVersion /DOutputDir.
;
; Installs per user (no admin): the game writes saves, logs and mods next to itself. Ships the port's
; source only, no game code, no game data and no keys. On the player's PC it:
;   1. gets the decrypted EBOOT.elf: the player's own, or the disc's EBOOT.BIN decrypted by the official
;      RPCS3 (downloaded for that one step, then deleted);
;   2. makes sure Microsoft's C++ tools with clang-cl are there (asks before installing them);
;   3. lifts and builds the game (installer\windows\build_game.ps1), now or in the background.
;
; Command line: /DISC="path" (an .iso or the disc folder's PS3_DISC.SFB), /EBOOT="EBOOT.elf",
; /BUILD=fast|background|none (default fast; none for /SILENT installs, which never install Visual Studio).

#ifndef AppVersion
  #define AppVersion "0.1.18"
#endif
#ifndef Stage
  #define Stage "..\out\stage\windows"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist"
#endif

[Setup]
AppId={{B3F1D7A2-6C4E-4A8B-9E15-7D2C0A9F4E61}
AppName=MotorStorm PCific Rift
AppVersion={#AppVersion}
AppVerName=MotorStorm PCific Rift {#AppVersion} beta
AppPublisher=MotorStorm PCific Rift
DefaultDirName={autopf}\MotorStorm PCific Rift
DefaultGroupName=MotorStorm PCific Rift
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
WizardStyle=modern
SetupIconFile={#Stage}\assets\branding\app.ico
Compression=lzma2/ultra64
SolidCompression=yes
; Store and set file times in UTC. The default (local time of the packaging PC) dated the files
; hours in the future for players west of it, and ninja then regenerated build.ninja forever
; ("manifest 'build.ninja' still dirty after 100 tries", issue #4).
TimeStampsInUTC=yes
OutputDir={#OutputDir}
OutputBaseFilename=MotorStormPR-{#AppVersion}-windows-x64-setup
UninstallDisplayIcon={app}\MotorStormLauncher.exe
UninstallDisplayName=MotorStorm PCific Rift
; Lifted code, the build and the game's files: about 12 GB.
ExtraDiskSpaceRequired=12884901888

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#Stage}\*"; DestDir: "{app}"; Excludes: "\mods\mods.toml,\launcher.ini"; Flags: ignoreversion recursesubdirs createallsubdirs
; The player's settings: a reinstall or update never overwrites them.
Source: "{#Stage}\mods\mods.toml"; DestDir: "{app}\mods"; Flags: onlyifdoesntexist
Source: "{#Stage}\launcher.ini"; DestDir: "{app}"; Flags: onlyifdoesntexist

[Icons]
Name: "{group}\MotorStorm PCific Rift"; Filename: "{app}\MotorStormLauncher.exe"; WorkingDir: "{app}"
Name: "{group}\Rebuild game"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -NoExit -File ""{app}\installer\windows\build_game.ps1"""; WorkingDir: "{app}"; IconFilename: "{app}\MotorStormLauncher.exe"
Name: "{group}\Mods folder"; Filename: "{app}\mods"
Name: "{group}\{cm:UninstallProgram,MotorStorm PCific Rift}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\MotorStorm PCific Rift"; Filename: "{app}\MotorStormLauncher.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\MotorStormLauncher.exe"; Description: "{cm:LaunchProgram,MotorStorm PCific Rift}"; Flags: nowait postinstall skipifsilent; Check: GameBuilt

[InstallDelete]
; 0.1.0 shipped this profile in LLVM 22's format, which VS 2022's clang cannot read. The build
; now makes it on the player's PC from game.proftext, in their own clang's format.
Type: files; Name: "{app}\installer\common\game.profdata"

[UninstallDelete]
Type: files; Name: "{app}\installer\common\game.profdata"
; Made on the player's PC from their disc.
Type: filesandordirs; Name: "{app}\build"
Type: filesandordirs; Name: "{app}\recompiled"
Type: filesandordirs; Name: "{app}\recompiled_native"
Type: filesandordirs; Name: "{app}\spu_native"
Type: filesandordirs; Name: "{app}\spu"
Type: filesandordirs; Name: "{app}\game"
Type: filesandordirs; Name: "{app}\fw_hle"
Type: filesandordirs; Name: "{app}\installer\work"
Type: filesandordirs; Name: "{app}\tools\python"
Type: filesandordirs; Name: "{app}\mods\_cache"
Type: files; Name: "{app}\disc.txt"
Type: files; Name: "{app}\*.log"

[Code]
const
  BuildToolsUrl = 'https://aka.ms/vs/17/release/vs_BuildTools.exe';
  VsCppComponents = '-requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.Component.VC.CMake.Project Microsoft.VisualStudio.Component.VC.Llvm.Clang';
  { Only the parts the build uses: no workload, no recommended extras. Same list as build_game.ps1. }
  VsAdd = '--add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.VC.CMake.Project --add Microsoft.VisualStudio.Component.VC.Llvm.Clang --add Microsoft.VisualStudio.Component.Windows11SDK.26100';
  BuildFast = 0;
  BuildBackground = 1;
  BuildNone = 2;
  VsReady = 0;
  VsWithoutCpp = 1;
  VsMissing = 2;

var
  DiscPage: TInputFileWizardPage;
  BuildPage: TInputOptionWizardPage;
  DownloadPage: TDownloadWizardPage;
  ProgressPage: TOutputProgressWizardPage;
  SetupErrors: String;
  VsState: Integer;
  VsPath, VsName: String;
  InstallVs: Boolean;
  CpuTooOld: Boolean;
  BuildResult: String;

function GameBuilt(): Boolean;
begin
  Result := FileExists(ExpandConstant('{app}\build\MotorStormPR.exe'));
end;

function HaveEboot(): Boolean;
begin
  Result := FileExists(ExpandConstant('{app}\game\EBOOT.elf'));
end;

function AlreadyInstalled(): Boolean;
begin
  Result := FileExists(WizardDirValue() + '\build\MotorStormPR.exe') or FileExists(WizardDirValue() + '\installer\windows\build_game.ps1');
end;

{ ---- Install folder on another drive (RECOMP_INSTALLERS.md section 8) ---- }

function GetVolumeInformation(lpRootPathName: String; lpVolumeNameBuffer: String; nVolumeNameSize: Cardinal;
  var lpVolumeSerialNumber, lpMaximumComponentLength, lpFileSystemFlags: Cardinal;
  lpFileSystemNameBuffer: String; nFileSystemNameSize: Cardinal): Boolean;
  external 'GetVolumeInformationW@kernel32.dll stdcall';

function CheckDir(const Dir: String): Boolean;
var
  Root, FsName, VolName, Probe: String;
  Serial, MaxLen, Flags: Cardinal;
  FreeMB, TotalMB: Cardinal;
begin
  Result := False;
  Root := ExtractFileDrive(Dir);
  if Copy(Root, 1, 2) = '\\' then
  begin
    MsgBox('Pick a folder on a drive of this PC, not a network share:' + #13#10 + Dir, mbError, MB_OK);
    exit;
  end;
  if not DirExists(Root + '\') then
  begin
    MsgBox('The drive ' + Root + ' is not there. Connect it, or pick another folder.', mbError, MB_OK);
    exit;
  end;
  FsName := StringOfChar(' ', 64);
  VolName := StringOfChar(' ', 261);
  if GetVolumeInformation(Root + '\', VolName, 261, Serial, MaxLen, Flags, FsName, 64) then
  begin
    FsName := Uppercase(Trim(FsName));
    if (Pos('FAT', FsName) = 1) or (FsName = 'EXFAT') then
    begin
      MsgBox('The drive ' + Root + ' uses ' + FsName + ', which cannot hold the game''s large files and links. ' +
        'Pick a folder on an NTFS drive (most internal drives are).', mbError, MB_OK);
      exit;
    end;
  end;
  if not ForceDirectories(Dir) then
  begin
    MsgBox('Cannot create the folder:' + #13#10 + Dir + #13#10#13#10 + 'Is the drive write-protected?', mbError, MB_OK);
    exit;
  end;
  Probe := AddBackslash(Dir) + '.mspr-check';
  if not SaveStringToFile(Probe, 'x', False) then
  begin
    MsgBox('Cannot write to the folder:' + #13#10 + Dir, mbError, MB_OK);
    exit;
  end;
  DeleteFile(Probe);
  if GetSpaceOnDisk(Root + '\', True, FreeMB, TotalMB) and (FreeMB < 12000) and not AlreadyInstalled() then
  begin
    MsgBox(Format('Not enough space on %s: %d GB free, about 12 GB needed to build the game.', [Root, FreeMB div 1024]), mbError, MB_OK);
    exit;
  end;
  Result := True;
end;

{ ---- Visual Studio ---- }

function VsWhere(const Params: String): String;
var
  Exe: String;
  Code: Integer;
  Output: TExecOutput;
begin
  Result := '';
  Exe := ExpandConstant('{commonpf32}\Microsoft Visual Studio\Installer\vswhere.exe');
  if not FileExists(Exe) then
    exit;
  if ExecAndCaptureOutput(Exe, '-nologo -latest -products * -version [17.0, ' + Params, '', SW_HIDE, ewWaitUntilTerminated, Code, Output) and
     (GetArrayLength(Output.StdOut) > 0) then
    Result := Trim(Output.StdOut[0]);
end;

procedure DetectVs();
begin
  VsPath := VsWhere(VsCppComponents + ' -property installationPath');
  if VsPath <> '' then
  begin
    VsState := VsReady;
    VsName := VsWhere(VsCppComponents + ' -property displayName');
    exit;
  end;
  VsPath := VsWhere('-property installationPath');
  if VsPath <> '' then
  begin
    VsState := VsWithoutCpp;
    VsName := VsWhere('-property displayName');
  end
  else
    VsState := VsMissing;
end;

function VsStatusText(): String;
begin
  case VsState of
    VsReady: Result := 'Microsoft''s C++ tools: found (' + VsName + ').';
    VsWithoutCpp: Result := VsName + ' is installed, but some of the C++ tools needed (such as the Clang compiler) are missing. Setup can add them (it asks first).';
  else
    Result := 'Microsoft''s C++ tools are not installed. Setup can download Visual Studio Build Tools 2022 with them (free; it asks first).';
  end;
end;

function ConfirmVsInstall(): Boolean;
var
  Text: String;
begin
  if VsState = VsWithoutCpp then
    Text := VsName + ' is installed, but some of the C++ tools the game is built with (such as the Clang compiler) are missing.' + #13#10#13#10 +
      'Add them now with the Visual Studio Installer? It downloads about 4 GB, and Windows asks for administrator permission.'
  else
    Text := 'Building the game needs Microsoft''s C++ tools, and they are not installed.' + #13#10#13#10 +
      'Download and install Visual Studio Build Tools 2022 with them now? It is free, downloads about 4 GB, and Windows asks for administrator permission.';
  Result := MsgBox(Text, mbConfirmation, MB_YESNO) = IDYES;
end;

procedure RunVsInstall();
var
  Code: Integer;
begin
  if VsState = VsWithoutCpp then
  begin
    ShellExec('runas', ExpandConstant('{commonpf32}\Microsoft Visual Studio\Installer\setup.exe'),
      'modify --installPath ' + AddQuotes(VsPath) + ' ' + VsAdd + ' --passive --norestart',
      '', SW_SHOW, ewWaitUntilTerminated, Code);
  end
  else
  begin
    DownloadPage.Clear;
    DownloadPage.Add(BuildToolsUrl, 'vs_BuildTools.exe', '');
    DownloadPage.Show;
    try
      try
        DownloadPage.Download;
      except
        MsgBox('Downloading Visual Studio Build Tools failed: ' + GetExceptionMessage, mbError, MB_OK);
        exit;
      end;
    finally
      DownloadPage.Hide;
    end;
    ShellExec('runas', ExpandConstant('{tmp}\vs_BuildTools.exe'),
      VsAdd + ' --passive --wait --norestart',
      '', SW_SHOW, ewWaitUntilTerminated, Code);
  end;
  Log(Format('Visual Studio Installer exit code %d', [Code]));
  DetectVs();
end;

{ ---- Wizard ---- }

{ The build takes an hour or more; ES_CONTINUOUS | ES_SYSTEM_REQUIRED keeps the PC awake meanwhile. }
function SetThreadExecutionState(esFlags: Cardinal): Cardinal;
  external 'SetThreadExecutionState@kernel32.dll stdcall';

{ The game's code needs AVX2. Windows before 10 2004 does not report it, so no warning there.
  /CPUTEST=old: a test pretends it is missing. }
function IsProcessorFeaturePresent(Feature: Cardinal): Boolean;
  external 'IsProcessorFeaturePresent@kernel32.dll stdcall';

function InitializeSetup(): Boolean;
var
  Cpu: String;
begin
  Result := True;
  CpuTooOld := (ExpandConstant('{param:CPUTEST|}') = 'old') or
    ((GetWindowsVersion() and $FFFF >= 19041) and not IsProcessorFeaturePresent(40));
  if not CpuTooOld then
    exit;
  if not RegQueryStringValue(HKLM, 'HARDWARE\DESCRIPTION\System\CentralProcessor\0', 'ProcessorNameString', Cpu) then
    Cpu := 'unknown';
  Log('Processor without AVX2: ' + Trim(Cpu));
  Result := SuppressibleMsgBox('This PC''s processor isn''t supported, so the game can''t be built here.' + #13#10#13#10 +
    'Your processor: ' + Trim(Cpu) + #13#10 +
    'The game needs a processor with AVX2.' + #13#10#13#10 +
    'Install the files anyway, without building the game?', mbError, MB_YESNO or MB_DEFBUTTON2, IDYES) = IDYES;
end;

procedure InitializeWizard();
var
  Choice: String;
begin
  SetThreadExecutionState($80000001);
  DetectVs();
  DiscPage := CreateInputFilePage(wpSelectDir,
    'Your game disc',
    'MotorStorm PCific Rift needs your own copy of MotorStorm for PlayStation 3.',
    'This port is built from MotorStorm, PAL / Europe release (BCES-00129). Choose ONE of these:' + #13#10 +
    '  - a decrypted disc image (.iso), or PS3_DISC.SFB in your disc folder. Setup downloads the official ' +
    'RPCS3 emulator just to decrypt the game''s EBOOT.BIN, then deletes it. ' +
    'If you use a disc folder, keep it: the game plays from it. An .iso can be deleted afterwards;' + #13#10 +
    '  - or your own decrypted EBOOT.elf, if you already have one.' + #13#10#13#10 +
    'No game files come with this installer.');
  DiscPage.Add('Disc image or PS3_DISC.SFB:', 'PS3 disc (*.iso;PS3_DISC.SFB)|*.iso;PS3_DISC.SFB|All files|*.*', '.iso');
  DiscPage.Add('Or your decrypted EBOOT.elf (optional):', 'EBOOT.elf|*.elf|All files|*.*', '.elf');
  DiscPage.Values[0] := ExpandConstant('{param:DISC|}');
  DiscPage.Values[1] := ExpandConstant('{param:EBOOT|}');

  BuildPage := CreateInputOptionPage(DiscPage.ID,
    'Build the game',
    'The game is built on your PC, from your own disc.',
    'No game code comes with this installer: the recompiler turns the game''s PS3 code into C++, and ' +
    'Microsoft''s C++ tools compile it. That takes about 30 to 90 minutes and about 12 GB of disk space.' + #13#10 +
    'Keep the C++ tools installed: every update rebuilds the game with them. If you remove them, Setup offers to download them again.' + #13#10#13#10 +
    VsStatusText(),
    True, False);
  BuildPage.Add('Fast: use the whole PC (you can watch the progress here)');
  BuildPage.Add('In the background: the PC stays usable, Setup finishes now');
  BuildPage.Add('Not now: build later with Rebuild game in the Start menu');
  Choice := Lowercase(ExpandConstant('{param:BUILD|}'));
  if Choice = 'background' then
    BuildPage.SelectedValueIndex := BuildBackground
  else if (Choice = 'none') or ((Choice = '') and WizardSilent()) then
    BuildPage.SelectedValueIndex := BuildNone
  else
    BuildPage.SelectedValueIndex := BuildFast;
  if CpuTooOld then
    BuildPage.SelectedValueIndex := BuildNone;

  DownloadPage := CreateDownloadPage('Downloading Visual Studio Build Tools', 'Getting Microsoft''s installer for the C++ tools.', nil);
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  { An update keeps the EBOOT that is already there. }
  Result := ((PageID = DiscPage.ID) and (CpuTooOld or HaveEboot())) or ((PageID = BuildPage.ID) and CpuTooOld);
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  Disc, Elf: String;
begin
  Result := True;
  if CurPageID = wpSelectDir then
    Result := CheckDir(WizardDirValue())
  else if CurPageID = DiscPage.ID then
  begin
    Disc := Trim(DiscPage.Values[0]);
    Elf := Trim(DiscPage.Values[1]);
    if (Disc <> '') and not FileExists(Disc) then
    begin
      MsgBox('This file does not exist:' + #13#10 + Disc, mbError, MB_OK);
      Result := False;
    end
    else if (Elf <> '') and not FileExists(Elf) then
    begin
      MsgBox('This file does not exist:' + #13#10 + Elf, mbError, MB_OK);
      Result := False;
    end
    else if (Disc = '') and (Elf = '') and
            (MsgBox('No disc chosen: the game cannot be built until you give one (Rebuild game in the Start menu). Continue anyway?', mbConfirmation, MB_YESNO) <> IDYES) then
      Result := False;
  end
  else if (CurPageID = BuildPage.ID) and (BuildPage.SelectedValueIndex <> BuildNone) and (VsState <> VsReady) then
  begin
    InstallVs := ConfirmVsInstall();
    if not InstallVs then
      BuildPage.SelectedValueIndex := BuildNone;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if InstallVs then
    RunVsInstall();
end;

procedure CollectOutput(const S: String; const Error, FirstLine: Boolean);
var
  Pct: Integer;
begin
  if Error then
  begin
    if Trim(S) <> '' then
      SetupErrors := SetupErrors + S + #13#10;
  end
  else if Copy(S, 1, 9) = 'PROGRESS ' then
  begin
    Pct := StrToIntDef(Trim(Copy(S, 10, 4)), -1);
    if (ProgressPage <> nil) and (Pct >= 0) then
      ProgressPage.SetProgress(Pct, 100);
  end
  else if (Copy(S, 1, 5) = 'STEP ') and (ProgressPage <> nil) then
    ProgressPage.SetText(Copy(S, 6, Length(S)), '');
  Log('> ' + S);
end;

function BuildArgs(): String;
var
  Disc, Elf: String;
begin
  Result := '-NoProfile -ExecutionPolicy Bypass -File ' + AddQuotes(ExpandConstant('{app}\installer\windows\build_game.ps1'));
  Disc := Trim(DiscPage.Values[0]);
  Elf := Trim(DiscPage.Values[1]);
  if Disc <> '' then
    Result := Result + ' -Disc ' + AddQuotes(Disc);
  if Elf <> '' then
    Result := Result + ' -Eboot ' + AddQuotes(Elf);
end;

procedure BuildGame();
var
  PowerShell: String;
  Code: Integer;
begin
  BuildResult := '';
  if CpuTooOld then
  begin
    BuildResult := 'The game was not built: this PC''s processor isn''t supported (it has no AVX2).';
    exit;
  end;
  if BuildPage.SelectedValueIndex = BuildNone then
    exit;
  if VsState <> VsReady then
  begin
    BuildResult := 'Microsoft''s C++ tools are not ready yet, so the game was not built. Run Setup again, or install them and use Rebuild game in the Start menu.';
    exit;
  end;
  if (Trim(DiscPage.Values[0]) = '') and (Trim(DiscPage.Values[1]) = '') and not HaveEboot() then
  begin
    BuildResult := 'No disc was given, so the game was not built. Use Rebuild game in the Start menu.';
    exit;
  end;
  PowerShell := ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe');
  if BuildPage.SelectedValueIndex = BuildBackground then
  begin
    Exec(ExpandConstant('{cmd}'), '/c "' + AddQuotes(PowerShell) + ' ' + BuildArgs() + ' -Background || pause"',
         ExpandConstant('{app}'), SW_SHOWMINNOACTIVE, ewNoWait, Code);
    BuildResult := 'The game is being built in the background (a minimized window in the taskbar). You can play once it has finished.';
    exit;
  end;
  ProgressPage := CreateOutputProgressPage('Building the game', 'Building the game from your disc. This takes about 30 to 90 minutes.');
  ProgressPage.SetText('Starting', '');
  ProgressPage.SetProgress(0, 100);
  ProgressPage.Show;
  try
    SetupErrors := '';
    if not ExecAndLogOutput(PowerShell, BuildArgs(), ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, Code, @CollectOutput) then
      Code := -1;
    if Code <> 0 then
      BuildResult := 'Building the game failed:' + #13#10 + SetupErrors + #13#10 +
        'The logs are in ' + ExpandConstant('{app}\installer\work') + '. Rebuild game in the Start menu tries again.';
  finally
    ProgressPage.Hide;
    ProgressPage := nil;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
    BuildGame();
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  { An install already there: the last button says Update, and the old disc and EBOOT are reused. }
  if (CurPageID = wpReady) and AlreadyInstalled() then
  begin
    WizardForm.NextButton.Caption := 'Update';
    WizardForm.ReadyLabel.Caption := 'Setup is ready to update MotorStorm PCific Rift to {#AppVersion}. Saves, settings and mods are kept, and the game is rebuilt.';
  end;
  if (CurPageID = wpFinished) and (BuildResult <> '') then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 + BuildResult
  else if (CurPageID = wpFinished) and not GameBuilt() then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'The game is not built yet: use Rebuild game in the Start menu.';
end;

{ Saves live in hdd0; they are removed only when the player says so. }
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Saves: String;
begin
  if CurUninstallStep <> usPostUninstall then
    exit;
  Saves := ExpandConstant('{app}\hdd0');
  if DirExists(Saves) and not UninstallSilent() and
     (MsgBox('Also delete your saved games (' + Saves + ')?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES) then
    DelTree(Saves, True, True, True);
end;
