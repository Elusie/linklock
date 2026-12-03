# Builds the LinkLock tray agent. It needs no WDK headers - only user32/gdi32/shell32 plus
# advapi32 (the HKCU Run value behind "start with Windows") - so this
# script does not touch the driver build (build.ps1) at all.
param([string]$Root = (Split-Path -Parent $PSScriptRoot))
$ErrorActionPreference = 'Stop'

$cl = Get-Command cl.exe -ErrorAction SilentlyContinue
if ($null -eq $cl) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { throw "no Visual Studio found (cl.exe not on PATH)" }
    $install = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
    Import-Module (Join-Path $install 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $install -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}

New-Item -ItemType Directory -Force -Path (Join-Path $Root 'out') | Out-Null
Push-Location $Root
try {
    # The logo. rc.exe compiles app\linklock.rc (which embeds app\linklock.ico) and the .res is
    # linked in, so lktray.exe carries the mark in Explorer and the window can wear it without the
    # .ico being present. make_logo.py is what writes that .ico (16..256).
    Write-Output '== rc app\linklock.rc'
    & rc /nologo /I app /fo out\linklock.res app\linklock.rc
    if ($LASTEXITCODE -ne 0) { throw 'icon resource compile failed' }

    Write-Output '== cl app\lktray.cpp app\lkui.cpp'
    & cl /nologo /W4 /EHsc /std:c++17 /utf-8 /DWIN32 /D_WIN64 /DUNICODE /D_UNICODE /O2 /DNDEBUG `
        /Fo'out\' /Fd'out\lktray.pdb' app\lktray.cpp app\lkui.cpp out\linklock.res /Fe'out\lktray.exe' `
        /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib comctl32.lib uxtheme.lib advapi32.lib dwmapi.lib
    if ($LASTEXITCODE -ne 0) { throw 'lktray compile failed' }

    foreach ($ico in @('linklock.ico', 'linklock-dark.ico')) {
        if (Test-Path "app\$ico") { Copy-Item "app\$ico" "out\$ico" -Force }
    }
    Write-Output '== marks copied to out\ (install-tray.ps1 copies them next to the exe)'
}
finally {
    Pop-Location
}
Write-Output "== lktray.exe built (user32/gdi32/shell32/comctl32/uxtheme/advapi32 only, no WDK)"
