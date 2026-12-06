@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-Phase2Wrapup.ps1" -GameSession %*
set "result=%errorlevel%"
pause
exit /b %result%
