@echo off
echo Start Muck normally when capture is live. Close it at the menu.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-FlipCheck.ps1" -Apps -Seconds 60
pause
