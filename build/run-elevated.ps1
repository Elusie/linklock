# run-elevated.ps1 -- run another script with an elevated token and show its output.
# This machine answers UAC elevation requests automatically (ConsentPromptBehaviorAdmin=0),
# so no one has to click; the elevated child writes to a log file we print afterwards.
param(
    [Parameter(Mandatory = $true)][string]$File,
    [string]$Arguments = '',
    [string]$Log = 'C:\Users\Public\lk_elev_last.log'
)

$ErrorActionPreference = 'Stop'
Remove-Item $Log -Force -ErrorAction SilentlyContinue

$exe = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'

# A wrapper script does the redirection: neither powershell.exe nor cmd.exe reliably
# honours ">" passed through Start-Process, and the wrapper's own path has no spaces.
$wrapper = 'C:\Users\Public\lk_elev_wrap.ps1'
@"
# ">" alone loses nothing here: the *> form also captures Write-Host (information stream).
& '$File' $Arguments *> '$Log'
exit `$LASTEXITCODE
"@ | Set-Content -Encoding UTF8 $wrapper

try {
    Start-Process -FilePath $exe -Verb RunAs -WindowStyle Hidden `
        -ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-File',$wrapper) -Wait -ErrorAction Stop
    Write-Host "elevated run finished: $File"
} catch {
    Write-Host ('ERR: ' + $_.Exception.Message)
}

if (Test-Path $Log) { Get-Content $Log } else { Write-Host '(the elevated process produced no log)' }
