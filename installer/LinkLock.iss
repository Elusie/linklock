; LinkLock.iss -- the Swedish Setup wizard for LinkLock (x64).
;
; Build:  build\build.ps1            (compiles the driver and the programs into out\)
;         build\make-package.ps1     (signs the driver package into dist\driver)
;         installer\build-installer.ps1   (runs ISCC on this file)
;
; What the wizard does, in order: welcome -> "viktigt att veta" -> tasks (start with Windows)
; -> ready -> files -> elevated driver install (installer\linklock-setup-helpers.ps1) -> finish.
;
; The driver install needs the certificate trust, the registry permission and the driver store
; work, so everything except the file copy lives in the helper script, which is also what the
; uninstaller calls.

#define MyAppName      "LinkLock"
; MyAppVersion is the driver's version: keep it equal to DriverVer's version field in
; driver\lkidd\lkidd.inf (currently 0.1.0.0, four parts there and three here), so the setup says
; the same thing as the package. The release level is the channel: alpha means the install and
; uninstall round-trips have not been run on a machine other than the one that built it.
#define MyAppVersion   "0.1.0"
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
; The setup's OWN version resource: AppVersion is what lands in ProductVersion, and this ISCC
; (6.7.3) knows no VersionVersion/VersionDescription/VersionCompany directive, so the file
; version field stays empty by construction. The number a report has to quote is therefore in the
; file NAME (LinkLock-Setup-0.1.0-alpha.exe), in the wizard title, and in the resources of the
; programs inside: lktray.exe and lkctl.exe both say "0.1.0 alpha", and `lkctl version` prints it.
; AppPublisher is what fills CompanyName.
; the setup itself is not signed with anything: see README.md about the test certificate
SignedUninstaller=no

[Languages]
; Swedish.isl comes from the Inno Setup distribution it was written with, kept in the repo so
; the wizard is Swedish (including its buttons) wherever it is built.
Name: "sv"; MessagesFile: "languages\Swedish.isl"

[Tasks]
Name: "autostart"; \
  Description: "Starta LinkLock i bakgrunden när Windows startar"; \
  GroupDescription: "Ytterligare uppgifter:"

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

[Icons]
Name: "{group}\{#MyAppName}";        Filename: "{app}\lktray.exe"
Name: "{group}\Läs README";          Filename: "{app}\docs\README.md"
Name: "{autoprograms}\{#MyAppName}"; Filename: "{app}\lktray.exe"

[Registry]
; "starta i Windows" = the ordinary Run key, for every user on the machine
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\CurrentVersion\Run"; \
  ValueType: string; ValueName: "LinkLock"; ValueData: """{app}\lktray.exe"""; \
  Tasks: autostart; Flags: uninsdeletevalue

[Run]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; \
  Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\pkg\linklock-setup-helpers.ps1"" -Mode install -AppDir ""{app}"""; \
  StatusMsg: "Installerar den virtuella skärmenheten..."; \
  Flags: runhidden waituntilterminated
Filename: "{app}\lktray.exe"; Description: "Starta LinkLock nu"; \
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
var
  InfoPage: TWizardPage;

procedure AddInfoPage;
var
  Memo: TNewMemo;
begin
  InfoPage := CreateCustomPage(wpWelcome,
    'Viktigt att veta', 'Läs det här innan du installerar LinkLock');
  Memo := TNewMemo.Create(InfoPage.Surface);
  Memo.Parent := InfoPage.Surface;
  Memo.ReadOnly := True;
  Memo.WordWrap := True;
  Memo.ScrollBars := ssVertical;
  Memo.Left := 0;
  Memo.Top := 0;
  Memo.Width := InfoPage.SurfaceWidth;
  Memo.Height := InfoPage.SurfaceHeight;
  Memo.Lines.Text :=
    'LinkLock lägger till en egen virtuell skärmenhet, LinkLock Virtual Display Adapter, och ' +
    'ett program i meddelandefältet. Installationen kräver administratör.' + #13#10#13#10 +
    'DETTA ÄR EN ALFAVERSION' + #13#10 +
    'Den här utgåvan har inte provkörts på någon annan dator än den där den byggdes. Den som ' +
    'installerar bör ha en extra skärm och kunna starta om datorn, och räkna med att skärmarna ' +
    'släcks och tänds under installationen.' + #13#10#13#10 +
    'CERTIFIKATET' + #13#10 +
    'Windows laddar bara en drivrutin som är signerad. Paketet är därför signat med LinkLocks ' +
    'eget självsignerade testcertifikat, och under installationen läggs certifikatet in i ' +
    'Windows egen lista över betrodda certifikat (Rot och TrustedPublisher). Det är ett ' +
    'testcertifikat och inte en säkerhetsgräns. Avinstallationen tar bort certifikatet igen.' +
    'VAD SOM SKRIVS' + #13#10 +
    'Programmen läggs i C:\Program Files\LinkLock. Inställningarna sparas i registernyckeln ' +
    'HKEY_LOCAL_MACHINE\SOFTWARE\LinkLock och loggarna skrivs i C:\ProgramData\LinkLock. ' +
    'Drivrutinen läggs i Windows drivrutinsarkiv.' + #13#10#13#10 +
    'SKÄRMAR OCH FÖNSTER' + #13#10 +
    'Installationen skapar en extra skärm. LinkLock kan visa dina sparade skärmar på den, och ' +
    'då flyttas fönstren till den plats de hade tidigare. Vill du inte det kan du låta bli att ' +
    'länka.';
end;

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
        'Filerna är installerade, men installationen av den virtuella skärmenheten ' +
        'lyckades inte (' + SetupStatusText + ').' + #13#10#13#10 +
        'Mer står i C:\ProgramData\LinkLock\setup.log.',
        mbError, MB_OK);
end;

procedure InitializeWizard;
begin
  AddInfoPage;
end;
