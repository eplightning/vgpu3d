@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-SubmitGuardTiming.ps1" -CompareDeferredWake
set "result=%errorlevel%"
pause
exit /b %result%
