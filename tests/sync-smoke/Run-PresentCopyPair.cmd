@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-DirectGPUFenceSmoke.ps1" -PresentPair
set "result=%errorlevel%"
pause
exit /b %result%
