@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ImmediateBltNodes.ps1"
set "result=%ERRORLEVEL%"
pause
exit /b %result%
