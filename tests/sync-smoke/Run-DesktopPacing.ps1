param([string]$DriverVersion = '1.0.26335.2485')

$ErrorActionPreference = 'Stop'
$version = $DriverVersion
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $version -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-desktop-pacing-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}

$sessionId = (Get-Process -Id $PID).SessionId
$dwm = Get-CimInstance Win32_Process -Filter "Name='dwm.exe' AND SessionId=$sessionId" | Select-Object -First 1
if (!$dwm) { throw 'Could not find DWM in this desktop session.' }
$registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
$key = $null
try {
    $key = $registry.OpenSubKey('SOFTWARE\vgpu')
    $explicit = if ($key) { $key.GetValue('D3D11ExplicitFence', 0) } else { 0 }
    $history = if ($key) { $key.GetValue('D3D11ResolveHistory', 0) } else { 0 }
} finally {
    if ($key) { $key.Dispose() }
    $registry.Dispose()
}
Report "DriverVersion=$version RefreshRate=$($adapter.CurrentRefreshRate) DwmPid=$($dwm.ProcessId) ExplicitRegistry=$explicit HistoryRegistry=$history QpcFrequency=$([Diagnostics.Stopwatch]::Frequency)"
Report "Results in $folder"
Report 'Keep each test window visible in the same conditions. The two samples start automatically after the capture prompt.'

foreach ($name in 'VGPU_TEARCHECK_COUNTS_ONLY','VGPU_TEARCHECK_FLUSHES','VGPU_TEARCHECK_IDLE_SHARED',
    'VGPU_D3D11_RESOLVE_ORDER','VGPU_D3D11_SEPARATE_WAIT_CONTEXT','VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
$env:VGPU_D3D11_EXPLICIT_FENCE = '1'
$env:VGPU_D3D11_RESOLVE_HISTORY = '1'
$env:VGPU_D3D11_SHARED_ORDER = '1'
$env:VGPU_TEARCHECK_NO_CAPTURE = '1'
$env:VGPU_TEARCHECK_BUFFER_SIZE = '960x540'
$csv = Join-Path $folder 'presents.csv'
$ticks = Join-Path $folder 'vsync.csv'
$recorder = $app = $probe = $null
try {
    $argsLine = '--process_name dwm.exe --process_name tearcheck.exe --timed 40 --terminate_after_timed --v1_metrics --qpc_time --no_console_stats --session_name VgpuDesktopPacing-{0} --output_file "{1}"' -f $PID,$csv
    $recorder = Start-Process -FilePath (Join-Path $PSScriptRoot 'PresentMon.exe') -ArgumentList $argsLine -Verb RunAs -WindowStyle Hidden -PassThru
    $null = $recorder.Handle
    $probeArgs = @{
        FilePath = Join-Path $PSScriptRoot 'Read-SyncTiming.exe'
        ArgumentList = '--vsync-samples 37'
        NoNewWindow = $true
        RedirectStandardOutput = $ticks
        RedirectStandardError = Join-Path $folder 'vsync.err.txt'
        PassThru = $true
    }
    $probe = Start-Process @probeArgs
    $null = $probe.Handle
    Start-Sleep -Milliseconds 750
    foreach ($mode in 'sync','waitable') {
        $env:VGPU_TEARCHECK_WAITABLE = if ($mode -eq 'waitable') { '1' } else { '0' }
        $out = Join-Path $folder "$mode.out.txt"
        $appArgs = @{
            FilePath = Join-Path $PSScriptRoot 'tearcheck.exe'
            ArgumentList = '15 1 1 3 0 0'
            WorkingDirectory = $folder
            NoNewWindow = $true
            RedirectStandardOutput = $out
            RedirectStandardError = Join-Path $folder "$mode.err.txt"
            PassThru = $true
        }
        $app = Start-Process @appArgs
        $null = $app.Handle
        Report "Mode=$mode AppPid=$($app.Id) StartQpc=$([Diagnostics.Stopwatch]::GetTimestamp())"
        if (!$app.WaitForExit(22000)) { throw "$mode test did not finish." }
        Report "Mode=$mode Exit=$($app.ExitCode) EndQpc=$([Diagnostics.Stopwatch]::GetTimestamp())"
        foreach ($line in Get-Content -LiteralPath $out) { Report $line }
        $app.Dispose()
        $app = $null
    }
    if (!$probe.WaitForExit(15000) -or $probe.ExitCode -ne 0) { throw 'The vblank probe did not finish.' }
    if (!$recorder.WaitForExit(15000) -or $recorder.ExitCode -ne 0 -or !(Test-Path -LiteralPath $csv)) {
        throw 'PresentMon did not complete or did not produce a CSV.'
    }
    $samples = @(Import-Csv -LiteralPath $ticks)
    if ($samples.Count -lt 2) { throw 'The vblank probe recorded too few ticks.' }
    $first = $samples[0]
    $last = $samples[-1]
    $elapsed = [double]$last.vsync_100ns - [double]$first.vsync_100ns
    $sequence = [double]$last.sequence - [double]$first.sequence
    if ($elapsed -lt 100000000 -or $sequence -le 0) { throw 'The vblank probe covered less than ten seconds.' }
    $periods = @($samples.period_100ns | Sort-Object -Unique) -join ','
    $missed = [double]$last.missed_deadlines - [double]$first.missed_deadlines
    Report "VsyncSamples=$($samples.Count) SequenceDelta=$sequence ElapsedSeconds=$($elapsed / 10000000) NominalPeriod100ns=$periods MeanReportedPeriodMs=$($elapsed / $sequence / 10000) MissedDeadlineDelta=$missed MeanPeriodIncludingMissesMs=$($elapsed / ($sequence + $missed) / 10000)"
    Report 'CaptureComplete=True'
} catch {
    Report "FAIL $($_.Exception.Message)"
    exit 1
} finally {
    foreach ($process in $app,$probe,$recorder) {
        if ($process) {
            if (!$process.HasExited) {
                try { $process.Kill() } catch { Report "Could not stop PID $($process.Id)" }
            }
            $process.Dispose()
        }
    }
    Write-Host "Copy the entire $folder folder to /shared."
}
