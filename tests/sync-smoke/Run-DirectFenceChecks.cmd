@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0direct-fence-check\Run-RingFenceCheck.ps1" -DirectPublish
set "progress=%errorlevel%"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0direct-gpu-fence-check\Run-DirectGPUFenceSmoke.ps1"
set "smoke=%errorlevel%"
echo Context progress exit=%progress%  Direct fence smoke exit=%smoke%
pause
if not "%progress%"=="0" exit /b %progress%
exit /b %smoke%
