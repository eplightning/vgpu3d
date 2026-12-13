@echo off
start "" conhost.exe powershell.exe -NoProfile -NoExit -ExecutionPolicy Bypass -File "%~dp0Run-Phase0Offset.ps1"
