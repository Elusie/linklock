@echo off
rem LinkLock driver setup. Double-click is enough: it re-launches itself elevated (one UAC prompt).
setlocal
net session >nul 2>&1
if errorlevel 1 (
    echo Requesting administrator rights...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install-admin.ps1" %*
echo.
echo (log: %~dp0install-admin.log)
pause
