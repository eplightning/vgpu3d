@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-KeyedBoundary.ps1" -TraceOnly -ResolveSurvey
set "result=%ERRORLEVEL%"
pause
exit /b %result%
