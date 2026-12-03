# Run the built setup silently on THIS machine, from an elevated context.
#
#   build\run-elevated.ps1 -File E:\Hermes Projects\linklock\installer\run-setup-silent.ps1 `
#                          -Log  E:\Hermes Projects\linklock\build\run-setup-silent.log
#   add -UninstallFirst for a clean reinstall (runs the registered uninstaller first)
#
# The wizard itself does the file copy and then calls {app}\pkg\linklock-setup-helpers.ps1 -Mode
# install for the certificate trust, the registry grant, the driver store and the device node. A
# silent run skips the pages (license included) and the "Start LinkLock now" postinstall line
# (skipifsilent), so this script prints what the helper reported and leaves starting the agent to
# whoever runs it - starting the agent re-asserts the wanted mirror set, which is desktop-visible.
#
# What it does to the desktop: the older lkidd package is deleted with /uninstall /force and the
# device node is re-created, so the LinkLock displays go out and come back. Windows moves the
# windows that were on them.
#
# PITFALL: never pass /DIR=C:\Program Files\LinkLock in an argument that does not survive quoting.
# Inno then reads the directory as C:\Program and puts the program at the root of C:, which is what
# happened the first time this script ran. The default ({autopf}\LinkLock) is what we want, so /DIR
# stays out unless -InstallDir is given, and that one quotes it for us.

param(
    [string]$InstallDir = '',
    [switch]$UninstallFirst,
    [switch]$OnlyUninstall,
    [switch]$KeepAgentDown
)

$ErrorActionPreference = 'Continue'
$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$Data = Join-Path $env:ProgramData 'LinkLock'
New-Item -ItemType Directory -Force -Path $Data | Out-Null
function Find-LinkLockUninstall {
    # Inno registers the entry under "<AppId>_is1"; searching by display name survives both that
    # suffix and a 64/32-bit hive difference.
    foreach ($root in @('HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall',
                        'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall')) {
        Get-ChildItem $root -ErrorAction SilentlyContinue | ForEach-Object {
            $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
            if ($p.DisplayName -like 'LinkLock*') { return $p }
        }
    }
    return $null
}

$setup = Get-ChildItem (Join-Path $Root 'dist') -Filter 'LinkLock-Setup-*.exe' |
         Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $setup) { throw "no LinkLock-Setup-*.exe under $Root\dist" }
Write-Host "setup: $($setup.FullName)  ($($setup.Length) bytes, $($setup.LastWriteTime))"

# The guard agent holds the device open and re-asserts the mirror set; stop it before the driver is
# taken out from under it.
Get-Process -Name 'lktray' -ErrorAction SilentlyContinue | ForEach-Object {
    Write-Host "stopping lktray agent (pid $($_.Id))"
    Stop-Process -Id $_.Id -Force
    Start-Sleep -Seconds 2
}

if ($UninstallFirst) {
    $entry = Find-LinkLockUninstall
    if ($entry) {
        $loc = $entry.InstallLocation
        $un = $entry.UninstallString.Trim('"')
        if (-not (Test-Path $un)) { throw "no uninstaller at $un" }
        Write-Host "uninstalling the install at $loc"
        $u = Start-Process -FilePath $un -ArgumentList '/VERYSILENT','/SUPPRESSMSGBOXES','/NORESTART' -Wait -PassThru
        Write-Host "uninstaller exit: $($u.ExitCode)"
        # The uninstaller copies itself to a temporary name and keeps going after the first exit.
        for ($i = 0; $i -lt 120; $i++) {
            if (-not (Get-Process -Name 'unins000' -ErrorAction SilentlyContinue)) { break }
            Start-Sleep -Milliseconds 500
        }
        # The uninstaller leaves what it did not install (a development copy of the certificate, an
        # edited lktray.ini): clear the directory so the install below lands in an empty folder.
        $leaf = (Get-Item $loc -ErrorAction SilentlyContinue)
        $safe = $loc -and $leaf -and ($leaf.Parent -ne $null) -and (@(Get-ChildItem $loc -Recurse -Force -ErrorAction SilentlyContinue).Count -gt 0)
        if ($safe) {
            Write-Host "removing leftovers under $loc"
            Remove-Item $loc -Recurse -Force -ErrorAction SilentlyContinue
        }
    } else {
        Write-Host "no registered LinkLock uninstall entry"
    }
    if ($OnlyUninstall) { exit 0 }
}

# The uninstaller deletes C:\ProgramData\LinkLock ([UninstallDelete]); Inno aborts with exit code 1
# and installs nothing if its /LOG directory is missing, so make sure it exists again here.
New-Item -ItemType Directory -Force -Path $Data | Out-Null
$wizardLog = Join-Path $Data 'setup-wizard.log'
$Status    = Join-Path $Data 'setup-status.txt'
Remove-Item $Status, $wizardLog -Force -ErrorAction SilentlyContinue

$setupArgs = @(
    '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART',
    '/TASKS=autostart',
    "/LOG=$wizardLog"
)
if ($KeepAgentDown) { $setupArgs += '/TASKS=!autostart' }
if ($InstallDir) { $setupArgs += ('/DIR="' + $InstallDir + '"') }
$p = Start-Process -FilePath $setup.FullName -ArgumentList $setupArgs -Wait -PassThru
Write-Host "setup exit code: $($p.ExitCode)"

Write-Host "--- setup-status.txt"
if (Test-Path $Status) { Get-Content $Status | ForEach-Object { Write-Host "  $_" } } else { Write-Host '  (missing)' }

Write-Host "--- setup.log (helper, last 40 lines)"
$helper = Join-Path $Data 'setup.log'
if (Test-Path $helper) { Get-Content $helper -Tail 40 | ForEach-Object { Write-Host "  $_" } } else { Write-Host '  (missing)' }

Write-Host "--- installed files"
foreach ($dir in @("$env:ProgramFiles\LinkLock", "${env:ProgramFiles(x86)}\LinkLock", 'C:\Program')) {
    if (Test-Path $dir) {
        Get-ChildItem $dir -Recurse -File -ErrorAction SilentlyContinue |
            ForEach-Object { Write-Host ("  {0}  {1}" -f $_.FullName, $_.Length) }
    }
}

Write-Host "--- Start Menu"
foreach ($d in @("$env:ProgramData\Microsoft\Windows\Start Menu\Programs\LinkLock",
                 "$env:APPDATA\Microsoft\Windows\Start Menu\Programs\LinkLock")) {
    if (Test-Path $d) { Get-ChildItem $d | ForEach-Object { Write-Host "  $($_.FullName)" } }
}

Write-Host "--- autostart"
$run = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run' -ErrorAction SilentlyContinue
if ($run -and $run.LinkLock) { Write-Host "  HKLM Run LinkLock = $($run.LinkLock)" } else { Write-Host '  no HKLM Run entry' }

Write-Host "--- uninstall entry"
$entry = Find-LinkLockUninstall
if ($entry) {
    Write-Host "  $($entry.DisplayName) | version $($entry.DisplayVersion) | location $($entry.InstallLocation)"
    Write-Host "  uninstall: $($entry.UninstallString)"
} else { Write-Host '  no entry' }

Write-Host "--- driver store"
& pnputil.exe /enum-drivers 2>&1 | Select-String -Pattern 'lkidd|LinkLock' -Context 1,4 | ForEach-Object { $_.ToString() }

Write-Host "--- device"
& (Join-Path $Root 'out\lkctl.exe') query 2>&1 | Select-Object -First 12 | ForEach-Object { Write-Host "  $_" }
