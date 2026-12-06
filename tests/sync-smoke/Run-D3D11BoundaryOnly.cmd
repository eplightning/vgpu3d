@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ExplicitFenceInterop.ps1" -PrivateImport -BoundaryOnly -DriverVersion 1.0.26335.2481
set "result=%ERRORLEVEL%"
pause
exit /b %result%
