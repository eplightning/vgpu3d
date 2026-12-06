@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ExplicitFenceInterop.ps1" -Readiness
set "result=%ERRORLEVEL%"
pause
exit /b %result%
