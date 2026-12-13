@echo off
setlocal
set "VGPU_TRACE_ROOT=%~dp0"
echo Approve one display adapter restart. Keep this window open until recording finishes.
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; $p=Start-Process powershell.exe -Verb RunAs -PassThru -Wait -ArgumentList ('-NoProfile -ExecutionPolicy Bypass -File ' + [char]34 + $env:VGPU_TRACE_ROOT + 'Trace-Restart.ps1' + [char]34); Write-Host ('Recorder exit code ' + $p.ExitCode)"
call "%~dp0Check-LastRestart.cmd"
