# build.ps1 -- compile and link the LinkLock indirect display driver without Visual Studio
# project machinery: cl.exe + link.exe driven directly, so the build depends only on the
# SDK/WDK headers and the MSVC toolset.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1 [-Clean]
param([switch]$Clean)

$ErrorActionPreference = 'Stop'

$root   = Split-Path -Parent $PSScriptRoot   # works from wherever the tree lives
$src    = Join-Path $root 'driver\lkidd'
$shared = Join-Path $root 'driver\include'
$out    = Join-Path $root 'out'
$obj    = Join-Path $out 'obj'

$wdk    = 'C:\Program Files (x86)\Windows Kits\10'
$sdkVer = '10.0.26100.0'
# The WDK ships headers/libs up to 2.35, but the INBOX UMDF runtime on 24H2
# (10.0.26100, WUDFx02000.dll) treats 2.35 as pre-release and refuses to bind the
# WDF call table: System log event 10117, device ends up CM_PROB_FAILED_ADD and
# FxDriverEntryUm is never called. 2.33 (WDF 1.31) is the release level the inbox
# runtime accepts. This one variable drives defines + include + lib + the INF's
# UmdfVersionNumber, so do not raise it just because the WDK has something newer.
$umdf   = '2.33'
$iddcx  = '1.10'      # IddCx version we compile against

$vs   = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools'
$msvc = Get-ChildItem (Join-Path $vs 'VC\Tools\MSVC') -Directory | Sort-Object Name -Descending | Select-Object -First 1
if (-not $msvc) { throw "no MSVC toolset under $vs\VC\Tools\MSVC" }
$msvcDir = $msvc.FullName
$clExe   = Join-Path $msvcDir 'bin\Hostx64\x64\cl.exe'
$linkExe = Join-Path $msvcDir 'bin\Hostx64\x64\link.exe'
if (-not (Test-Path $clExe)) { throw "cl.exe not found: $clExe" }

if ($Clean) {
    # Every source is recompiled on every run anyway, but out\ also holds the signed
    # package (lkidd.cat, the staging copies); -Clean wipes that so a later run cannot
    # silently reuse a .cat that no longer matches the rebuilt dll.
    Write-Host "== clean: removing $out"
    Remove-Item -Recurse -Force $out -ErrorAction SilentlyContinue
}

New-Item -ItemType Directory -Force -Path $obj | Out-Null

$defines = @(
    '/DWIN32','/D_WIN64','/D_AMD64_','/DAMD64',
    '/DUNICODE','/D_UNICODE','/D_CRT_SECURE_NO_WARNINGS',
    '/D_WIN32_WINNT=0x0A00','/DWINVER=0x0A00','/DNTDDI_VERSION=0x0A000000',
    '/DUMDF_DRIVER','/DUMDF_VERSION_MAJOR=2',"/DUMDF_VERSION_MINOR=$($umdf.Split('.')[1])",
    '/D_ATL_NO_WIN_SUPPORT',
    "/DIDDCX_VERSION_MAJOR=$($iddcx.Split('.')[0])","/DIDDCX_VERSION_MINOR=$($iddcx.Split('.')[1])",
    '/DIDDCX_MINIMUM_VERSION_REQUIRED=4'
)

$includes = @(
    "/I$shared",
    "/I$src",
    "/I$msvcDir\include",
    "/I$wdk\Include\wdf\umdf\$umdf",
    "/I$wdk\Include\wdf\umdf\$umdf\minwin",
    "/I$wdk\Include\wdf\umdf\$umdf\mincore",
    "/I$wdk\Include\$sdkVer\shared",
    "/I$wdk\Include\$sdkVer\um",
    "/I$wdk\Include\$sdkVer\winrt",
    "/I$wdk\Include\$sdkVer\um\iddcx\$iddcx",
    "/I$wdk\Include\$sdkVer\ucrt"
)

$cflags = @('/c','/nologo','/W3','/std:c++17','/EHsc','/O2','/GS','/utf-8','/MT','/wd4005')
$cflags = $cflags + $defines + $includes

$sources = @('lkidd.cpp','lk_ctl.cpp')
$objs = @()
foreach ($s in $sources) {
    $srcPath = Join-Path $src $s
    if (-not (Test-Path $srcPath)) { throw "missing source: $srcPath" }
    $objPath = Join-Path $obj ($s -replace '\.cpp$','.obj')
    Write-Host "== cl $s"
    # /Fo needs the full object path: a trailing backslash here would escape the quote
    # that PowerShell adds around the argument and glue the next argument onto it.
    & $clExe @cflags "/Fo$objPath" $srcPath
    if ($LASTEXITCODE -ne 0) { throw "compile failed for $s (exit $LASTEXITCODE)" }
    $objs += $objPath
}

$libPaths = @(
    "/LIBPATH:$wdk\Lib\$sdkVer\um\x64",
    "/LIBPATH:$wdk\Lib\$sdkVer\um\x64\iddcx\$iddcx",
    "/LIBPATH:$wdk\Lib\wdf\umdf\x64\$umdf",
    "/LIBPATH:$wdk\Lib\$sdkVer\ucrt\x64",
    "/LIBPATH:$msvcDir\lib\x64",
    "/LIBPATH:$msvcDir\lib\onecore\x64"
)

$libs = @(
    'WdfDriverStubUm.lib',        # UMDF 2 entry point (FxDriverEntryUm) + WDF call table
    "iddcxstub.lib",              # IddCx call table stub
    'ntdll.lib',
    'onecoreuap.lib',
    'mincore.lib',
    'avrt.lib',
    'd3d11.lib',
    'dxgi.lib',
    'dxguid.lib',
    'uuid.lib',
    'oldnames.lib',
    # Static CRT: a driver host process must not depend on the UCRT DLL.
    'libcpmt.lib',
    'libvcruntime.lib',
    'libucrt.lib',
    'libcmt.lib',
    'legacy_stdio_definitions.lib'
)

