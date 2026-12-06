@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-KeyedBoundary.ps1" -TraceOnly -ResolveSurvey -ResolveDriverVersion 1.0.26335.2483
set "result=%ERRORLEVEL%"
pause
exit /b %result%
