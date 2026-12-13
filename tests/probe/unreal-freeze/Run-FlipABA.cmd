@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-FlipABA.ps1" -MeasureUsage %*
pause
