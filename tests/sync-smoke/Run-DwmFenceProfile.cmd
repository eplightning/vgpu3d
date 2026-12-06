@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-DwmFenceProfile.ps1"
set "result=%ERRORLEVEL%"
pause
exit /b %result%
