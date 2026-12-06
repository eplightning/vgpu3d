@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ExplicitFenceInterop.ps1" -Readiness -RestartAdapter -DriverVersion 1.0.26335.2470
set "result=%ERRORLEVEL%"
pause
exit /b %result%
