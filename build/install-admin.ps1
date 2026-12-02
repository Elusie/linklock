# install-admin.ps1 -- one time setup of the LinkLock virtual display driver.
#
# Run elevated (right-click build\install-admin.cmd -> "Run as administrator").
# What it does, in order:
#   1. stages the package in C:\Program Files\LinkLock\pkg
#   2. creates a self-signed code signing certificate (once) and trusts it on this machine
#   3. builds and signs the driver catalog (inf2cat + signtool)
#   4. publishes the driver with pnputil
#   5. creates the software device node (LKIDD) that the driver attaches to
#   6. verifies: ping, driver log, and the OS display topology
# Everything is written to install-admin.log so the run can be reviewed afterwards.
param(
    [switch]$NoDevice,          # publish the driver but do not create the device
    [switch]$TestSigning        # also enable test signing (needs a reboot) - fallback only
)

$ErrorActionPreference = 'Stop'

$Root      = Split-Path -Parent $PSScriptRoot
$Out       = Join-Path $Root 'out'
$Pkg       = 'C:\Program Files\LinkLock\pkg'
$Pfx       = Join-Path (Split-Path -Parent $Pkg) 'linklock-test.pfx'
$CertName  = 'LinkLock Test Certificate'
$KitBin    = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
$Log       = Join-Path $PSScriptRoot 'install-admin.log'
$script:Failed = $false

function Ensure-RegKey([string]$path)
{
    # New-Item -Force on an existing key RE-CREATES it, deleting every value stored in it.
    # That silently destroyed PfxPassword (and would destroy the driver's Desired monitor
    # set) on every reinstall run. Only create the key when it is missing.
    if (-not (Test-Path $path)) { New-Item -Path $path -Force | Out-Null }
}

function Say([string]$m)
{
    $line = (Get-Date).ToString('HH:mm:ss') + '  ' + $m
    Write-Host $line
    Add-Content -Path $Log -Value $line
}

function Step([string]$name, [scriptblock]$body)
{
    Say "-- $name"
    try
    {
        & $body
    }
    catch
    {
        Say "   FAILED: $($_.Exception.Message)"
        $script:Failed = $true
    }
}

Set-Content -Path $Log -Value ("== install-admin " + (Get-Date) + " ==")

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$isAdmin = ([Security.Principal.WindowsPrincipal]$identity).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
Say "account: $($identity.Name)  elevated: $isAdmin"
if (-not $isAdmin)
{
    Say "this script must run elevated; use build\install-admin.cmd (right click, Run as administrator)"
    exit 1
}

New-Item -ItemType Directory -Force -Path $Pkg | Out-Null

Step "stage driver package" {
    foreach ($f in 'lkidd.dll','lkidd.inf','lkctl.exe')
    {
        $src = Join-Path $Out $f
        if (-not (Test-Path $src)) { throw "missing $src - run build\build.ps1 first" }
        Copy-Item $src -Destination $Pkg -Force
    }
    Say "   $Pkg : $((Get-ChildItem $Pkg | ForEach-Object { $_.Name }) -join ', ')"
}

