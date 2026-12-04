# build-installer.ps1 -- compiles installer\LinkLock.iss into dist\LinkLock-Setup-<version>.exe
#
# Needs Inno Setup (compiler ISCC.exe). Install it with:
#     winget install --id JRSoftware.InnoSetup --exact
# which on this machine lands in %LOCALAPPDATA%\Programs\Inno Setup 6. The script looks in the
# usual places and in Inno Setup 7 as a fall back.
#
# Run build\build.ps1 and build\make-package.ps1 first: the wizard ships out\*.exe and the
# signed driver package in dist\driver, and ISCC fails on a missing Source: file.

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $PSScriptRoot
$Iss  = Join-Path $Root 'installer\LinkLock.iss'
$Log  = Join-Path $PSScriptRoot 'build-installer.log'

if (-not (Test-Path $Iss)) { throw "missing $Iss" }

$candidates = @(
    (Join-Path ${env:LOCALAPPDATA} 'Programs\Inno Setup 6\ISCC.exe'),
    (Join-Path ${env:ProgramFiles} 'Inno Setup 6\ISCC.exe'),
    "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
    (Join-Path ${env:LOCALAPPDATA} 'Programs\Inno Setup 7\ISCC.exe'),
    "${env:ProgramFiles(x86)}\Inno Setup 7\ISCC.exe"
)
$Iscc = $null
foreach ($c in $candidates) { if ($c -and (Test-Path $c)) { $Iscc = $c; break } }
if (-not $Iscc)
{
    throw 'ISCC.exe not found - install Inno Setup: winget install --id JRSoftware.InnoSetup --exact'
}

# The wizard is English and uses Inno Setup's own Default.isl, so nothing language-related is
# vendored here any more. (An earlier pass shipped a Swedish .isl; the product is a general one,
# not one company's Swedish tool, and that was dropped.)

# The wizard's version and channel come out of app\version.h, not out of a second number maintained by
# hand in the .iss. 0.1.1 shipped with the wizard saying one thing and lktray.exe another because both
# had to be edited; parsing the one stamp here makes that impossible.
$Stamp = Get-Content (Join-Path $Root 'app\version.h') -Raw
$vm = [regex]::Match($Stamp, 'LK_VERSION_STRING\s+"([^"]+)"')
$cm = [regex]::Match($Stamp, 'LK_CHANNEL_A\s+"([^"]+)"')
if (-not $vm.Success -or -not $cm.Success)
{
    throw 'app\version.h carries no LK_VERSION_STRING / LK_CHANNEL_A to hand to the wizard'
}
$env:LK_VERSION_STRING = $vm.Groups[1].Value
$env:LK_CHANNEL_A      = $cm.Groups[1].Value
Write-Host "wizard version: $env:LK_VERSION_STRING ($env:LK_CHANNEL_A), read from app\version.h"

Write-Host "compiler: $Iscc"
Remove-Item $Log -Force -ErrorAction SilentlyContinue

# ISCC writes its report to stdout; keep it in a log next to the other build logs.
$output = & $Iscc /Qp $Iss 2>&1
$output | ForEach-Object { Write-Host $_ }
$output | Set-Content $Log
if ($LASTEXITCODE -ne 0) { throw "ISCC exited with $LASTEXITCODE (see $Log)" }

foreach ($exe in (Get-ChildItem (Join-Path $Root 'dist') -Filter 'LinkLock-Setup-*.exe'))
{
    Write-Host ("{0}  {1:N0} bytes  sha256={2}" -f $exe.Name, $exe.Length,
                (Get-FileHash $exe.FullName -Algorithm SHA256).Hash)
}
