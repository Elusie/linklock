# build-probes.ps1 -- compile the small diagnostic helpers in tools\ (ini_probe, tray UI probe).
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

Push-Location $Root
try {
    foreach ($probe in 'ini_probe', 'raw_paths', 'dpi_probe', 'combo_probe', 'color_probe', 'lk_pairflags', 'lk_clone') {
        & cl /nologo /W3 /EHsc /std:c++17 /utf-8 /DUNICODE /D_UNICODE /Fo'out\' "tools\$probe.cpp" /Fe"out\$probe.exe" /link /SUBSYSTEM:CONSOLE user32.lib gdi32.lib uxtheme.lib
        if ($LASTEXITCODE -ne 0) { throw "$probe compile failed" }
    }
    $W = "$env:SystemRoot\Microsoft.NET\Framework64\v4.0.30319"
    & "$env:SystemRoot\Microsoft.NET\Framework64\v4.0.30319\csc.exe" -nologo -target:exe `
        -out:"$Root\out\ui_tool.exe" -r:"$W\WPF\UIAutomationClient.dll" -r:"$W\WPF\UIAutomationTypes.dll" `
        -r:"$W\WPF\WindowsBase.dll" "$Root\tools\ui_tool.cs"
}
finally { Pop-Location }
