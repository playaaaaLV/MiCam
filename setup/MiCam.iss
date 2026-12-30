; Built by build.ps1 -Iscc <path to ISCC.exe>
[Setup]
AppId={{7D0B7C52-3E0B-4B7E-9C55-2B1E6B0A4C19}
AppName=MiCam
AppVersion={#AppVersion}
AppMutex=MiCam-single-instance
DefaultDirName={localappdata}\Programs\MiCam
DisableProgramGroupPage=yes
DisableDirPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
UninstallDisplayName=MiCam
UninstallDisplayIcon={app}\MiCam.exe
SetupIconFile=..\res\app.ico
VersionInfoVersion={#AppVersion}
OutputBaseFilename=MiCam-{#AppVersion}-x64-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "..\release\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs

[Icons]
Name: "{userprograms}\MiCam"; Filename: "{app}\MiCam.exe"
Name: "{userdesktop}\MiCam"; Filename: "{app}\MiCam.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\MiCam.exe"; Description: "Start MiCam"; Flags: nowait postinstall skipifsilent

[Code]
procedure CurUninstallStepChanged(Step: TUninstallStep);
begin
  if (Step = usPostUninstall) and DirExists(ExpandConstant('{localappdata}\MiCam')) then
    if SuppressibleMsgBox('Also delete the MiCam settings and the saved sign-in?', mbConfirmation,
                          MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES then
      DelTree(ExpandConstant('{localappdata}\MiCam'), True, True, True);
end;
