@echo off
setlocal
pushd "%~dp0" || exit /b 1
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run.ps1"
set "rc=%errorlevel%"
popd
pause
exit /b %rc%
