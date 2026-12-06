@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-StagingBltCompare.ps1" -TargetHz 480
set "result=%errorlevel%"
pause
exit /b %result%