# The image entry point must stay the C runtime's (DllMainCRTStartup): it is what initialises
# the CRT and the C++ globals, and it is what calls our DllMain. FxDriverEntryUm is exported
# through lkidd.def for WUDFHost to resolve -- see the comments in that file.
$linkFlags = @('/nologo','/DLL','/SUBSYSTEM:WINDOWS','/MACHINE:X64',
               '/NXCOMPAT','/DYNAMICBASE','/MANIFEST:NO','/OPT:REF','/OPT:ICF',
               '/MAP')
$target = Join-Path $out 'lkidd.dll'

Write-Host "== link -> $target"
& $linkExe @linkFlags @libPaths "/OUT:$target" `
    "/DEF:$(Join-Path $root 'driver\lkidd\lkidd.def')" $objs $libs
if ($LASTEXITCODE -ne 0) { throw "link failed (exit $LASTEXITCODE)" }

# ---------------------------------------------------------------- lkctl.exe (console tool)
# Same toolchain, plain user-mode console application: it creates the software device and
# talks to the driver through the IOCTLs in lk_share.h.
$toolDefines = @(
    '/DWIN32','/D_WIN64','/D_AMD64_','/DAMD64',
    '/DUNICODE','/D_UNICODE','/D_CRT_SECURE_NO_WARNINGS',
    '/D_WIN32_WINNT=0x0A00','/DWINVER=0x0A00','/DNTDDI_VERSION=0x0A000000'
)
$toolFlags = @('/c','/nologo','/W3','/std:c++17','/EHsc','/O2','/GS','/utf-8','/MT') +
             $toolDefines + $includes

$toolObj = Join-Path $obj 'lkctl.obj'
Write-Host "== cl tools\lkctl.cpp"
& $clExe @toolFlags "/Fo$toolObj" (Join-Path $root 'tools\lkctl.cpp')
if ($LASTEXITCODE -ne 0) { throw "compile failed for tools\lkctl.cpp (exit $LASTEXITCODE)" }

$dispObj = Join-Path $obj 'lk_disp.obj'
Write-Host "== cl tools\lk_disp.cpp"
& $clExe @toolFlags "/Fo$dispObj" (Join-Path $root 'tools\lk_disp.cpp')
if ($LASTEXITCODE -ne 0) { throw "compile failed for tools\lk_disp.cpp (exit $LASTEXITCODE)" }

# The version resource of lkctl.exe, so the tool carries the same 0.1.0 as the wizard and the
# tray. rc.exe comes from the SDK bin (the MSVC bin has no resource compiler) and needs the SDK
# include directories handed to it explicitly, because this script never enters a developer shell.
$rcExe = Get-ChildItem (Join-Path $wdk 'bin') -Recurse -Filter rc.exe -ErrorAction SilentlyContinue |
         Where-Object { $_.DirectoryName -like '*x64' } |
         Sort-Object FullName -Descending | Select-Object -First 1
$toolRes = $null
if ($rcExe)
{
    $toolRes = Join-Path $obj 'lkctl.res'
    Write-Host "== rc app\lkctl.rc -> lkctl.res"
    & $rcExe.FullName /nologo /I (Join-Path $root 'app') `
        /I (Join-Path $wdk "Include\$sdkVer\shared") `
        /I (Join-Path $wdk "Include\$sdkVer\um") `
        /I (Join-Path $wdk "Include\$sdkVer\ucrt") `
        /fo $toolRes (Join-Path $root 'app\lkctl.rc')
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $toolRes))
    {
        # Not fatal: an exe without a version resource still works, it just says nothing in
        # Explorer. Say so loudly instead of letting it look like it was compiled in.
        Write-Warning 'lkctl.rc did not compile - lkctl.exe gets no version resource'
        $toolRes = $null
    }
}
else { Write-Warning 'rc.exe not found under the WDK bin - lkctl.exe gets no version resource' }

$toolLibs = @('swdevice.lib','setupapi.lib','onecoreuap.lib','uuid.lib','oldnames.lib',
              'libcpmt.lib','libvcruntime.lib','libucrt.lib','libcmt.lib')
$toolTarget = Join-Path $out 'lkctl.exe'
Write-Host "== link -> $toolTarget"
$linkExtras = @(); if ($toolRes) { $linkExtras += $toolRes }
& $linkExe /nologo /SUBSYSTEM:CONSOLE /MACHINE:X64 /NXCOMPAT /DYNAMICBASE /MANIFEST:NO `
    /OPT:REF /OPT:ICF @libPaths "/OUT:$toolTarget" $toolObj $dispObj @linkExtras $toolLibs
if ($LASTEXITCODE -ne 0) { throw "link failed for lkctl.exe (exit $LASTEXITCODE)" }

# Stage the package: dll + inf (pnputil wants UTF-16 for the inf) + a copy of the inf source
Copy-Item (Join-Path $src 'lkidd.inf') (Join-Path $out 'lkidd.inf') -Force
$infSrc = Get-Content (Join-Path $src 'lkidd.inf') -Raw
$infSrc = $infSrc -replace '\$UMDFVersion\$', $umdf
[System.IO.File]::WriteAllText((Join-Path $out 'lkidd.inf'), $infSrc, [System.Text.Encoding]::Unicode)
Write-Host "== staged: $out\lkidd.dll, $out\lkidd.inf (UMDF $umdf, IddCx $iddcx)"
