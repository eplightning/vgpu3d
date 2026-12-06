@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-StagingBltCompare.ps1" -Phase4Smoke
set "result=%ERRORLEVEL%"
pause
exit /b %result%
