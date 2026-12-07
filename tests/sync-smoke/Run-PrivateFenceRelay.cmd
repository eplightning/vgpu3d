@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-PrivateFenceRelay.ps1"
set "result=%errorlevel%"
pause
exit /b %result%
