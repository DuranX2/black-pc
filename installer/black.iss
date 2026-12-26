; Installer for the BLACK PC port (Inno Setup 6). Built by tools\make_release.ps1 when Inno Setup is installed:
;   ISCC.exe /DAppVersion=0.5.0 /DSourceDir=<staged port folder> /O<output folder> installer\black.iss
; Installs per user (no administrator rights): the port writes its saves, settings and log beside black.exe, so it
; must live in a folder the user can write to. Layout: {app}\port\black.exe; the first start opens the port's setup
; window (src/setup.cpp), which extracts the player's own disc image to {app}\game. Nothing of the game is in here.
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef SourceDir
  #define SourceDir "..\dist\port"
#endif

[Setup]
AppId={{7B4C1E52-3A4F-4C7B-9C0E-6B1D2E8A5F31}
AppName=BLACK PC port
AppVersion={#AppVersion}
AppPublisher=BLACK PC port contributors
DefaultDirName={localappdata}\Programs\BLACK PC port
DefaultGroupName=BLACK PC port
PrivilegesRequired=lowest
DisableProgramGroupPage=yes
OutputBaseFilename=black-pc-{#AppVersion}-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
LicenseFile={#SourceDir}\LICENSE.txt
UninstallDisplayIcon={app}\port\black.exe
SetupIconFile=..\loader\res\black.ico
WizardImageFile=wizard.bmp,wizard-2x.bmp
WizardSmallImageFile=wizard-small.bmp,wizard-small-2x.bmp

[Files]
Source: "{#SourceDir}\black.exe"; DestDir: "{app}\port"; Flags: ignoreversion
Source: "{#SourceDir}\blackrt.dll"; DestDir: "{app}\port"; Flags: ignoreversion
Source: "{#SourceDir}\README.md"; DestDir: "{app}\port"; Flags: ignoreversion
Source: "{#SourceDir}\LICENSE.txt"; DestDir: "{app}\port"; Flags: ignoreversion

[Icons]
Name: "{group}\BLACK"; Filename: "{app}\port\black.exe"; WorkingDir: "{app}\port"
Name: "{group}\BLACK - choose the game again"; Filename: "{app}\port\black.exe"; Parameters: "--setup"; WorkingDir: "{app}\port"
Name: "{group}\Uninstall BLACK PC port"; Filename: "{uninstallexe}"
Name: "{userdesktop}\BLACK"; Filename: "{app}\port\black.exe"; WorkingDir: "{app}\port"; Tasks: desktopicon

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Run]
Filename: "{app}\port\black.exe"; Description: "Start BLACK (choose your disc image)"; WorkingDir: "{app}\port"; Flags: nowait postinstall skipifsilent

[UninstallDelete]
; the port's own files; the extracted game ({app}\game) and the saves (port\savedata) are kept unless the player
; deletes them (asked below)
Type: files; Name: "{app}\port\black.log"
Type: files; Name: "{app}\port\black.ico"
Type: filesandordirs; Name: "{app}\port\cache"

[Code]
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    if DirExists(ExpandConstant('{app}\game')) or DirExists(ExpandConstant('{app}\port\savedata')) then
      if MsgBox('Also delete the extracted game files, your saved games and your settings?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
        DelTree(ExpandConstant('{app}'), True, True, True);
end;
