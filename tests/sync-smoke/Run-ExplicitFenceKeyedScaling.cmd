@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-ExplicitFenceInterop.ps1" -PrivateImport -CompareKeyedRelay -KeyedScaling -DriverVersion 1.0.26335.2479
set "result=%ERRORLEVEL%"
pause
exit /b %result%
