@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-DesktopPacing.ps1"
set "result=%ERRORLEVEL%"
pause
exit /b %result%
