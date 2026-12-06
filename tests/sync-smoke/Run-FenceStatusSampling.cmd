@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-AppFenceComparison.ps1" -CompareStatusSampling
set "result=%errorlevel%"
pause
exit /b %result%