Step "code signing certificate" {
    $cert = Get-ChildItem Cert:\LocalMachine\My |
            Where-Object { $_.FriendlyName -eq $CertName } | Select-Object -First 1
    if ($null -eq $cert)
    {
        $cert = New-SelfSignedCertificate -Type CodeSigningCert `
                -Subject "CN=$CertName" -FriendlyName $CertName `
                -CertStoreLocation Cert:\LocalMachine\My -NotAfter (Get-Date).AddYears(5)
        Say "   created $CertName thumbprint=$($cert.Thumbprint)"
    }
    else
    {
        Say "   reusing $CertName thumbprint=$($cert.Thumbprint)"
    }

    $cerPath = Join-Path $Pkg 'linklock-test.cer'
    Export-Certificate -Cert $cert -FilePath $cerPath -Type CERT | Out-Null

    foreach ($store in 'Root','TrustedPublisher')
    {
        $existing = Get-ChildItem "Cert:\LocalMachine\$store" |
                    Where-Object { $_.Thumbprint -eq $cert.Thumbprint }
        if ($null -eq $existing)
        {
            Import-Certificate -FilePath $cerPath -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
            Say "   installed the certificate in LocalMachine\$store"
        }
    }
    Ensure-RegKey 'HKLM:\SOFTWARE\LinkLock'
    Set-ItemProperty -Path 'HKLM:\SOFTWARE\LinkLock' -Name CertThumb -Value $cert.Thumbprint

    # signtool refuses this certificate when it is looked up in a certificate store - every form
    # of /sha1, /n and /i fails with "No certificates were found that met all the given criteria",
    # because the private key is a CNG key and signtool's store lookup is the legacy one
    # (proved in build\signtool-probe.ps1). Signing from a PFX file works, so keep one next to the
    # driver, with its random password in the registry: a local test certificate, nothing else.
    $pw = (Get-ItemProperty 'HKLM:\SOFTWARE\LinkLock' -ErrorAction SilentlyContinue).PfxPassword
    if ((Test-Path $Pfx) -and $pw)
    {
        Say "   signing PFX already there: $Pfx"
    }
    else
    {
        # regenerate both together: a PFX without a password (or the other way round) is useless,
        # and this also recovers from an install run that was interrupted half way
        $chars = (48..57) + (65..90) + (97..122)
        $pw = -join (1..24 | ForEach-Object { [char]($chars | Get-Random) })
        $sec = ConvertTo-SecureString -String $pw -Force -AsPlainText
        Remove-Item $Pfx -Force -ErrorAction SilentlyContinue
        Export-PfxCertificate -Cert $cert -FilePath $Pfx -Password $sec | Out-Null
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\LinkLock' -Name PfxPassword -Value $pw
        Say "   exported signing PFX: $Pfx"
    }
}

Step "registry permission for the driver" {
    # The driver persists the desired monitor set itself (IOCTL_LK_SET -> RegSetKeyValueW),
    # so it survives a reboot and re-creates the same slots before anyone logs on. A UMDF 2
    # host runs as LocalService, which has no write right under HKLM: without this grant the
    # SET works, the monitors appear, and the registry write fails with ERROR_ACCESS_DENIED
    # (driver.log: "lkidd: RegCreateKeyExW failed (5)") -- so the set is silently lost on the
    # next start. Grant by SID: the account display names on this Swedish Windows are localised.
    Ensure-RegKey 'HKLM:\SOFTWARE\LinkLock'
    $acl = Get-Acl 'HKLM:\SOFTWARE\LinkLock'
    foreach ($sid in 'S-1-5-19', 'S-1-5-18')
    {
        # RegistryRights has no "ReadWriteKey"; this is the set the driver actually needs.
        $rule = New-Object Security.AccessControl.RegistryAccessRule(
            (New-Object Security.Principal.SecurityIdentifier($sid)),
            'ReadKey,WriteKey,CreateSubKey,QueryValues,EnumerateSubKeys',
            'None', 'None', 'Allow')
        $acl.SetAccessRule($rule)
        Say "   write access granted to $sid"
    }
    Set-Acl -Path 'HKLM:\SOFTWARE\LinkLock' -AclObject $acl
}

