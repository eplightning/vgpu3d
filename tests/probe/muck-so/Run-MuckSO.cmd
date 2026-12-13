@echo off
if /i "%~1"=="runner" goto runner
echo This installs .2539, runs Muck once and restores .2536.
echo Save work and close DebugView. Keep Steam running. Copy the entire package locally first.
pause
start "" "%SystemRoot%\System32\conhost.exe" "%ComSpec%" /d /c call "%~f0" runner
exit /b
:runner
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Run-StreamOutput.ps1" -Diagnostic
pause
