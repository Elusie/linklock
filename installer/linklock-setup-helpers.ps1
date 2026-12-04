# linklock-setup-helpers.ps1 -- the elevated part of Setup and Uninstall.
#
# Started by Inno Setup (setup.exe is already elevated, so this runs elevated too) and by the
# uninstaller. It does what install-admin.ps1 does for a development machine, with the same
# proven order and the same reasons:
#
#   install    trust the shipped test certificate, give the driver its registry and log
#              directory permissions, publish the driver package, create the device node
#   uninstall  remove the device node and the published package again, remove the
#              certificate from the machine's trust stores, remove LinkLock's registry key
#
# -NoDevice is for testing an install without touching the display topology; the installer
# itself does not use it.
#
# Everything is appended to C:\ProgramData\LinkLock\setup.log and the last line of
# setup-status.txt in the same directory tells Setup/Uninstall whether it went well.

param(
    [ValidateSet('install','uninstall')] [string]$Mode = 'install',
    [string]$AppDir = '',
    [switch]$NoDevice
)

$ErrorActionPreference = 'Continue'

$CertName  = 'LinkLock Test Certificate'
$Pkg       = Join-Path $AppDir 'pkg'
$DataDir   = Join-Path $env:ProgramData 'LinkLock'
$Log       = Join-Path $DataDir 'setup.log'
$Status    = Join-Path $DataDir 'setup-status.txt'
$script:Failed = $false

function Ensure-RegKey([string]$path)
{
    # New-Item -Force on an existing key RE-CREATES it and deletes every value in it, which
    # would destroy the driver's persisted monitor set on a repair/reinstall. Only create when
    # the key is missing.
    if (-not (Test-Path $path)) { New-Item -Path $path -Force | Out-Null }
}

function Say([string]$m)
{
    $line = (Get-Date).ToString('HH:mm:ss') + '  ' + $m
    Write-Host $line
    try { Add-Content -Path $Log -Value $line } catch { }
}

function Step([string]$name, [scriptblock]$body)
{
    Say "-- $name"
    try { & $body }
    catch { Say "   FAILED: $($_.Exception.Message)"; $script:Failed = $true }
}

function Published-LkiddPackages
{
    # The driver store remembers the hardware ids of the package that was added first, so an
    # older lkidd.inf would win forever. Find every published package whose original name is
    # lkidd.inf.
    $text = & pnputil.exe /enum-drivers 2>&1 | Out-String
    $published = $null
    $found = @()
    foreach ($line in ($text -split "`r?`n"))
    {
        if ($line -match 'Published Name:\s*(oem\d+\.inf)') { $published = $matches[1] }
        elseif ($published -and $line -match 'Original Name:\s*(\S+)')
        {
            if ($matches[1] -eq 'lkidd.inf') { $found += $published }
            $published = $null
        }
    }
    return $found
}

function Lkidd-Devices
{
    Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -like '*LKIDD*' }
}

# WUDFHost keeps lkidd.dll loaded for a while after the last device node is gone. Deleting the driver
# package while such a host is still alive is what produces the user-mode driver crash event
# (10111/10120): both halves of this script therefore take the device down and wait here first.
function Wait-HostGone
{
    # There is no clean way to ask which WUDFHost still holds lkidd.dll: enumerating the modules of
    # that process comes back empty even elevated, so the scan that looks correct here quietly never
    # waits (measured 2026-12-03). A fixed pause is what actually helps, and it is short because the
    # host normally exits on its own within a few seconds of the last device going away.
    Say '   giving the driver host 10 s to shut down'
    Start-Sleep -Seconds 10
}

# LINKLOCK_NODEVICE=1 lets a test install skip the device creation, so an installer can be
# verified on a working desktop without moving anyone's windows. The wizard itself never sets it.
if ($env:LINKLOCK_NODEVICE -eq '1') { $NoDevice = $true }

New-Item -ItemType Directory -Force -Path $DataDir | Out-Null
if (-not (Test-Path $Log)) { Set-Content -Path $Log -Value ("== setup helpers " + (Get-Date) + " ==") }
Say ""
Say "== $Mode (app=$AppDir noDevice=$NoDevice) =="