Step "sign driver binary" {
    # The catalogue only covers the .inf/.cat chain; the adapter binary itself has to carry
    # a signature too, or PnP refuses to load it outside test signing.
    $signtool = Get-ChildItem $KitBin -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
                Where-Object { $_.DirectoryName -like '*x64' } |
                Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $signtool) { throw 'signtool.exe not found' }
    if (-not (Test-Path $Pfx)) { throw "missing signing PFX: $Pfx (the certificate step must run first)" }
    $pw = (Get-ItemProperty 'HKLM:\SOFTWARE\LinkLock').PfxPassword
    if (-not $pw) { throw 'PfxPassword missing from HKLM\SOFTWARE\LinkLock' }
    # no timestamp: a timestamp authority is not needed for a local test certificate, and being
    # offline must not break the install
    $dll = Join-Path $Pkg 'lkidd.dll'
    $output = & $signtool.FullName sign /fd SHA256 /f $Pfx /p $pw `
                 /d "LinkLock virtual display adapter" $dll 2>&1
    $output | ForEach-Object { Say "   $_" }
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on lkidd.dll (exit $LASTEXITCODE)" }
    $check = & $signtool.FullName verify /pa /v $dll 2>&1
    $check | Select-Object -First 8 | ForEach-Object { Say "   verify: $_" }
}

Step "catalog (inf2cat)" {
    $inf2cat = Get-ChildItem $KitBin -Recurse -Filter inf2cat.exe -ErrorAction SilentlyContinue |
               Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $inf2cat) { throw 'inf2cat.exe not found in the Windows Kits bin directory' }
    Remove-Item (Join-Path $Pkg '*.cat') -Force -ErrorAction SilentlyContinue
    $output = & $inf2cat.FullName "/driver:$Pkg" "/os:10_x64" 2>&1
    $output | ForEach-Object { Say "   $_" }
    if (-not (Test-Path (Join-Path $Pkg 'lkidd.cat'))) { throw 'inf2cat produced no lkidd.cat' }
}

Step "sign catalog (signtool)" {
    $signtool = Get-ChildItem $KitBin -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
                Where-Object { $_.DirectoryName -like '*x64' } |
                Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $signtool) { throw 'signtool.exe not found' }
    if (-not (Test-Path $Pfx)) { throw "missing signing PFX: $Pfx (the certificate step must run first)" }
    $pw = (Get-ItemProperty 'HKLM:\SOFTWARE\LinkLock').PfxPassword
    if (-not $pw) { throw 'PfxPassword missing from HKLM\SOFTWARE\LinkLock' }
    $output = & $signtool.FullName sign /fd SHA256 /f $Pfx /p $pw `
                (Join-Path $Pkg 'lkidd.cat') 2>&1
    $output | ForEach-Object { Say "   $_" }
    if (-not (Test-Path (Join-Path $Pkg 'lkidd.cat'))) { throw 'signing removed the catalog?' }
    $check = & $signtool.FullName verify /pa /v (Join-Path $Pkg 'lkidd.cat') 2>&1
    $check | Select-Object -First 6 | ForEach-Object { Say "   verify: $_" }
}

Step "remove a previously published lkidd package" {
    # the driver store keeps the hardware ids of the package that was added first, so an older
    # lkidd.inf with wrong ids would win forever; delete it before publishing the new one
    $text = & pnputil.exe /enum-drivers 2>&1 | Out-String
    $published = $null
    $victims   = @()
    foreach ($line in ($text -split "`r?`n"))
    {
        if ($line -match 'Published Name:\s*(oem\d+\.inf)') { $published = $matches[1] }
        elseif ($published -and $line -match 'Original Name:\s*(\S+)')
        {
            if ($matches[1] -eq 'lkidd.inf') { $victims += $published }
            $published = $null
        }
    }
    if (-not $victims) { Say '   none'; return }
    foreach ($v in $victims)
    {
        Say "   deleting $v"
        & pnputil.exe /delete-driver $v /uninstall /force 2>&1 | ForEach-Object { Say "   $_" }
    }
}

