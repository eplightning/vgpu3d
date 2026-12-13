@echo off
start "" "%SystemRoot%\System32\conhost.exe" "%ComSpec%" /d /c call "%~dp0Run-FlipABA.cmd" -ResumeB