# ---------------------------------------------------------------- install
if ($Mode -eq 'install')
{
    Step 'trust the shipped certificate' {
        $cer = Join-Path $Pkg 'linklock-test.cer'
        if (-not (Test-Path $cer)) { throw "missing $cer" }
        $x = New-Object Security.Cryptography.X509Certificates.X509Certificate2($cer)
        Say "   $($x.Subject) thumbprint=$($x.Thumbprint) notafter=$($x.NotAfter.ToString('yyyy-MM-dd'))"
        foreach ($store in 'Root','TrustedPublisher')
        {
            $existing = Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
                        Where-Object { $_.Thumbprint -eq $x.Thumbprint }
            if ($null -eq $existing)
            {
                $target = New-Object Security.Cryptography.X509Certificates.X509Store(
                    $store, [Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
                $target.Open([Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
                $target.Add($x)
                $target.Close()
                Say "   added to LocalMachine\$store"
            }
            else { Say "   already in LocalMachine\$store" }
        }
        Ensure-RegKey 'HKLM:\SOFTWARE\LinkLock'
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\LinkLock' -Name CertThumb -Value $x.Thumbprint
    }

    Step 'registry permission for the driver' {
        # The driver persists the desired monitor set itself (IOCTL_LK_SET -> RegSetKeyValueW).
        # A UMDF 2 host runs as LocalService, which has no write right under HKLM; without this
        # grant the monitors appear but the set is silently lost at the next start
        # (driver.log: "lkidd: RegCreateKeyExW failed (5)"). Granted by SID because the account
        # display names are localised on a Swedish Windows.
        Ensure-RegKey 'HKLM:\SOFTWARE\LinkLock'
        $acl = Get-Acl 'HKLM:\SOFTWARE\LinkLock'
        foreach ($sid in 'S-1-5-19','S-1-5-18')
        {
            $rule = New-Object Security.AccessControl.RegistryAccessRule(
                (New-Object Security.Principal.SecurityIdentifier($sid)),
                'ReadKey,WriteKey,CreateSubKey,QueryValues,EnumerateSubKeys',
                'None','None','Allow')
            $acl.SetAccessRule($rule)
            Say "   write access granted to $sid"
        }
        Set-Acl -Path 'HKLM:\SOFTWARE\LinkLock' -AclObject $acl
    }

    Step 'driver log directory' {
        New-Item -ItemType Directory -Force -Path $DataDir | Out-Null
        $out = & icacls.exe $DataDir /grant "*S-1-5-18:(OI)(CI)F" "*S-1-5-19:(OI)(CI)M" `
                                "*S-1-5-20:(OI)(CI)M" "*S-1-5-6:(OI)(CI)M" 2>&1
        $out | ForEach-Object { Say "   $_" }
    }

    Step 'keep the adapter loaded without anyone logging in' {
        # The adapter is a software device: only a process can create its node, and creating one needs
        # administrative rights. That left the product dead on its feet twice on 2026-12-03 - once when
        # a user-mode driver crash reached its restart limit (event 10112) and the node simply was not
        # there any more, and once after a reboot, because nothing recreated it. Every button then did
        # nothing at all, and the user had no way to know that the only thing missing was an adapter.
        #
        # So the machine owns the adapter, not the window: a SYSTEM task runs `lkctl device ensure` every
        # minute. It is idempotent (it opens the control interface first and does nothing when the
        # adapter answers), it costs one short-lived process, and it runs whether or not anyone is
        # logged on - so the driver is up at boot and comes back by itself after a crashed host.
        $lkctl = Join-Path $AppDir 'lkctl.exe'
        $tn = 'LinkLock-Ensure-Adapter'
        # The short path, deliberately: {app} is 'C:\Program Files\LinkLock', and schtasks takes /tr as
        # one string it splits itself - measured 2026-12-03 20:50:36, the quoted form came through as
        # `ERROR: Invalid argument/option - 'Files\LinkLock\lkctl.exe device ensure'`, so no task was
        # created and the fix looked applied while nothing had changed. A path with no spaces needs no
        # quoting at all, and the check below makes a failed create a visible failure.
        $short = $lkctl
        try {
            $fso = New-Object -ComObject Scripting.FileSystemObject
            $short = $fso.GetFile($lkctl).ShortPath
        } catch { Say '   (no short path available; using the long path)' }
        Say "   task runs: $short device ensure"
        & schtasks.exe /create /f /tn $tn /tr "$short device ensure" /sc minute /mo 1 `
                       /ru SYSTEM /rl HIGHEST 2>&1 | ForEach-Object { Say "   $_" }
        $check = & schtasks.exe /query /tn $tn 2>&1
        if ($LASTEXITCODE -ne 0) {
            $script:Failed = $true
            $check | ForEach-Object { Say "   TASK NOT CREATED: $_" }
        } else {
            Say '   task created (SYSTEM, every minute)'
            & schtasks.exe /run /tn $tn 2>&1 | ForEach-Object { Say "   $_" }
        }
    }

    Step 'placement store permission' {
        # WHERE an arriving display lands is not ours to decide: at arrival Windows restores each
        # monitor's saved desktop place from HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\
        # Configuration. That store is the whole difference between a LinkLock display parking out in
        # empty space and arriving on the panel so the OS clones it there by itself - `lkctl display
        # seed` writes the panel's rectangle into it, and it is what a window click needs. The key
        # denies even READS to an ordinary account, so the grant has to happen here, once.
        #
        # Scope: read and SetValue on that one key and its subkeys, for the account running this wizard
        # (the account the tray agent runs in) - not for every user, not the whole GraphicsDrivers tree.
        # The DACL that was there before is saved next to the log and put back on uninstall.
        $cfg = 'HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration'
        if (-not (Test-Path $cfg)) { Say "   $cfg is not here; nothing to grant"; return }
        $aclFile = Join-Path $DataDir 'placement-store-acl.txt'
        if (-not (Test-Path $aclFile)) {
            Set-Content -Path $aclFile -Value (Get-Acl $cfg).Sddl -Encoding ascii
            Say "   previous DACL saved to $aclFile"
        }
        $me = [Security.Principal.WindowsIdentity]::GetCurrent()
        $acl = Get-Acl $cfg
        $rule = New-Object Security.AccessControl.RegistryAccessRule(
            $me.User, 'ReadKey,SetValue,CreateSubKey,QueryValues,EnumerateSubKeys',
            'ContainerInherit','None','Allow')
        $acl.SetAccessRule($rule)
        Set-Acl -Path $cfg -AclObject $acl
        Say "   read and SetValue granted to $($me.User.Value) on $cfg"
    }

    # The device has to be down before its package is deleted. pnputil /delete-driver /uninstall /force
    # on a running adapter takes WUDFHost down with it: heap corruption (c0000374), one WER AppCrash and
    # a pair of System events 10111/10120 per occurrence, measured on this machine 2026-12-03 while the
    # adapter still had two live monitors. A plain /remove-device of the same adapter is clean, which is
    # why the uninstall half already removes the device first - the install half has to match it.
    Step 'stop the agent and take the device down' {
        Get-Process -Name 'lktray' -ErrorAction SilentlyContinue | ForEach-Object {
            Say "   stopping lktray (pid $($_.Id))"
            Stop-Process -Id $_.Id -Force
        }
        Start-Sleep -Seconds 2
        foreach ($d in Lkidd-Devices)
        {
            Say "   removing device $($d.InstanceId)"
            & pnputil.exe /remove-device $d.InstanceId 2>&1 | ForEach-Object { Say "   $_" }
        }
        Wait-HostGone
        Start-Sleep -Seconds 2
    }

    Step 'remove an older published lkidd package' {
        $victims = Published-LkiddPackages
        if (-not $victims) { Say '   none'; return }
        foreach ($v in $victims)
        {
            Say "   deleting $v"
            & pnputil.exe /delete-driver $v /uninstall /force 2>&1 | ForEach-Object { Say "   $_" }
        }
    }

    Step 'publish the driver' {
        $inf = Join-Path $Pkg 'lkidd.inf'
        if (-not (Test-Path $inf)) { throw "missing $inf" }
        & pnputil.exe /add-driver $inf /install 2>&1 | ForEach-Object { Say "   $_" }
        if ((Published-LkiddPackages).Count -eq 0) { throw 'the package is not in the driver store afterwards' }
    }

    if (-not $NoDevice)
    {
        Step 'create the device node' {
            foreach ($d in Lkidd-Devices)
            {
                Say "   removing old device $($d.InstanceId)"
                & pnputil.exe /remove-device $d.InstanceId 2>&1 | ForEach-Object { Say "   $_" }
            }
            & (Join-Path $AppDir 'lkctl.exe') device add --persist --seconds 2 2>&1 | ForEach-Object { Say "   $_" }
            # 0.2.1: a node created right after the old one was removed can sit unconfigured until PnP
            # re-enumerates (measured 2026-12-03 23:53: the adapter only answered after this scan).
            & pnputil.exe /scan-devices 2>&1 | ForEach-Object { Say "   $_" }
        }

        Step 'verify the device' {
            # the UMDF host needs a moment to load the driver or fail
            Start-Sleep -Seconds 4
            foreach ($d in Lkidd-Devices)
            {
                Say "   device: $($d.InstanceId)  status=$($d.Status)  class=$($d.Class)"
                $problem = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEPPROBLEM' `
                            -ErrorAction SilentlyContinue).Data
                if ($problem) { Say "   problem code: $problem" }
            }
            $prevEAP = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'   # lkctl writes its findings to stderr
            & (Join-Path $AppDir 'lkctl.exe') ping 2>&1 | ForEach-Object { Say "   ping: $_" }
            $ErrorActionPreference = $prevEAP
            if (Test-Path (Join-Path $DataDir 'driver.log'))
            {
                Get-Content (Join-Path $DataDir 'driver.log') -Tail 12 | ForEach-Object { Say "   file log: $_" }
            }
            try
            {
                Get-WinEvent -FilterHashtable @{LogName='System';
                    ProviderName='Microsoft-Windows-DriverFrameworks-UserMode';
                    StartTime=(Get-Date).AddMinutes(-5)} -ErrorAction Stop |
                    Select-Object -First 8 | Sort-Object TimeCreated |
                    ForEach-Object { Say "   event $($_.Id) $($_.TimeCreated.ToString('HH:mm:ss')): $($_.LevelDisplayName) $($_.Message)" }
            }
            catch { Say '   event log: no DriverFrameworks-UserMode events in the last 5 minutes' }
        }
    }
}

# ---------------------------------------------------------------- uninstall
if ($Mode -eq 'uninstall')
{
    Step 'stop the tray program' {
        Get-Process -Name 'lktray' -ErrorAction SilentlyContinue | ForEach-Object {
            Say "   stopping pid $($_.Id)"; $_.Kill() }
        Start-Sleep -Milliseconds 500
    }

    Step 'put the placement store DACL back' {
        # Undo the grant the install half made. What the store RECORDED is left alone: those saved
        # desktop places are Windows' data about the monitors, and clearing them would move the real
        # panels' layouts on the next logon.
        $cfg = 'HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration'
        $aclFile = Join-Path $DataDir 'placement-store-acl.txt'
        if (-not (Test-Path $cfg)) { Say '   placement store is not here; nothing to restore'; return }
        if (-not (Test-Path $aclFile)) { Say '   no saved DACL; leaving the placement store as it is'; return }
        try {
            $sec = New-Object Security.AccessControl.RegistrySecurity
            $sec.SetSecurityDescriptorSddlForm((Get-Content $aclFile -First 1))
            Set-Acl -Path $cfg -AclObject $sec
            Say '   placement store DACL restored to what the install found'
        } catch { Say "   could not restore the DACL: $_" }
    }

    Step 'stop the task that keeps the adapter' {
        # Has to come BEFORE the device node is removed: while this task lives it recreates the adapter
        # within a minute, so an uninstall that removes the node would be fighting its own watchdog.
        & schtasks.exe /delete /f /tn 'LinkLock-Ensure-Adapter' 2>&1 | ForEach-Object { Say "   $_" }
    }

    Step 'release every LinkLock display' {
        # The wanted set has to be empty BEFORE the device node goes. Windows keeps the monitor
        # topology of an adapter it has seen, and an adapter that is removed while it still holds
        # monitors is how a later install starts with displays nobody asked for. `clear` empties the
        # driver's wanted set; an empty wanted set has nothing left to put back.
        $ctl = Join-Path $AppDir 'lkctl.exe'
        if (Test-Path $ctl) { & $ctl clear 2>&1 | ForEach-Object { Say "   $_" } }
        else { Say '   lkctl.exe is not here; the adapter keeps what it holds' }
    }

    Step 'forget the stored choices' {
        # Uninstall then install has to start at 0. The per-user settings file carries which displays
        # were LinkLock on, and an install that finds it comes up guarding them again.
        $dir = Join-Path $env:LOCALAPPDATA 'LinkLock'
        if (Test-Path $dir) {
            Remove-Item -Path $dir -Recurse -Force -ErrorAction Continue
            Say "   removed $dir"
        } else { Say "   no settings in $dir" }
        if (Test-Path 'HKCU:\Software\LinkLock') {
            Remove-Item -Path 'HKCU:\Software\LinkLock' -Recurse -Force -ErrorAction Continue
            Say '   removed HKCU\Software\LinkLock'
        }
    }

    Step 'remove the device node' {
        # 0.2.1: the node is parent-present (device add --persist), so pnputil alone only removes it
        # until the next enumeration (measured 2026-12-04: back, driverless, problem 28). Reset its
        # lifetime first; pnputil then catches whatever is left.
        $lk = Join-Path $AppDir 'lkctl.exe'
        if (Test-Path $lk) { & $lk device remove 2>&1 | ForEach-Object { Say "   $_" } }
        Start-Sleep -Seconds 2
        foreach ($d in Lkidd-Devices)
        {
            Say "   removing $($d.InstanceId)"
            & pnputil.exe /remove-device $d.InstanceId 2>&1 | ForEach-Object { Say "   $_" }
        }
        Wait-HostGone
    }

    Step 'remove the published driver package' {
        foreach ($v in (Published-LkiddPackages))
        {
            Say "   deleting $v"
            & pnputil.exe /delete-driver $v /uninstall /force 2>&1 | ForEach-Object { Say "   $_" }
        }
    }

    Step 'remove the certificate from the machine' {
        foreach ($store in 'Root','TrustedPublisher')
        {
            $stale = Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
                     Where-Object { $_.Subject -eq "CN=$CertName" }
            if (-not $stale) { Say "   nothing in LocalMachine\$store"; continue }
            $target = New-Object Security.Cryptography.X509Certificates.X509Store(
                $store, [Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
            $target.Open([Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
            foreach ($c in $stale) { $target.Remove($c); Say "   removed $($c.Thumbprint) from LocalMachine\$store" }
            $target.Close()
        }
    }

    Step 'remove the registry key and the log directory' {
        if (Test-Path 'HKLM:\SOFTWARE\LinkLock')
        {
            # 0.2.1: PowerShell's Remove-Item is refused here ("Requested registry access is not allowed",
            # reported against HKLM\SOFTWARE itself, measured 2026-12-04); reg.exe deletes it.
            & reg.exe delete 'HKLM\SOFTWARE\LinkLock' /f 2>&1 | ForEach-Object { Say "   $_" }
            Say "   HKLM\SOFTWARE\LinkLock removed: $(-not (Test-Path 'HKLM:\SOFTWARE\LinkLock'))"
        }
    }
}

Set-Content -Path $Status -Value $(if ($script:Failed) { 'FAILED' } else { 'OK' }) -Encoding ascii
Say "done. failures: $script:Failed"
if ($script:Failed) { exit 1 } else { exit 0 }
