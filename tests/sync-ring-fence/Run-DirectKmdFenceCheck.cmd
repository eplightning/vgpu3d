@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-RingFenceCheck.ps1" -DirectPublish
set "result=%errorlevel%"
pause
exit /b %result%
