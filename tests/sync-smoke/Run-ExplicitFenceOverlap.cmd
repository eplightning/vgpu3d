@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ExplicitFenceInterop.ps1" -PrivateImport -CompareOptIn -DriverVersion 1.0.26335.2475
set "result=%ERRORLEVEL%"
pause
exit /b %result%
