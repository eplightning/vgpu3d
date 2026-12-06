@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Capture-DesktopFence.ps1" -Mode on -DriverVersion 1.0.26335.2484 -ResolveHistory -SoakMinutes 6
set "result=%ERRORLEVEL%"
pause
exit /b %result%
