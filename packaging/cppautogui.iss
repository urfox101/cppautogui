#ifndef PackageVersion
  #error Pass /DPackageVersion=<version> or use build-windows-installer.ps1.
#endif
#ifndef DistributionRoot
  #define DistributionRoot ".."
#endif

[Setup]
AppId={{892AFE62-26F4-4DD0-93F7-05965D33F4A4}
AppName=cppautogui
AppVersion={#PackageVersion}
VersionInfoVersion={#PackageVersion}
DefaultDirName={localappdata}\Programs\cppautogui
DefaultGroupName=cppautogui
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
SourceDir={#DistributionRoot}
LicenseFile=LICENSE.txt
OutputBaseFilename=cppautogui-v{#PackageVersion}-windows-x86_64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\bin\cppautogui-control.exe

[Files]
Source: "windows-x86_64\cppautogui-control.exe"; DestDir: "{app}\bin"; Flags: ignoreversion
Source: "windows-x86_64\cheat_sheet.exe"; DestDir: "{app}\bin"; Flags: ignoreversion
Source: "windows-x86_64\libautogui.a"; DestDir: "{app}\lib"; Flags: ignoreversion
Source: "include\autogui\*.hpp"; DestDir: "{app}\include\autogui"; Flags: ignoreversion recursesubdirs
Source: "README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "LICENSE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\cppautogui command-line help"; Filename: "{cmd}"; Parameters: "/d /k .\cppautogui-control.exe --help"; WorkingDir: "{app}\bin"
Name: "{group}\cppautogui README"; Filename: "{sys}\notepad.exe"; Parameters: """{app}\README.md"""
