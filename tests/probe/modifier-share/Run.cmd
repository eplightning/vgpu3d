@echo off
setlocal
pushd "%~dp0" || exit /b 1
set "VN_PERF=sync_win32_mem_import,no_async_mem_alloc,no_async_image_create"
set "VN_DEBUG="
set "VN_VGPU_NO_LINEAR="
set "log=%CD%\modifier-share.txt"
echo Running 15 image sharing tests. No adapter restart or driver install.
Check-Share.exe > "%log%" 2>&1
set "rc=%errorlevel%"
>> "%log%" echo ProbeExitCode=%rc%
findstr /B /C:"PASS " /C:"FAIL " /C:"TOTAL " "%log%"
echo Copy this file back to the share:
echo "%log%"
popd
pause
exit /b %rc%
