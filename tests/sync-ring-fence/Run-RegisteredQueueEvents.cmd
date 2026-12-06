@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-MarkerPublicationChecks.ps1" -Baseline -DriverVersion 1.0.26335.2436 %*
set "result=%errorlevel%"
pause
exit /b %result%
