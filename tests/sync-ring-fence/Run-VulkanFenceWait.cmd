@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-BridgeRecovery.ps1" -OrdinaryFenceWait
set "result=%errorlevel%"
pause
exit /b %result%
