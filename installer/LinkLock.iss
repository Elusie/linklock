; LinkLock.iss -- the LinkLock setup wizard (x64).
;
; Build:  build\build.ps1                  (compiles the driver and the programs into out\)
;         build\make-package.ps1           (signs the driver package into dist\driver)
;         installer\build-installer.ps1    (runs ISCC on this file)
;
; What the wizard does, in order: welcome -> license (LICENSE) -> tasks (start with Windows,
; desktop shortcut) -> ready -> files -> elevated driver install
; (installer\linklock-setup-helpers.ps1) -> finish.
;
; The driver install needs the certificate trust, the registry permission and the driver store
; work, so everything except the file copy lives in the helper script, which is also what the
; uninstaller calls.
;
; The wizard is English like the rest of the product: this is a general program, not one company's
; Swedish booking tool, so there are no Swedish strings and no localised .isl in here. The one page
; that asks the person to read something is the license page (MIT, repo root LICENSE).

#define MyAppName      "LinkLock"
; MyAppVersion is the release number, taken from app/version.h (LK_VERSION_STRING) by
; installer/build-installer.ps1 rather than kept here by hand: 0.1.1 went out with the wizard, the
; exe and Add/Remove Programs disagreeing because a person had to change both numbers. The driver
; package keeps its own number in driver\lkidd\lkidd.inf (DriverVer, four parts) and only moves when
; lkidd.dll itself changes: replacing a driver package whose number HAS moved takes the adapter down
; once, so an app-only release ships the driver unchanged and the wizard re-adds the same package.
; `lkctl version` prints both numbers. The release level is the channel: alpha means the install and
; uninstall round-trips have not been run on a machine other than the one that built it.
#define MyAppVersion GetEnv('LK_VERSION_STRING')
#define MyAppChannel GetEnv('LK_CHANNEL_A')
#if MyAppVersion == ""
  #error No version in the environment: compile this through installer\build-installer.ps1, which reads it from app\version.h.
#endif
#if MyAppChannel == ""
  #error No release channel in the environment: compile this through installer\build-installer.ps1.
#endif
#define MyAppPublisher "LinkLock"
#define MyAppURL       "https://github.com/Elusie/linklock"

