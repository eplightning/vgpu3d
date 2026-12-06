@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-QueueEventRecovery.ps1" %*
set "result=%errorlevel%"
pause
exit /b %result%
