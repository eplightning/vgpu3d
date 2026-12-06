@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Capture-DesktopFence.ps1" -Mode "%~1"
set "result=%ERRORLEVEL%"
pause
exit /b %result%
