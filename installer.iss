[Setup]
AppName=StageKeys
AppVersion=1.0
AppPublisher=Chamod Nimsara
DefaultDirName={autopf}\StageKeys
PrivilegesRequired=lowest
OutputDir=installer
OutputBaseFilename=StageKeys-Setup
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes

[Files]
Source: "build\StageKeys_artefacts\Release\StageKeys.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autodesktop}\StageKeys"; Filename: "{app}\StageKeys.exe"
Name: "{autoprograms}\StageKeys"; Filename: "{app}\StageKeys.exe"