Step "driver log directory" {
    # The driver appends its own trace to C:\ProgramData\LinkLock\driver.log. A UMDF host
    # runs as LocalService by default, and the file has to be writable even when the driver
    # never reaches the point where its control device exists. SIDs, not account names:
    # this Windows is Swedish and the display names would be localised.
    $dir = 'C:\ProgramData\LinkLock'
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $aclOut = & icacls.exe $dir /grant "*S-1-5-18:(OI)(CI)F" "*S-1-5-19:(OI)(CI)M" `
                              "*S-1-5-20:(OI)(CI)M" "*S-1-5-6:(OI)(CI)M" 2>&1
    $aclOut | ForEach-Object { Say "   $_" }
    Remove-Item (Join-Path $dir 'driver.log') -Force -ErrorAction SilentlyContinue
}

Step "publish driver (pnputil)" {
    $output = & pnputil.exe /add-driver (Join-Path $Pkg 'lkidd.inf') /install 2>&1
    $output | ForEach-Object { Say "   $_" }
}

if (-not $NoDevice)
{
    Step "create device node" {
        $existing = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                    Where-Object { $_.InstanceId -like '*LKIDD*' }
        foreach ($d in $existing)
        {
            Say "   removing old device $($d.InstanceId)"
            & pnputil.exe /remove-device $d.InstanceId | Out-Null
        }
        $output = & (Join-Path $Pkg 'lkctl.exe') device add --persist --seconds 2 2>&1
        $output | ForEach-Object { Say "   $_" }
    }

    Step "verify" {
        # lkctl writes its findings to stderr; with Stop that arrives as an error record and would
        # look like a failure of this step
        $prevEAP = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        # The UMDF host needs a moment to load the driver and either come up or crash;
        # reading the state immediately after creation only ever shows a half-started device.
        Start-Sleep -Seconds 4
        foreach ($d in (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                        Where-Object { $_.InstanceId -like '*LKIDD*' }))
        {
            Say "   device: $($d.InstanceId)  status=$($d.Status)  class=$($d.Class)"
            $problem = (Get-PnpDeviceProperty -InstanceId $d.InstanceId `
                        -KeyName 'DEPPROBLEM' -ErrorAction SilentlyContinue).Data
            if ($problem) { Say "   problem code: $problem" }
        }
        # the names must not collide with $Log: PowerShell variables are case insensitive, and an
        # earlier $log here overwrote the log file path and broke Say
        $pingOut = & (Join-Path $Pkg 'lkctl.exe') ping 2>&1
        $pingOut | ForEach-Object { Say "   ping: $_" }
        $logOut = & (Join-Path $Pkg 'lkctl.exe') log 2>&1
        $logOut | ForEach-Object { Say "   driver log: $_" }
        # The control device may never come up (driver crashing during start), so also show
        # what the driver managed to write to its own file before it died.
        if (Test-Path 'C:\ProgramData\LinkLock\driver.log')
        {
            Get-Content 'C:\ProgramData\LinkLock\driver.log' -Tail 25 |
                ForEach-Object { Say "   file log: $_" }
        }
        else
        {
            Say "   file log: C:\ProgramData\LinkLock\driver.log was not written at all"
        }
        $tgtOut = & (Join-Path $Pkg 'lkctl.exe') targets 2>&1
        $tgtOut | ForEach-Object { Say "   topology: $_" }
        # The UMDF framework writes the real reason for a refused/failed load to the System log
        # (10117 version refusal, 10121 runtime failure, 10111/10112 restart attempts). Reading it
        # in the same elevated run saves a second round trip: without it all we see is a red X
        # on the device node.
        try
        {
            Get-WinEvent -FilterHashtable @{LogName='System';
                ProviderName='Microsoft-Windows-DriverFrameworks-UserMode';
                StartTime=(Get-Date).AddMinutes(-5)} -ErrorAction Stop |
                Select-Object -First 12 | Sort-Object TimeCreated |
                ForEach-Object { Say "   event $($_.Id) $($_.TimeCreated.ToString('HH:mm:ss')): $($_.LevelDisplayName) $($_.Message)" }
        }
        catch
        {
            Say "   event log: no DriverFrameworks-UserMode events in the last 5 minutes"
        }
        $ErrorActionPreference = $prevEAP
    }
}

if ($TestSigning)
{
    Step "enable test signing (needs a reboot)" {
        $output = & bcdedit.exe /set testsigning on 2>&1
        $output | ForEach-Object { Say "   $_" }
        Say "   reboot required before the driver can load"
    }
}

Say "done. failures: $script:Failed"
if ($script:Failed) { exit 1 }
