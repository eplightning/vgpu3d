@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0checks\Run-SharedImportSmoke.ps1"
set "shared=%errorlevel%"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0checks\Run-DirectGPUFenceSmoke.ps1"
set "smoke=%errorlevel%"
echo Shared import exit=%shared%  Direct fence smoke exit=%smoke%
pause
if not "%shared%"=="0" exit /b %shared%
exit /b %smoke%
