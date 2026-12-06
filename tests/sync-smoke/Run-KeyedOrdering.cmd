@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-KeyedOrdering.ps1" %*
set "result=%ERRORLEVEL%"
pause
exit /b %result%
