@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ExplicitFenceInterop.ps1" -CheckDefault -PrivateImport -RestartAdapter -DriverVersion 1.0.26335.2474
set "result=%ERRORLEVEL%"
pause
exit /b %result%
