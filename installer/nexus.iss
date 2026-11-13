; Project Nexus installer (Inno Setup 6). Build: python -I tools/package.py, then
;   iscc installer\nexus.iss   ->  dist\ProjectNexus-Setup-<ver>.exe
; Ships only Project Nexus code + licensed third-party parts (tools/package.py allowlist). The games are
; built on the player's PC from their own disc image / mod download by the launcher's SET UP button.
#define AppVer "0.1.0"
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
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist
OutputBaseFilename=ProjectNexus-Setup-{#AppVer}
SetupIconFile=..\runtime\res\icon.ico
UninstallDisplayIcon={app}\runtime\build\launcher.exe
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
; Each built game needs several GB (generated C++ + objects); see the Ready page text.
ExtraDiskSpaceRequired=8589934592

[Messages]
ReadyLabel2a=Setup will install Project Nexus.%n%nNo game files are included. After setup, open Project Nexus and press SET UP: it asks for your own Super Smash Bros. Brawl (USA) disc image (and your Project+ or REX download for those), then builds the game on this PC (10-40 minutes; about 7 GB for the extracted Brawl files plus 1-2 GB per game).

[Tasks]
Name: buildtools; Description: "Install the build tools (Microsoft C++ Build Tools + LLVM, free, about 3 GB download; needed to set up a game)"; Check: NeedsToolchain
Name: desktopicon; Description: "Create a desktop shortcut"

[Files]
Source: "{#Stage}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion
Source: "install_toolchain.ps1"; DestDir: "{app}\installer"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Project Nexus"; Filename: "{app}\runtime\build\launcher.exe"; WorkingDir: "{app}\runtime\build"
Name: "{autodesktop}\Project Nexus"; Filename: "{app}\runtime\build\launcher.exe"; WorkingDir: "{app}\runtime\build"; Tasks: desktopicon

[Run]
Filename: "powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\installer\install_toolchain.ps1"""; Verb: runas; Flags: shellexec waituntilterminated; StatusMsg: "Installing build tools (this can take 5-20 minutes)..."; Tasks: buildtools
Filename: "{app}\runtime\build\launcher.exe"; Description: "Open Project Nexus"; Flags: nowait postinstall skipifsilent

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
function NeedsToolchain: Boolean;
var
  VsWhere: String;
begin
  VsWhere := ExpandConstant('{commonpf32}\Microsoft Visual Studio\Installer\vswhere.exe');
  Result := (not FileExists(VsWhere)) or (not FileExists(ExpandConstant('{commonpf64}\LLVM\bin\clang-cl.exe')));
end;
