; StarCopy v0.7.0 Unified Multi-Arch Inno Setup 6 Installer (x64 + WOW64 x86 + XP Portable & Hook)
; Build via: .\build.ps1 -UnifiedInstaller

#ifndef MyAppVersion
  #define MyAppVersion "0.7.0"
#endif

#define MyAppName      "StarCopy"
#define MyAppPublisher "ShternWare"
#define MyAppExeName   "StarCopy.exe"
#define MyAppDllName   "StarCopyShell.dll"

[Setup]
AppId={{7B4E2D91-3C18-4F6A-A82E-19D5C6E0B412}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion} (Universal x64/x86/XP)
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
AllowNoIcons=yes
OutputDir=bin
OutputBaseFilename=StarCopySetup-v{#MyAppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible x86compatible
ArchitecturesInstallIn64BitMode=x64compatible
DisableProgramGroupPage=yes
UninstallDisplayIcon={app}\{#MyAppExeName}
SetupIconFile=src\common\StarCopy.ico
CloseApplications=force
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "shellcom";   Description: "Register Shell COM drop-in (x64 + WOW6432Node x86 IFileOperation + SHFileOperationW hook)"; GroupDescription: "Windows Shell Integration:"; Flags: checkedonce
Name: "pastehook";  Description: "Start Explorer Ctrl+V paste interceptor + engine daemon + LAN Peer at logon"; GroupDescription: "Windows Shell Integration:"; Flags: checkedonce
Name: "addtopath";  Description: "Add StarCopy CLI to user PATH"; GroupDescription: "Command Line:"; Flags: checkedonce
Name: "clishims";   Description: "Install safe robocopy.exe & xcopy.exe PATH shims (zero System32 edits)"; GroupDescription: "Command Line:"; Flags: unchecked
Name: "xpportable"; Description: "Include standalone Windows XP SP3+ portable engine & hook DLL (legacy\)"; GroupDescription: "Legacy OS Portability:"; Flags: checkedonce

[Files]
; 64-bit Windows binaries (includes 32-bit StarCopyShell-x86.dll for WOW6432Node 32-bit app interception!)
Source: "bin\StarCopy.exe";          DestDir: "{app}"; DestName: "StarCopy.exe";          Flags: ignoreversion; Check: IsWin64
Source: "bin\StarCopyShell.dll";     DestDir: "{app}"; DestName: "StarCopyShell.dll";     Flags: ignoreversion restartreplace uninsrestartdelete; Check: IsWin64
Source: "bin\StarCopyShell-x86.dll"; DestDir: "{app}"; DestName: "StarCopyShell-x86.dll"; Flags: ignoreversion restartreplace uninsrestartdelete; Check: IsWin64

; 32-bit Windows (Vista/7/8/10/11 x86) binaries
Source: "bin\StarCopy-x86.exe";      DestDir: "{app}"; DestName: "StarCopy.exe";          Flags: ignoreversion; Check: not IsWin64
Source: "bin\StarCopyShell-x86.dll"; DestDir: "{app}"; DestName: "StarCopyShell.dll";     Flags: ignoreversion restartreplace uninsrestartdelete; Check: not IsWin64

; Standalone Windows XP SP3+ x86 portable binary + XP SHFileOperationW hook DLL (zero Vista+ PE imports)
Source: "bin\StarCopy-xp.exe";       DestDir: "{app}\legacy"; DestName: "StarCopy-xp.exe";    Flags: ignoreversion; Tasks: xpportable
Source: "bin\StarCopyXpHook.dll";    DestDir: "{app}\legacy"; DestName: "StarCopyXpHook.dll"; Flags: ignoreversion; Tasks: xpportable

; Documentation & Version
Source: "README.md";                 DestDir: "{app}"; Flags: ignoreversion
Source: "VERSION";                   DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\StarCopy Theme Preview"; Filename: "{app}\{#MyAppExeName}"; Parameters: "--preview-theme --hide-console"
Name: "{group}\StarCopy Status";        Filename: "{app}\{#MyAppExeName}"; Parameters: "--status"
Name: "{group}\Uninstall StarCopy";     Filename: "{uninstallexe}"

[Registry]
Root: HKCU; Subkey: "Environment"; ValueType: expandsz; ValueName: "Path"; ValueData: "{olddata};{app}"; Tasks: addtopath; Check: NeedsAddPath(ExpandConstant('{app}'))

[Run]
Filename: "{app}\{#MyAppExeName}"; Parameters: "--install-shell";     Flags: runhidden waituntilterminated; Tasks: shellcom
Filename: "{app}\{#MyAppExeName}"; Parameters: "--install-hook";      Flags: runhidden waituntilterminated; Tasks: pastehook
Filename: "{app}\{#MyAppExeName}"; Parameters: "--install-cli-shims"; Flags: runhidden waituntilterminated; Tasks: clishims
Filename: "{app}\{#MyAppExeName}"; Parameters: "--daemon --hook --peer --silent --hide-console"; Flags: nowait runhidden skipifsilent; Tasks: pastehook

[UninstallRun]
Filename: "{app}\{#MyAppExeName}"; Parameters: "--release-cli-shims"; Flags: runhidden waituntilterminated; RunOnceId: "StarCopyReleaseShims"
Filename: "{app}\{#MyAppExeName}"; Parameters: "--release-shell";     Flags: runhidden waituntilterminated; RunOnceId: "StarCopyReleaseShell"
Filename: "{app}\{#MyAppExeName}"; Parameters: "--release-hook";      Flags: runhidden waituntilterminated; RunOnceId: "StarCopyReleaseHook"
Filename: "taskkill.exe";          Parameters: "/F /IM {#MyAppExeName}"; Flags: runhidden waituntilterminated; RunOnceId: "StarCopyStopDaemon"

[Code]
function NeedsAddPath(Param: string): boolean;
var
  OrigPath: string;
begin
  if not RegQueryStringValue(HKEY_CURRENT_USER, 'Environment', 'Path', OrigPath) then
  begin
    Result := True;
    exit;
  end;
  Result := Pos(';' + Uppercase(Param) + ';', ';' + Uppercase(OrigPath) + ';') = 0;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if CurStep = ssInstall then
  begin
    { Stop any running StarCopy daemon before replacing binaries on upgrade }
    Exec('taskkill.exe', '/F /IM StarCopy.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  end;
end;
