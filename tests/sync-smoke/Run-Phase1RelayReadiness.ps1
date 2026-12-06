$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this batch normally. Approve elevation for the adapter restart when prompted.'
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2446' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2446.' }
Get-ChildItem Env: | Where-Object {
    $_.Name -like 'VN_VGPU_TEST_*' -or
    $_.Name -in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_D3D12_SCHEDULER_WAIT',
                'VGPU_D3D12_ASYNC_PRESENT_COPY','VGPU_D3D12_DRAIN_FENCE_RELAY'
} | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'
$env:MESA_LOG_LEVEL = 'error'

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase1-relay-readiness-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$invariant = [Globalization.CultureInfo]::InvariantCulture
$hz = 120
$seconds = 4

function Report([string]$text) {
    Write-Host $text
    Add-Content -LiteralPath $summary -Value $text -Encoding UTF8
}

function Measure-Run([string]$arch, [int]$run, [string]$mode) {
    $case = "$arch-$run-$mode"
    $directory = Join-Path $folder $case
    $null = New-Item -ItemType Directory -Path $directory
    $out = Join-Path $directory 'stdout.txt'
    $err = Join-Path $directory 'stderr.txt'
    $env:VGPU_D3D12_DRAIN_FENCE_RELAY = if ($mode -eq 'relay') { '1' } else { '0' }
    $activation = if ($mode -eq 'relay') { 'first inner drain fence relayed' } else { 'first direct GPU fence queued' }
    $options = @{
        FilePath = Join-Path $PSScriptRoot "$arch\tearcheck12.exe"
        ArgumentList = "$seconds 80 0 3 0 $hz"
        WorkingDirectory = $directory
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    $process = Start-Process @options
    try {
        $null = $process.Handle
        if (!$process.WaitForExit(18000)) { throw "$case timed out." }
        $exitCode = $process.ExitCode
    } finally {
        if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
        $process.Dispose()
        foreach ($file in $out,$err) {
            Add-Content -LiteralPath $summary -Value "[$case/$(Split-Path -Leaf $file)]" -Encoding UTF8
            Get-Content -LiteralPath $file | Add-Content -LiteralPath $summary -Encoding UTF8
        }
    }

    $output = [string](Get-Content -LiteralPath $out -Raw)
    $errors = [string](Get-Content -LiteralPath $err -Raw)
    $stats = [regex]::Match($output, '(?m)^Paced frames: count=(\d+) target_hz=(\d+) fps=([0-9.]+) cycles_per_frame=(\d+) missed=(\d+)')
    $active = [regex]::Match($output, '(?m)^Active frame time: .*p99=([0-9.]+)')
    if ($exitCode -ne 0 -or !$stats.Success -or !$active.Success -or
        $errors -notmatch "(?m)^Triton scheduler wait: $activation" -or
        $output -notmatch '(?m)^\[PASS\] final D3D12 fence:') {
        throw "$case did not produce valid fence and timing results."
    }
    if ($mode -eq 'relay' -and $errors -notmatch '(?m)^Triton scheduler relay: queued=[1-9]\d* published=[1-9]\d* busy=\d+ failed=0\s*$') {
        throw "$case recorded a relay failure or missed its relay counters."
    }
    Report "$case $($stats.Value)"
    [pscustomobject]@{
        Frames = [int]$stats.Groups[1].Value
        Fps = [double]::Parse($stats.Groups[3].Value, $invariant)
        Cycles = [double]::Parse($stats.Groups[4].Value, $invariant)
        Missed = [int]$stats.Groups[5].Value
        ActiveP99 = [double]::Parse($active.Groups[1].Value, $invariant)
    }
}

Report "Display=$($adapter.CurrentHorizontalResolution)x$($adapter.CurrentVerticalResolution) at $($adapter.CurrentRefreshRate) Hz"
Report 'Keep the moving test windows visible. After timing, the batch will ask for elevation for one adapter restart.'
$status = 0
foreach ($arch in 'x64','x86') {
    $samples = @{ default = @(); relay = @() }
    $paired = $true
    foreach ($run in 1..5) {
        $order = if ($arch -eq 'x64') { 'default','relay' } else { 'relay','default' }
        foreach ($mode in $order) {
            try { $samples[$mode] += Measure-Run $arch $run $mode }
            catch { Report "FAIL ($_)"; $status = 1; $paired = $false }
        }
    }
    if (!$paired) { continue }
    for ($i = 0; $i -lt 5; $i++) {
        $d = $samples.default[$i]
        $r = $samples.relay[$i]
        if ($d.Frames -ne $hz * $seconds -or $r.Frames -ne $hz * $seconds -or
            [math]::Abs($d.Fps - $hz) -gt 2.4 -or [math]::Abs($r.Fps - $hz) -gt 2.4 -or
            [math]::Abs($d.Fps - $r.Fps) -gt 2.4) { $paired = $false }
    }
    if (!$paired) { Report "$arch comparison INCONCLUSIVE (frame rates did not match)."; $status = 1; continue }
    $defaultMean = ($samples.default.Cycles | Measure-Object -Average).Average
    $relayMean = ($samples.relay.Cycles | Measure-Object -Average).Average
    $defaultP99 = ($samples.default.ActiveP99 | Measure-Object -Average).Average
    $relayP99 = ($samples.relay.ActiveP99 | Measure-Object -Average).Average
    $squares = ($samples.default.Cycles | ForEach-Object { [math]::Pow($_ - $defaultMean, 2) } | Measure-Object -Sum).Sum
    $sd = [math]::Sqrt($squares / 4)
    Report ('{0} matched FPS: default cycles/frame={1:F0}, relay={2:F0}, change={3:+0.0;-0.0;0.0}%, default sample SD={4:F0}, mean active p99 default={5:F1} us relay={6:F1} us' -f
        $arch,$defaultMean,$relayMean,(100 * ($relayMean / $defaultMean - 1)),$sd,$defaultP99,$relayP99)
}

$recovery = Join-Path $folder 'recovery'
& (Join-Path $PSHOME 'powershell.exe') -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'Run-SchedulerRecovery.ps1') -DrainFenceRelay -ElevateRestartOnly -ResultDirectory $recovery
$recoveryExit = $LASTEXITCODE
Report "RecoveryExitCode=$recoveryExit"
$recoverySummary = Join-Path $recovery 'summary.txt'
if (Test-Path -LiteralPath $recoverySummary) {
    Get-Content -LiteralPath $recoverySummary | Add-Content -LiteralPath $summary -Encoding UTF8
}
if ($recoveryExit -ne 0) { $status = 1 }
Report "ValidationExitCode=$status"
Write-Host "Copy $summary to /shared."
exit $status
