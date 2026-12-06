@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-SchedulerRecovery.ps1" -DirectFence
set "result=%errorlevel%"
pause
exit /b %result%
