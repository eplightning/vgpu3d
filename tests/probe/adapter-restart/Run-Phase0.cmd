@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-Phase0.ps1"
set "rc=%errorlevel%"
pause
exit /b %rc%
