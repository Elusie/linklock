# make-package.ps1 -- builds the SIGNED driver package that the installer ships.
#
# build.ps1 produces out\lkidd.dll unsigned. Windows refuses to load an unsigned UMDF driver,
# so the same chain install-admin.ps1 uses for a local machine is produced here for everyone:
#
#   repo-key\linklock-test.pfx   self-signed code signing certificate + private key (git-ignored, never published)
#   dist\driver\lkidd.dll        signed adapter binary
#   dist\driver\lkidd.inf        the .inf from out\
#   dist\driver\lkidd.cat        catalogue, made by inf2cat over the .inf + signed files, signed
#   dist\driver\linklock-test.cer public half of the certificate; the installer trusts it
#
# The private key and its password stay on the machine that builds releases: the installer imports
# the public half into LocalMachine\Root, so anyone holding the key could sign code that every machine
# with LinkLock installed trusts. A fresh clone has no key, and the first run here creates one.
#
# Run:  powershell -NoProfile -ExecutionPolicy Bypass -File build\make-package.ps1
# Nothing here needs administrator rights (the certificate lives in the current user's store
# only while it is created, and is removed from it again straight after the export).

$ErrorActionPreference = 'Stop'

$Root     = Split-Path -Parent $PSScriptRoot
$Out      = Join-Path $Root 'out'
$Dist     = Join-Path $Root 'dist'
$PkgDir   = Join-Path $Dist 'driver'
$KeyDir   = Join-Path $Root 'repo-key'
$Pfx      = Join-Path $KeyDir 'linklock-test.pfx'
$Cer      = Join-Path $KeyDir 'linklock-test.cer'
$PwFile   = Join-Path $KeyDir 'linklock-test.password.txt'
$CertName = 'LinkLock Test Certificate'
$KitBin   = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
$Log      = Join-Path $PSScriptRoot 'make-package.log'

$script:Failed = $false

function Say([string]$m)
{
    $line = (Get-Date).ToString('HH:mm:ss') + '  ' + $m
    Write-Host $line
    Add-Content -Path $Log -Value $line
}

function Step([string]$name, [scriptblock]$body)
{
    Say "-- $name"
    try { & $body }
    catch { Say "   FAILED: $($_.Exception.Message)"; $script:Failed = $true }
}

function Find-KitTool([string]$name, [switch]$X64)
{
    $found = Get-ChildItem $KitBin -Recurse -Filter $name -ErrorAction SilentlyContinue
    if ($X64) { $found = $found | Where-Object { $_.DirectoryName -like '*x64' } }
    return ($found | Sort-Object FullName -Descending | Select-Object -First 1)
}

Set-Content -Path $Log -Value ("== make-package " + (Get-Date) + " ==")

New-Item -ItemType Directory -Force -Path $PkgDir   | Out-Null
New-Item -ItemType Directory -Force -Path $KeyDir   | Out-Null

$signtool = Find-KitTool 'signtool.exe' -X64
$inf2cat  = Find-KitTool 'inf2cat.exe'
if ($null -eq $signtool) { Say 'signtool.exe not found - install the WDK'; exit 1 }
if ($null -eq $inf2cat)  { Say 'inf2cat.exe not found - install the WDK'; exit 1 }

