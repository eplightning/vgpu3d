@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-Phase3Baseline.ps1" -GateRetest
set "result=%errorlevel%"
pause
exit /b %result%
