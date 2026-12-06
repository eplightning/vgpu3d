@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-RingFenceCheck.ps1" -D3D12ToVulkan
set "result=%errorlevel%"
pause
exit /b %result%
