@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-D3D11ResolveHistory.ps1"
set "result=%ERRORLEVEL%"
pause
exit /b %result%