[Setup]
; AppId never changes once a version has been published: Windows matches upgrades and the
; uninstall entry on it, not on the name.
AppId={{8D7B9F4C-1E63-4A9E-9C2D-7A5E0B3C1D44}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
UninstallDisplayIcon={app}\lktray.exe
UninstallDisplayName={#MyAppName} {#MyAppVersion} {#MyAppChannel}
; the driver is UMDF 2 against IddCx 1.10, which is inbox from Windows 10 2004 (build 19041)
MinVersion=10.0.19041
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
OutputDir=..\dist
OutputBaseFilename=LinkLock-Setup-{#MyAppVersion}-{#MyAppChannel}
SetupIconFile=..\out\linklock.ico
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
; The license page: the repo root LICENSE (MIT), shown as a page of its own. A silent install skips
; pages, so the copy installed into {app}\docs is the one that stays readable afterwards. LICENSE is
; the only document installed: README and CHANGELOG live in the repository, not on the machine.
LicenseFile=..\LICENSE
; The setup's OWN version resource: AppVersion is what lands in ProductVersion, and this ISCC
; (6.7.3) knows no VersionVersion/VersionDescription/VersionCompany directive, so the file
; version field stays empty by construction. The number a report has to quote is therefore in the
; file NAME (LinkLock-Setup-0.1.0-alpha.exe), in the wizard title, and in the resources of the
; programs inside: lktray.exe and lkctl.exe both say "0.1.0 alpha", and `lkctl version` prints it.
; AppPublisher is what fills CompanyName.
; the setup itself is not signed with anything: see README.md about the test certificate
SignedUninstaller=no

[Languages]
; English: the built-in message file of the Inno Setup version this was built with.
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "autostart"; Description: "Start LinkLock in the background when Windows starts"; \
  GroupDescription: "Additional tasks:"
Name: "desktopicon"; Description: "Create a desktop shortcut"; \
  GroupDescription: "Additional tasks:"; Flags: unchecked

[Files]
Source: "..\out\lktray.exe";           DestDir: "{app}"; Flags: ignoreversion
Source: "..\out\lkctl.exe";            DestDir: "{app}"; Flags: ignoreversion
Source: "..\out\linklock.ico";         DestDir: "{app}"; Flags: ignoreversion
; No lktray.ini here: an installed LinkLock keeps its settings, its pairing memory and its generated
; EDIDs in %LOCALAPPDATA%\LinkLock, and the first start writes them (0.2.1 shipped a dev leftover).
Source: "..\dist\driver\lkidd.dll";    DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\dist\driver\lkidd.inf";    DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\dist\driver\lkidd.cat";    DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\dist\driver\linklock-test.cer"; DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "linklock-setup-helpers.ps1";  DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\LICENSE";                  DestDir: "{app}\docs"; Flags: ignoreversion

; An upgrade over an earlier 0.2.x removes the documents those versions put in {app}\docs.
[InstallDelete]
Type: files; Name: "{app}\docs\README.md"
Type: files; Name: "{app}\docs\CHANGELOG.md"
Type: files; Name: "{group}\Read me.lnk"

[Icons]
; The Start Menu folder is the shortcut set: the agent, the same window opened read only and the
; uninstaller (0.2.2: no README or CHANGELOG is installed and the wizard offers no read-me to open).
; A desktop shortcut only when the task is ticked.
Name: "{group}\{#MyAppName}";                     Filename: "{app}\lktray.exe"
Name: "{group}\{#MyAppName} window (read only)";  Filename: "{app}\lktray.exe"; Parameters: "--view"
Name: "{group}\Uninstall {#MyAppName}";           Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}";               Filename: "{app}\lktray.exe"; Tasks: desktopicon

[Registry]
; "Start with Windows" = the per-user Run key that the app's own checkbox reads and writes, with
; --background so a logon start is the tray icon only. 0.2.1 wrote an all-users key without the
; switch, which the app could neither see nor switch off. The old key is deleted on install.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; \
  ValueType: string; ValueName: "LinkLock"; ValueData: """{app}\lktray.exe"" --background"; \
  Tasks: autostart; Flags: uninsdeletevalue
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\CurrentVersion\Run"; \
  ValueType: none; ValueName: "LinkLock"; Flags: deletevalue

[Run]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; \
  Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\pkg\linklock-setup-helpers.ps1"" -Mode install -AppDir ""{app}"""; \
  StatusMsg: "Installing the virtual display adapter..."; \
  Flags: runhidden waituntilterminated
Filename: "{app}\lktray.exe"; Description: "Start LinkLock now"; \
  Flags: postinstall nowait skipifsilent runasoriginaluser

[UninstallRun]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; \
  Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\pkg\linklock-setup-helpers.ps1"" -Mode uninstall -AppDir ""{app}"""; \
  RunOnceId: "LinkLockCleanup"; \
  Flags: runhidden waituntilterminated

[UninstallDelete]
Type: filesandordirs; Name: "{commonappdata}\LinkLock"
Type: dirifempty;     Name: "{app}\pkg"

[Code]
function SetupStatusText: string;
var
  Path: string;
  Lines: TArrayOfString;
begin
  Result := '';
  Path := ExpandConstant('{commonappdata}\LinkLock\setup-status.txt');
  if LoadStringsFromFile(Path, Lines) then
    if GetArrayLength(Lines) > 0 then
      Result := Trim(Lines[GetArrayLength(Lines) - 1]);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
    if SetupStatusText <> 'OK' then
      MsgBox(
        'The files are installed, but the virtual display adapter was not (' + SetupStatusText + ').' + #13#10#13#10 +
        'C:\ProgramData\LinkLock\setup.log has the details.',
        mbError, MB_OK);
end;
