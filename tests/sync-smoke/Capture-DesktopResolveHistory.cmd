@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Capture-DesktopFence.ps1" -Mode "%~1" -DriverVersion 1.0.26335.2484 -ResolveHistory -Seconds 20
set "result=%ERRORLEVEL%"
pause
exit /b %result%
