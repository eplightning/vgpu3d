@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Enable-DwmDumps.ps1"
if errorlevel 1 goto end
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0vgpu3d\install.ps1"
:end
pause
