$ErrorActionPreference = 'Stop'
$gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
if ($gpu.DriverVersion -ne '1.0.26335.2546' -or $gpu.ConfigManagerErrorCode) { throw 'Expected .2546 and a healthy VirtIO GPU.' }
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-phase0-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath "$folder\summary.txt" -Value $line -Encoding UTF8
}
Report "Results in $folder"
$reg = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D\Parameters' -Name RefreshRateHz -ErrorAction SilentlyContinue
$session = (Get-Process -Id $PID).SessionId
$dwm = Get-Process dwm | Where-Object SessionId -eq $session
Report "DriverVersion=$($gpu.DriverVersion) CurrentRefreshRate=$($gpu.CurrentRefreshRate) Override=$($reg.RefreshRateHz) QpcFrequency=$([Diagnostics.Stopwatch]::Frequency) DwmPid=$($dwm.Id)"
$hostMode = Read-Host 'Enter host display Hz and viewer (e.g. 120 SPICE GL). Keep the viewer connected and visible for 30 seconds'
Report "Viewer=$hostMode"
try {
    $options = '--process_name dwm.exe --process_name Check-Recreate.exe --timed 29 --terminate_after_timed --v1_metrics --qpc_time --no_console_stats --session_name VgpuPhase0-{0} --output_file "{1}\presents.csv"' -f $PID,$folder
    $rec = Start-Process "$PSScriptRoot\PresentMon.exe" -ArgumentList $options -Verb RunAs -WindowStyle Hidden -PassThru
    $null = $rec.Handle
    Start-Sleep -Seconds 1
    $reader = Start-Process "$PSScriptRoot\Read-Timing.exe" -ArgumentList '--phase-samples 26' -NoNewWindow -PassThru -RedirectStandardOutput "$folder\timing.csv" -RedirectStandardError "$folder\reader.log"
    $null = $reader.Handle
    Start-Sleep -Seconds 3
    if ($reader.HasExited) { throw 'KMD reader stopped early. See reader.log.' }
    $motion = Start-Process "$PSScriptRoot\x64\Check-Recreate.exe" -ArgumentList '--motion' -NoNewWindow -PassThru -RedirectStandardOutput "$folder\motion.txt" -RedirectStandardError "$folder\driver.log"
    $null = $motion.Handle
    if (!$motion.WaitForExit(30000)) { $motion.Kill(); throw 'Motion timed out.' }
    if (!$reader.WaitForExit(15000) -or !$rec.WaitForExit(15000)) { throw 'Capture timeout.' }
    Report "MotionExit=$($motion.ExitCode) ReaderExit=$($reader.ExitCode) PresentMonExit=$($rec.ExitCode)"
    $rows = @(Import-Csv "$folder\timing.csv")
    $ticks = @($rows | Where-Object kind -eq '1')
    $flushes = @($rows | Where-Object kind -eq '2')
    $frames = @(Import-Csv "$folder\presents.csv" | Where-Object ProcessID -eq $dwm.Id)
    Report "Vblanks=$($ticks.Count) FlushReplies=$($flushes.Count) DwmPresents=$($frames.Count)"
    if (!$ticks.Count -or !$frames.Count -or $motion.ExitCode -or $reader.ExitCode -or $rec.ExitCode) { throw 'Incomplete capture.' }
} catch {
    Report "FAIL $_"
    exit 1
} finally {
    Report "Copy the full results folder $folder"
}
