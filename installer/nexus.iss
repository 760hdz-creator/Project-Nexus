; Project Nexus installer (Inno Setup 6). Build: python -I tools/package.py, then
;   iscc installer\nexus.iss   ->  dist\ProjectNexus-Setup-<ver>.exe
; Ships only Project Nexus code + licensed third-party parts (tools/package.py allowlist). The games are
; built on the player's PC from their own disc image / mod download by the launcher's SET UP button.
; Version: <repo>/VERSION (also read by the launcher's update check and the game build stamp).
#define AppVer Trim(FileRead(FileOpen(AddBackslash(SourcePath) + "..\VERSION")))
#define Stage "..\dist\ProjectNexus"

[Setup]
AppId={{6C1E8B0A-3F4D-4E59-9B7A-8E5C2D1F0A11}
AppName=Project Nexus
AppVersion={#AppVer}
AppPublisher=8gram Labs
DefaultDirName={localappdata}\Project Nexus
DefaultGroupName=Project Nexus
DisableProgramGroupPage=yes
; Per-user install: the launcher builds games into the install folder, so it must stay writable.
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist
OutputBaseFilename=ProjectNexus-Setup-{#AppVer}
SetupIconFile=..\runtime\res\icon.ico
UninstallDisplayIcon={app}\runtime\build\launcher.exe
Compression=lzma2/max
SolidCompression=yes
; Dark wizard (Inno 6.7+) with art from installer/art (python tools/gen_installer_art.py).
WizardStyle=modern dark
WizardImageFile=art\side_100.png,art\side_125.png,art\side_150.png,art\side_200.png
WizardSmallImageFile=art\small_100.png,art\small_125.png,art\small_150.png,art\small_200.png
WizardImageBackColor=#0e0f16
DisableWelcomePage=no
DisableDirPage=auto
WizardBackColor=#0e0f16
WizardSizePercent=110
; Each built game needs several GB (generated C++ + objects); see the Ready page text.
ExtraDiskSpaceRequired=8589934592

[Messages]
WelcomeLabel1=Welcome to Project Nexus
WelcomeLabel2=Super Smash Bros. Brawl, natively recompiled for Windows, with Project+ and REX built in.%n%n• Native PC port: no emulator, any controller or keyboard%n• Online play with rollback netcode and spectating (Steam)%n• Your game, your files: nothing from the disc is included. Project Nexus builds the game on this PC from your own copy.%n%nSetup takes about a minute. If you install the build tools, Windows asks once to allow "Windows PowerShell" to make changes: click Yes.
ReadyLabel2a=Setup will install Project Nexus.%n%nNo game files are included. After setup, open Project Nexus and press SET UP: it asks for your own Super Smash Bros. Brawl (USA, Rev 2) disc image (tested with the .wbfs version) (and your Project+ or REX download for those), then builds the game on this PC (10-40 minutes; about 7 GB for the extracted Brawl files plus 1-2 GB per game).
WizardSelectTasks=Build tools and shortcuts
SelectTasksDesc=Project Nexus builds each game on your PC from your own files.
SelectTasksLabel2=About the build tools: Windows will ask "Do you want to allow Windows PowerShell to make changes to your device?" Click Yes. That is Project Nexus installing the free tools it needs to build the games (Microsoft Visual C++ Build Tools and LLVM, downloaded from their official sites). It asks only once; Microsoft's installer window then shows the progress (15-30 minutes). If you click No, Project Nexus still installs but cannot build games until you run setup again and click Yes.%n%nWant to check it first? The script is plain text: installer\install_toolchain.ps1 in the install folder.%n%nDefender: Microsoft Defender sometimes wrongly flags the programs Project Nexus builds on your PC (they are new and unsigned). The last option excludes only the Project Nexus folder; uninstalling removes the exclusion.
FinishedHeadingLabel=Project Nexus is installed
FinishedLabel=Open Project Nexus, pick a game and press SET UP.%n%nYou need: your Super Smash Bros. Brawl disc image, and for Project+ / REX their Wii download (.zip/.rar/.7z or the extracted folder).%n%nTested with the .wbfs of Super Smash Bros. Brawl (USA, Canada) (Rev 2), game ID RSBE01. An .iso of the same version should work too; other regions and revisions are not supported.

[Tasks]
Name: buildtools; Description: "Install the build tools (Microsoft C++ Build Tools + LLVM, free, about 3 GB download; needed to set up a game; skips what is already installed)"
Name: desktopicon; Description: "Create a desktop shortcut"
Name: defender; Description: "Exclude the Project Nexus folder from Microsoft Defender scans (recommended if Defender wrongly flags the game files it builds on this PC)"; Flags: unchecked

[Files]
Source: "{#Stage}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion
Source: "install_toolchain.ps1"; DestDir: "{app}\installer"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Project Nexus"; Filename: "{app}\runtime\build\launcher.exe"; WorkingDir: "{app}\runtime\build"
Name: "{autodesktop}\Project Nexus"; Filename: "{app}\runtime\build\launcher.exe"; WorkingDir: "{app}\runtime\build"; Tasks: desktopicon

[Run]
Filename: "powershell.exe"; Parameters: "-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File ""{app}\installer\install_toolchain.ps1"""; Verb: runas; Flags: shellexec waituntilterminated runhidden; StatusMsg: "Installing build tools (this can take 5-20 minutes)..."; Tasks: buildtools and not defender
Filename: "powershell.exe"; Parameters: "-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File ""{app}\installer\install_toolchain.ps1"" -ExcludeDir ""{app}"""; Verb: runas; Flags: shellexec waituntilterminated runhidden; StatusMsg: "Installing build tools (this can take 5-20 minutes)..."; Tasks: buildtools and defender; Check: not WizardSilent
Filename: "powershell.exe"; Parameters: "-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File ""{app}\installer\install_toolchain.ps1"" -ExcludeDir ""{app}"" -NoTools"; Verb: runas; Flags: shellexec waituntilterminated runhidden; StatusMsg: "Adding the Defender exclusion..."; Tasks: defender and not buildtools; Check: not WizardSilent
Filename: "{app}\runtime\build\launcher.exe"; Description: "Open Project Nexus"; Flags: nowait postinstall skipifsilent
; Update from the launcher (it runs us with /SILENT): start the new launcher when done.
Filename: "{app}\runtime\build\launcher.exe"; Flags: nowait; Check: WizardSilent

[UninstallRun]
; Remove the Defender exclusion again (no-op when it was never added).
Filename: "powershell.exe"; Parameters: "-NoProfile -NonInteractive -WindowStyle Hidden -Command ""Remove-MpPreference -ExclusionPath '{app}'"""; Verb: runas; Flags: shellexec waituntilterminated runhidden; RunOnceId: "RemoveDefenderExclusion"; Tasks: defender

[UninstallDelete]
; Everything the launcher built or extracted from the player's files.
Type: filesandordirs; Name: "{app}\Disc"
Type: filesandordirs; Name: "{app}\assets"
Type: filesandordirs; Name: "{app}\generated"
Type: filesandordirs; Name: "{app}\generated_pplus"
Type: filesandordirs; Name: "{app}\generated_rex"
Type: filesandordirs; Name: "{app}\runtime"
Type: filesandordirs; Name: "{app}\recomp"
Type: filesandordirs; Name: "{app}\logs"
Type: filesandordirs; Name: "{app}\Project+.v3.2.1.Wii"
Type: filesandordirs; Name: "{app}\REX Release 0* Hotfix 1 - Wii"

[Code]
// Update mode: when Project Nexus is already installed (this AppId's uninstall entry), say so on the
// welcome page, keep the folder (DisableDirPage=auto), untick the build tools if they are installed,
// and ask before installing an older version over a newer one.
const
  UninstKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{6C1E8B0A-3F4D-4E59-9B7A-8E5C2D1F0A11}_is1';

function InstalledVersion: String;
begin
  Result := '';
  if not RegQueryStringValue(HKCU, UninstKey, 'DisplayVersion', Result) then
    RegQueryStringValue(HKLM, UninstKey, 'DisplayVersion', Result);
end;

function ToolsInstalled: Boolean;
begin
  Result := FileExists(ExpandConstant('{commonpf32}\Microsoft Visual Studio\Installer\vswhere.exe')) and
            FileExists(ExpandConstant('{commonpf64}\LLVM\bin\clang-cl.exe'));
end;

function InitializeSetup: Boolean;
var
  Old: String;
  OldV, NewV: Int64;
begin
  Result := True;
  Old := InstalledVersion;
  if (Old <> '') and StrToVersion(Old, OldV) and StrToVersion('{#AppVer}', NewV) and (ComparePackedVersion(OldV, NewV) > 0) then
    Result := SuppressibleMsgBox('Project Nexus ' + Old + ' is installed, which is newer than this installer ({#AppVer}).' + #13#10#13#10 +
      'Install the older version anyway?', mbConfirmation, MB_YESNO, IDNO) = IDYES;
end;

procedure InitializeWizard;
var
  Old: String;
begin
  Old := InstalledVersion;
  if Old = '' then
    Exit;
  WizardForm.WelcomeLabel1.Caption := 'Update Project Nexus';
  if Old = '{#AppVer}' then
    WizardForm.WelcomeLabel2.Caption := 'Project Nexus {#AppVer} is already installed. Setup will repair it (same version).' + #13#10#13#10 +
      'Your built games, saves, settings and game files stay.'
  else
    WizardForm.WelcomeLabel2.Caption := 'Installed: ' + Old + #13#10 + 'New: {#AppVer}' + #13#10#13#10 +
      'Setup updates Project Nexus in its current folder. Your built games, saves, settings and game files stay.' + #13#10#13#10 +
      'After the update, open Project Nexus and press UPDATE GAME once per game (it only rebuilds what changed, usually a few minutes).';
end;

procedure CurPageChanged(CurPageID: Integer);
var
  I: Integer;
begin
  // Build tools already on this PC: untick that task (it would only ask for admin rights to skip everything).
  if (CurPageID = wpSelectTasks) and ToolsInstalled then
    for I := 0 to WizardForm.TasksList.Items.Count - 1 do
      if Pos('build tools', WizardForm.TasksList.ItemCaption[I]) > 0 then
        WizardForm.TasksList.Checked[I] := False;
end;