# ---------------------------------------------------------------- certificate
Step 'test certificate' {
    if ((Test-Path $Pfx) -and (Test-Path $PwFile))
    {
        Say "   reusing $Pfx"
        return
    }
    # One certificate per repository, created here and then never again, so that every build
    # from now on signs with the same key. The store copy is only a means of creating the key;
    # the key lives in the PFX from now on.
    $tmp = Get-ChildItem Cert:\Currentuser\My -ErrorAction SilentlyContinue |
          Where-Object { $_.FriendlyName -eq $CertName } | Select-Object -First 1
    if ($tmp) { Remove-Item -Path $tmp.PSPath -Force -ErrorAction SilentlyContinue }

    $cert = New-SelfSignedCertificate -Type CodeSigningCert `
            -Subject "CN=$CertName" -FriendlyName $CertName `
            -CertStoreLocation Cert:\Currentuser\My -NotAfter (Get-Date).AddYears(10) `
            -HashAlgorithm sha256 -KeyLength 2048 -KeyExportPolicy Exportable
    Say "   created $CertName thumbprint=$($cert.Thumbprint) notafter=$($cert.NotAfter.ToString('yyyy-MM-dd'))"

    $chars = (48..57) + (65..90) + (97..122)
    $pw = -join (1..24 | ForEach-Object { [char]($chars | Get-Random) })
    $sec = ConvertTo-SecureString -String $pw -Force -AsPlainText
    Export-PfxCertificate -Cert $cert -FilePath $Pfx -Password $sec | Out-Null
    Set-Content -Path $PwFile -Value $pw -NoNewline -Encoding ascii
    Remove-Item -Path $cert.PSPath -Force -ErrorAction SilentlyContinue
    Say "   exported $Pfx (password in $(Split-Path -Leaf $PwFile))"
}

# ---------------------------------------------------------------- public half
Step 'export public certificate' {
    if (-not (Test-Path $Pfx)) { throw "missing $Pfx" }
    $pw = (Get-Content $PwFile -Raw).Trim()
    $x  = New-Object Security.Cryptography.X509Certificates.X509Certificate2($Pfx, $pw)
    [IO.File]::WriteAllBytes($Cer, $x.Export([Security.Cryptography.X509Certificates.X509ContentType]::Cert))
    Copy-Item $Cer -Destination $PkgDir -Force
    Say "   $Cer -> $PkgDir\linklock-test.cer  subject=$($x.Subject)"
}

# ---------------------------------------------------------------- stage + sign
Step 'stage driver files' {
    foreach ($f in 'lkidd.dll', 'lkidd.inf')
    {
        $src = Join-Path $Out $f
        if (-not (Test-Path $src)) { throw "missing $src - run build\build.ps1 first" }
        Copy-Item $src -Destination $PkgDir -Force
    }
    # a stale .cat from an earlier run would be silently accepted by pnputil
    Remove-Item (Join-Path $PkgDir '*.cat') -Force -ErrorAction SilentlyContinue
    Say "   $((Get-ChildItem $PkgDir | ForEach-Object { $_.Name }) -join ', ')"
}

Step 'sign lkidd.dll' {
    $pw = (Get-Content $PwFile -Raw).Trim()
    $dll = Join-Path $PkgDir 'lkidd.dll'
    # no /t timestamp: a timestamp authority is not needed for a test certificate and being
    # offline must not break the build (same choice as install-admin.ps1)
    $output = & $signtool.FullName sign /fd SHA256 /f $Pfx /p $pw `
                 /d 'LinkLock virtual display adapter' $dll 2>&1
    $output | ForEach-Object { Say "   $_" }
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on lkidd.dll (exit $LASTEXITCODE)" }
}

Step 'catalog (inf2cat)' {
    $output = & $inf2cat.FullName "/driver:$PkgDir" '/os:10_x64' 2>&1
    $output | ForEach-Object { Say "   $_" }
    if (-not (Test-Path (Join-Path $PkgDir 'lkidd.cat'))) { throw 'inf2cat produced no lkidd.cat' }
}

Step 'sign lkidd.cat' {
    $pw = (Get-Content $PwFile -Raw).Trim()
    $cat = Join-Path $PkgDir 'lkidd.cat'
    $output = & $signtool.FullName sign /fd SHA256 /f $Pfx /p $pw $cat 2>&1
    $output | ForEach-Object { Say "   $_" }
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on lkidd.cat (exit $LASTEXITCODE)" }
}

Step 'verify signatures' {
    # NotTrusted is expected here: this build machine does not have to trust the certificate,
    # the trust is imported on the target machine by the installer. What must be true is that
    # the signature exists and the hash matches (Valid / NotTrusted, never HashMismatch).
    foreach ($f in 'lkidd.dll', 'lkidd.cat')
    {
        $s = Get-AuthenticodeSignature (Join-Path $PkgDir $f)
        $who = if ($s.SignerCertificate) { $s.SignerCertificate.Subject } else { '(none)' }
        Say ("   {0}: status={1}  signer={2}" -f $f, $s.Status, $who)
        if ($s.Status -eq 'HashMismatch') { throw "$f signature does not match its contents" }
        if ($s.Status -eq 'NotSigned')    { throw "$f is not signed" }
    }
}

Say 'done.'
Say "   package: $PkgDir"
Say "   failures: $script:Failed"
if ($script:Failed) { exit 1 }
