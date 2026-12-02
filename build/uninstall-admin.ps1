# uninstall-admin.ps1 -- removes everything the installer added (run elevated).
# Leaves the Windows display stack exactly as it was, and does not touch any other
# display driver on the machine (Parsec's adapter and the NVIDIA driver are left alone).
param([switch]$KeepFiles, [switch]$KeepCertificate)

$ErrorActionPreference = 'Continue'
$CertName = 'LinkLock Test Certificate'
$Pkg      = 'C:\Program Files\LinkLock'

function Say([string]$m) { Write-Host ((Get-Date).ToString('HH:mm:ss') + '  ' + $m) }

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if (-not ([Security.Principal.WindowsPrincipal]$identity).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator))
{
    Say "must run elevated (use an elevated prompt)"
    exit 1
}

Say "-- take the virtual monitors away"
$ctl = Join-Path $Pkg 'pkg\lkctl.exe'
if (Test-Path $ctl) { & $ctl clear 2>&1 | ForEach-Object { Say "   $_" } }

Say "-- remove the device node"
foreach ($d in (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                Where-Object { $_.InstanceId -like '*LKIDD*' }))
{
    Say "   $($d.InstanceId)"
    & pnputil.exe /remove-device $d.InstanceId 2>&1 | ForEach-Object { Say "     $_" }
}

Say "-- remove the driver package"
$published = & pnputil.exe /enum-drivers 2>&1 | Out-String
$names = [regex]::Matches($published, '(oem\d+\.inf)') | ForEach-Object { $_.Value }
$publishedBlock = $published -split "(?m)^\s*$"
foreach ($blk in $publishedBlock)
{
    if ($blk -match 'lkidd(_[^ ]*)?\.inf' -and $blk -match 'oem\d+\.inf')
    {
        $oem = $Matches[0]
        Say "   deleting $oem"
        & pnputil.exe /delete-driver $oem /uninstall /force 2>&1 | ForEach-Object { Say "     $_" }
    }
}

if (-not $KeepCertificate)
{
    Say "-- remove the self-signed certificate"
    $thumbs = @()
    foreach ($store in 'My','Root','TrustedPublisher')
    {
        Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
            Where-Object { $_.FriendlyName -eq $CertName -or $_.Subject -eq "CN=$CertName" } |
            ForEach-Object {
                $thumbs += $_.Thumbprint
                Say "   deleting $($_.Thumbprint) from $store"
                Remove-Item "Cert:\LocalMachine\$store\$($_.Thumbprint)" -Force -ErrorAction SilentlyContinue
            }
    }
}

Say "-- remove registry key"
Remove-Item 'HKLM:\SOFTWARE\LinkLock' -Recurse -Force -ErrorAction SilentlyContinue

if (-not $KeepFiles)
{
    Say "-- remove program files"
    Remove-Item $Pkg -Recurse -Force -ErrorAction SilentlyContinue
}

Say "-- leftovers to check by hand"
Say "   driver store: pnputil /enum-drivers"
Say "   test signing (only if it was enabled): bcdedit /set testsigning off, then reboot"
Say "done."
