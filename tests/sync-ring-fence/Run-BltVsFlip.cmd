@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-StagingBltCompare.ps1" -CompareFlip -TargetHz 480
set "result=%ERRORLEVEL%"
pause
exit /b %result%
