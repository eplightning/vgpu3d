@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-Phase1PublicationControl.ps1"
set "result=%errorlevel%"
pause
exit /b %result%
