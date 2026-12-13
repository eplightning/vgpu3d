param([ValidatePattern('^vgpu-recovery-[0-9]{8}-[0-9]{6}-[0-9]{3}$')][string]$Batch, [switch]$Install)
$ErrorActionPreference = 'Stop'
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-recreate-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
if ($Batch) {
    $stage = if ($Install) { 'install' } else { 'restart' }
    $folder = Join-Path ([Environment]::GetFolderPath('Desktop')) "$Batch\$stage"
} elseif ($Install) { throw 'Use Run-Recovery.cmd for installation.' }
$null = New-Item -ItemType Directory -Path $folder
function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath (Join-Path $folder 'summary.txt') -Value $line -Encoding UTF8
}
function Adapter {
    Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
}
function SessionState {
    $session = (Get-Process -Id $PID).SessionId
    Get-Process explorer,dwm -ErrorAction SilentlyContinue | Where-Object SessionId -eq $session |
        Sort-Object Id | ForEach-Object { "$($_.Name) PID=$($_.Id)" }
}
$start = Get-Date
$gpu = Adapter
if (!$gpu -or $gpu.ConfigManagerErrorCode) { throw 'Expected a healthy VirtIO GPU.' }
if (!$Install -and $gpu.DriverVersion -ne '1.0.26335.2550') { throw 'Expected .2550 for restart.' }
Report "Results in $folder"
Report "DriverVersion=$($gpu.DriverVersion) RefreshHz=$($gpu.CurrentRefreshRate)"
$before = @(SessionState)
Report ($before -join ', ')
$tasks = @()
$ok = $true
try {
    foreach ($test in 'x64','x86','x64-queue','x86-queue') {
        $arch = $test.Split('-')[0]
        $options = @{}
        if ($test -like '*-queue') { $options.ArgumentList = '--queue' }
        $dir = Join-Path $folder $test
        $null = New-Item -ItemType Directory -Path $dir
        $proc = Start-Process (Join-Path $PSScriptRoot "$arch\Check-Recreate.exe") @options -WorkingDirectory $dir -NoNewWindow -PassThru -RedirectStandardOutput "$dir\stdout.txt" -RedirectStandardError "$dir\stderr.txt"
        $null = $proc.Handle
        $tasks += [pscustomobject]@{Arch=$test;Process=$proc;Dir=$dir}
    }
    foreach ($task in $tasks) {
        $limit = [DateTime]::UtcNow.AddSeconds(30)
        while (!(Test-Path "$($task.Dir)\ready")) {
            if ($task.Process.HasExited -or [DateTime]::UtcNow -gt $limit) { throw "$($task.Arch) did not pass initial device checks." }
            Start-Sleep -Milliseconds 150
        }
        Report "$($task.Arch) pid=$($task.Process.Id) ready"
    }
    if ($Install) {
        Report 'Updating to .2550 in place. Keep Explorer running.'
        $line = '-NoProfile -ExecutionPolicy Bypass -File "{0}\Install-Tracked.ps1" -Batch "{1}"' -f $PSScriptRoot,$Batch
    } elseif ($Batch) {
        Report 'Restarting the adapter on .2550.'
        $line = '-NoProfile -ExecutionPolicy Bypass -File "{0}\Trace-Restart.ps1" -Batch "{1}" -Light' -f $PSScriptRoot,$Batch
    } else {
        $line = '-NoProfile -ExecutionPolicy Bypass -File "{0}\Trace-Restart.ps1" -RunName "{1}"' -f $PSScriptRoot,(Split-Path $folder -Leaf)
    }
    $restart = Start-Process "$PSHOME\powershell.exe" -ArgumentList $line -Verb RunAs -WindowStyle Hidden -PassThru
    $null = $restart.Handle
    if (!$restart.WaitForExit(105000)) { throw 'Elevated step still pending. Do not retry until PnP finishes.' }
    if ($restart.ExitCode -ne 0) { throw "Elevated step failed or timed out. Check trace\summary.txt and Desktop\vgpu-restart-error.txt" }
    Get-Content "$folder\trace\summary.txt" | ForEach-Object { Report $_ }
    $gpu = Adapter
    Report "After driver=$($gpu.DriverVersion) status=$($gpu.ConfigManagerErrorCode) Hz=$($gpu.CurrentRefreshRate)"
    if (!$gpu -or $gpu.ConfigManagerErrorCode -or $gpu.DriverVersion -ne '1.0.26335.2550') { throw 'Adapter did not recover on .2550.' }
    $after = @(SessionState)
    Report ($after -join ', ')
    $survived = ($before -join ',') -eq ($after -join ',') -and ($before -match '^explorer ') -and ($before -match '^dwm ')
    Report "ShellSurvived=$survived"
    if (!$survived) { $ok = $false }
    foreach ($task in $tasks) { New-Item -ItemType File -Path "$($task.Dir)\resume" | Out-Null }
    foreach ($task in $tasks) {
        $p = $task.Process
        $finished = $p.WaitForExit(30000)
        $out = [string](Get-Content -LiteralPath "$($task.Dir)\stdout.txt" -Raw)
        $pass = $finished -and $p.ExitCode -eq 0 -and $out -match 'PASS recreated'
        if ($task.Arch -notlike '*-queue') { $pass = $pass -and $out -match 'old device status=0x[89a-f]' }
        if (!$pass) { $ok = $false }
        Report "$($task.Arch) pid=$($p.Id) exit=$($p.ExitCode) pass=$pass"
        Report $out
    }
    Report 'Check taskbar, thumbnails, Peek and Mica without restarting Explorer. Report visual results separately.'
    Report "AutomaticPass=$ok"
} catch {
    Report "FAIL $_"
    $ok = $false
} finally {
    foreach ($task in $tasks) {
        if (!$task.Process.HasExited) { $task.Process.Kill() }
        $task.Process.Dispose()
    }
    Get-WinEvent -FilterHashtable @{LogName='Application';Id=1000,1001;StartTime=$start} -ErrorAction SilentlyContinue |
        Where-Object Message -match 'dwm.exe|explorer.exe|Check-Recreate.exe' |
        Format-List TimeCreated,Id,Message | Out-File "$folder\events.txt" -Encoding utf8
    Report "Copy the full results folder $folder"
}
if (!$ok) { exit 1 }
