@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-D3D9On12Relay.ps1"
set "result=%errorlevel%"
pause
exit /b %result%
