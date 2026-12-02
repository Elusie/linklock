# sign.ps1 -- self-sign the LinkLock driver package so it can be installed on a machine in
# test-signing mode. Nothing here is trusted by Microsoft; it only works while
# "Test Mode" is enabled on this PC (see prepare-testmode.cmd).
param([string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'out'),
      [switch]$Timestamp)

$ErrorActionPreference = 'Stop'
# The same certificate install-admin.ps1 creates and trusts. Keeping the name identical is what
# stops this script from making a second self-signed cert on the machine: both scripts look the
# cert up by this name and reuse it.
$Subject    = 'CN=LinkLock Test Certificate'
$Friendly   = 'LinkLock Test Certificate'
$Signtool = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x86\signtool.exe'

$cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object { $_.Subject -eq $Subject -or $_.FriendlyName -eq $Friendly } | Select-Object -First 1
if (-not $cert) {
    Write-Host "creating code-signing certificate: $Subject"
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $Subject -FriendlyName $Friendly `
        -KeyExportPolicy NonExportable -KeyUsage DigitalSignature -KeyAlgorithm RSA -KeyLength 2048 `
        -CertStoreLocation 'Cert:\LocalMachine\My' -NotAfter (Get-Date).AddYears(5)
}
Write-Host "thumbprint: $($cert.Thumbprint)"

# PnP only accepts the package if the signing certificate chains to the machine's trusted
# root and its publisher is trusted, so the self-signed cert is published into both stores.
$cerPath = Join-Path $OutDir 'lkidd-test.cer'
Export-Certificate -Cert $cert -FilePath $cerPath | Out-Null
Import-Certificate -FilePath $cerPath -CertStoreLocation 'Cert:\LocalMachine\Root' | Out-Null
Import-Certificate -FilePath $cerPath -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' | Out-Null
Write-Host "certificate published into LocalMachine\Root and LocalMachine\TrustedPublisher"

# The catalog is what PnP verifies; the DLL is signed as well so that code-integrity
# policy checks on the loaded module also pass.
foreach ($f in @((Join-Path $OutDir 'lkidd.cat'), (Join-Path $OutDir 'lkidd.dll'))) {
    Write-Host "== signing $f"
    if ($Timestamp) {
        # signtool is only needed when a counter-signature is wanted; its network
        # timestamp request has been seen to hang on this machine.
        $ts = & $Signtool sign /s My /sha1 $cert.Thumbprint /fd SHA256 /td SHA256 `
            /tr http://timestamp.digicert.com $f
        Write-Host ($ts -join "`n")
        if ($LASTEXITCODE -ne 0) { throw "signtool failed for $f (exit $LASTEXITCODE)" }
    }
    else {
        $r = Set-AuthenticodeSignature -FilePath $f -Cert $cert -HashAlgorithm SHA256
        Write-Host ("   " + $r.Status + ": " + $r.StatusMessage)
        if ($r.Status -ne 'Valid') { throw "Set-AuthenticodeSignature failed for $f" }
    }
}

$v = & $Signtool verify /pa /v (Join-Path $OutDir 'lkidd.cat') 2>&1
Write-Host ($v -join "`n")
Write-Host "signed. thumbprint for the installer: $($cert.Thumbprint)"
