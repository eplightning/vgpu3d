@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-DesktopPacing.ps1" -DriverVersion 1.0.26335.2486
set "result=%ERRORLEVEL%"
pause
exit /b %result%
