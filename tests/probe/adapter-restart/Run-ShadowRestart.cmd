@echo off
start "" conhost.exe powershell.exe -NoProfile -NoExit -ExecutionPolicy Bypass -File "%~dp0Run-ShadowRestart.ps1"
