@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-FlipRecovery.ps1" %*
pause
