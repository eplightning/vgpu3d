@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-SharedTextureSync.ps1" -TokenProbe
set "result=%ERRORLEVEL%"
pause
exit /b %result%
