@echo off
setlocal
pushd "%~dp0" || exit /b 1
set "VN_PERF=sync_win32_mem_import,no_async_mem_alloc,no_async_image_create"
set "VN_DEBUG="
set "VN_VGPU_NO_LINEAR="
set "log=%CD%\modifier-views.txt"
Check-VenusModifiers.exe --views > "%log%" 2>&1
set "rc=%errorlevel%"
>> "%log%" echo ProbeExitCode=%rc%
findstr /B /C:"Guest " /C:"Selector " /C:"View " /C:"Probe" "%log%"
echo Copy back "%log%"
popd
pause
exit /b %rc%
