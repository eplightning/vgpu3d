@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-FlipCheck.ps1" -Regression
pause
