@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-AppFenceComparison.ps1" -CompareWaitTimers
set "result=%errorlevel%"
pause
exit /b %result%
