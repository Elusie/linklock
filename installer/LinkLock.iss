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
; MyAppVersion is the release number - app/version.h LK_VERSION_STRING, and it goes up with every
; release (0.1.0, 0.1.1, ...). The driver package keeps its own number in driver\lkidd\lkidd.inf
; (DriverVer, four parts) and only moves when lkidd.dll itself changes: replacing a driver package
; whose number HAS moved takes the adapter down once, so an app-only release ships the driver
; unchanged and the wizard re-adds the same package. `lkctl version` prints both numbers.
; The release level is the channel: alpha means the install and uninstall round-trips have not been
; run on a machine other than the one that built it.
#define MyAppVersion   "0.1.1"
#define MyAppChannel   "alpha"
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
; pages, so the copy installed into {app}\docs is the one that stays readable afterwards.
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
; the user's own settings: never overwrite an existing file, never remove it on uninstall
Source: "..\out\lktray.ini";           DestDir: "{app}"; Flags: onlyifdoesntexist uninsneveruninstall
Source: "..\dist\driver\lkidd.dll";    DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\dist\driver\lkidd.inf";    DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\dist\driver\lkidd.cat";    DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\dist\driver\linklock-test.cer"; DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "linklock-setup-helpers.ps1";  DestDir: "{app}\pkg"; Flags: ignoreversion
Source: "..\README.md";                DestDir: "{app}\docs"; Flags: ignoreversion isreadme
Source: "..\LICENSE";                  DestDir: "{app}\docs"; Flags: ignoreversion
Source: "..\CHANGELOG.md";             DestDir: "{app}\docs"; Flags: ignoreversion

[Icons]
; The Start Menu folder is the shortcut set: the agent, the same window opened read only, the
; documentation and the uninstaller. A desktop shortcut only when the task is ticked.
Name: "{group}\{#MyAppName}";                     Filename: "{app}\lktray.exe"
Name: "{group}\{#MyAppName} window (read only)";  Filename: "{app}\lktray.exe"; Parameters: "--view"
Name: "{group}\Read me";                          Filename: "{app}\docs\README.md"
Name: "{group}\Uninstall {#MyAppName}";           Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}";               Filename: "{app}\lktray.exe"; Tasks: desktopicon

[Registry]
; "start with Windows" = the ordinary Run key, for every user on the machine
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\CurrentVersion\Run"; \
  ValueType: string; ValueName: "LinkLock"; ValueData: """{app}\lktray.exe"""; \
  Tasks: autostart; Flags: uninsdeletevalue

[Run]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; \
  Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\pkg\linklock-setup-helpers.ps1"" -Mode install -AppDir ""{app}"""; \
  StatusMsg: "Installing the virtual display adapter..."; \
  Flags: runhidden waituntilterminated
Filename: "{app}\lktray.exe"; Description: "Start LinkLock now"; \
  Flags: postinstall nowait skipifsilent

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
