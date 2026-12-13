@echo off
setlocal
pushd "%~dp0" || exit /b 1
set "VN_VGPU_NO_LINEAR="
set "VN_DEBUG="
set "log=%CD%\venus-modifiers.txt"
echo Checking Venus on NVIDIA. No driver installation is required.
Check-VenusModifiers.exe > "%log%" 2>&1
set "rc=%errorlevel%"
echo ProbeExitCode=%rc%>> "%log%"
findstr /B /C:"Guest " /C:"Public " /C:"SUMMARY " /C:"Probe" /C:"INCONCLUSIVE" "%log%"
echo Please copy this file back to the share:
echo "%log%"
popd
pause
exit /b %rc%
