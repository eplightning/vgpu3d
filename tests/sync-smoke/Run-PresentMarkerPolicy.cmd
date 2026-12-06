@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-AppFenceComparison.ps1" -CompareMarkerPolicy
set "result=%errorlevel%"
pause
exit /b %result%
