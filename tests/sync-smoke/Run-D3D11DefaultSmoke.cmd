@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-D3D11DefaultSmoke.ps1"
set "result=%ERRORLEVEL%"
pause
exit /b %result%
