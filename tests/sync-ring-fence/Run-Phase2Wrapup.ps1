param([switch]$GameSession, [switch]$GameOnly, [string]$DriverVersion = '1.0.26335.2445')

$ErrorActionPreference = 'Stop'
if ($GameOnly) { $GameSession = $true }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $DriverVersion -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $DriverVersion." }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase2-wrapup-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$line) {
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
    Write-Host $line
}

function Set-ProbeMode([bool]$events, [bool]$diagnostic = $false) {
    $overrides = 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES',
        'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_SCHEDULER_TIMING',
        'VGPU_PHASE2_HOL_BASELINE','VGPU_PHASE2_HOL_DESKTOP','MESA_LOG_FILE','MESA_LOG_FILE_AUTO'
    Get-ChildItem Env: | Where-Object { $_.Name -like 'VN_VGPU_TEST_*' -or $_.Name -in $overrides } |
        ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
    $env:MESA_LOG = 'file'
    $env:MESA_LOG_LEVEL = if ($diagnostic) { 'debug' } else { 'error' }
    if ($events) {
        $env:VN_VGPU_TEST_QUEUE_TIMELINE = '1'
        $env:VN_VGPU_TEST_QUEUE_HOST_EVENT = '1'
        $env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK = '1'
        $env:VN_VGPU_TEST_QUEUE_MULTI_WAIT = '1'
        $env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD = '1'
    }
}

function Start-Case([string]$name, [string]$program, [string]$arguments) {
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $options = @{
        FilePath = Join-Path $PSScriptRoot $program
        ArgumentList = $arguments
        WorkingDirectory = $directory
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = Join-Path $directory 'probe.out.txt'
        RedirectStandardError = Join-Path $directory 'probe.err.txt'
    }
    Start-Process @options
}

function Run-Probe([string]$name, [string]$arch, [string]$arguments, [switch]$AppendLogs) {
    $process = Start-Case $name "Check-RingFence-$arch.exe" $arguments
    $directory = Join-Path $folder $name
    $exitCode = -1
    try {
        $null = $process.Handle
        if ($process.WaitForExit(30000)) { $exitCode = $process.ExitCode }
    } finally {
        if (!$process.HasExited) {
            $process.Kill()
            $null = $process.WaitForExit(2000)
        }
        $process.Dispose()
    }
    $output = Join-Path $directory 'probe.out.txt'
    Report "$name exit=$exitCode"
    if ($AppendLogs -or $exitCode -ne 0) {
        foreach ($log in 'probe.out.txt','probe.err.txt','child.out.txt','child.err.txt') {
            $path = Join-Path $directory $log
            if (Test-Path -LiteralPath $path) {
                Add-Content -LiteralPath $summary -Value "[$name/$log]" -Encoding UTF8
                Get-Content -LiteralPath $path | Add-Content -LiteralPath $summary -Encoding UTF8
            }
        }
    }
    [pscustomobject]@{ Exit = $exitCode; Output = $output; Directory = $directory }
}

function Measure-Profile([string]$name, [string]$arch, [string]$mode, [string]$profile, [switch]$Verify) {
    Set-ProbeMode ($mode -eq 'event') $Verify.IsPresent
    $result = Run-Probe $name $arch "--ordinary-fence-gate $profile" -AppendLogs:$Verify
    if ($result.Exit -ne 0) { throw "$name failed." }
    $stats = @(Get-Content -LiteralPath $result.Output | Where-Object { $_ -like 'Gate profile=*' })
    if ($stats.Count -ne 1 -or $stats[0] -notmatch 'frames=(\d+) fps=([\d.]+) cycles_per_s=([\d.]+)') {
        throw "$name did not return gate timings."
    }
    $sample = [pscustomobject]@{ Frames = [int]$Matches[1]; Fps = [double]$Matches[2]; Cycles = [double]$Matches[3] }
    Report "$name $($stats[0])"
    if ($Verify -and $mode -eq 'event') {
        $log = Join-Path $result.Directory 'probe.err.txt'
        if (!(Select-String -LiteralPath $log -Pattern 'issued=[1-9]\d* .*event_wakes=[1-9]\d* .*wsi_markers=0' -Quiet)) {
            throw "$name did not prove use of the ordinary fence event path."
        }
    }
    $sample
}

function Compare-Gate($arch, $poll, $eventSamples) {
    $pollMean = ($poll.Cycles | Measure-Object -Average).Average
    $eventMean = ($eventSamples.Cycles | Measure-Object -Average).Average
    $squares = $poll.Cycles | ForEach-Object { [math]::Pow($_ - $pollMean, 2) } | Measure-Object -Sum
    $sigma = [math]::Sqrt($squares.Sum / ($poll.Count - 1))
    $allowance = [math]::Max(0.05 * $pollMean, $sigma)
    $matched = @($poll + $eventSamples | Where-Object { $_.Frames -ne 240 -or [math]::Abs($_.Fps - 120) -gt 2.4 }).Count -eq 0
    for ($i = 0; $i -lt $poll.Count; $i++) {
        if ([math]::Abs($eventSamples[$i].Fps - $poll[$i].Fps) -gt 2.4) { $matched = $false }
    }
    $verdict = if (!$matched) { 'INCONCLUSIVE_FPS' } elseif ($eventMean -le ($pollMean + $allowance)) { 'PASS' } else { 'FAIL' }
    Report ('{0} CPU gate={1} poll_mean_cycles/s={2:F0} poll_sample_sd={3:F0} event_mean_cycles/s={4:F0} change={5:+0.0;-0.0;0.0}% allowance={6:F1}%' -f
        $arch, $verdict, $pollMean, $sigma, $eventMean, (100 * ($eventMean / $pollMean - 1)), (100 * $allowance / $pollMean))
    $verdict
}

$graphics = Get-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers' -ErrorAction SilentlyContinue
Report "TdrDebugMode=$($graphics.TdrDebugMode) EnablePreemption=$($graphics.EnablePreemption)"
Report 'Probe is headless and uses the installed Venus ICD. No adapter restart is performed.'
$failed = $false
if (!$GameOnly) {
    Report 'CPU gate uses cycles per second, at 120 FPS within 2%. Allowance is the larger of 5% and one polling sample standard deviation.'
    foreach ($arch in 'x64','x86') {
        try {
            $verified = $true
            try { $null = Measure-Profile "$arch-verify" $arch 'event' 'paced' -Verify }
            catch { Report "$arch event path verification failed: $_"; $verified = $false }
            $poll = @()
            $eventSamples = @()
            $order = if ($arch -eq 'x64') { 'poll','event' } else { 'event','poll' }
            foreach ($run in 1..5) {
                foreach ($mode in $order) {
                    $sample = Measure-Profile "$arch-paced-$run-$mode" $arch $mode 'paced'
                    if ($mode -eq 'poll') { $poll += $sample } else { $eventSamples += $sample }
                }
            }
            if ((Compare-Gate $arch $poll $eventSamples) -ne 'PASS' -or !$verified) { $failed = $true }
        } catch {
            Report "$arch CPU gate INCONCLUSIVE: $_"
            $failed = $true
        }
        Set-ProbeMode $true $true
        foreach ($test in 'grouped-fence-waits','ordinary-wait-before-signal') {
            $result = Run-Probe "$arch-$test" $arch "--$test" -AppendLogs
            if ($result.Exit -ne 0) { $failed = $true }
        }
        Set-ProbeMode $false
        $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
        $result = Run-Probe "$arch-d3d12-forward-progress" $arch '--d3d12-forward-progress' -AppendLogs
        if ($result.Exit -ne 0) { $failed = $true }
        foreach ($profile in 'idle','transfer') {
            foreach ($mode in 'poll','event') {
                try { $null = Measure-Profile "$arch-$profile-$mode" $arch $mode $profile }
                catch { Report "Supporting sample failed: $_" }
            }
        }
    }
} else {
    Report 'Reusing the earlier CPU gate. Running the game stages only.'
}

if ($GameSession) {
    $null = Read-Host 'Start a game in a window, press Enter here, then bring the game back to the foreground'
}
Report "GameSession=$GameSession"
Report 'Supporting measurements use main-thread context switches/s as a scheduling proxy, not a count of system wakeups.'
foreach ($arch in 'x64','x86') {
    Set-ProbeMode $false
    $load = Start-Case "$arch-cpu-load" 'Check-RingFence-x64.exe' '--cpu-background 30'
    try {
        Start-Sleep -Milliseconds 500
        foreach ($mode in 'poll','event') {
            if ($load.HasExited) { throw 'Background CPU load exited before the comparison finished.' }
            $null = Measure-Profile "$arch-oversubscribed-$mode" $arch $mode 'paced'
        }
    } catch {
        Report "Supporting oversubscription sample failed: $_"
    } finally {
        if (!$load.HasExited) { $load.Kill(); $null = $load.WaitForExit(1000) }
        $load.Dispose()
    }

    foreach ($mode in 'baseline','held') {
        Set-ProbeMode $false
        $env:VGPU_PHASE2_HOL_DESKTOP = '1'
        if ($mode -eq 'baseline') { $env:VGPU_PHASE2_HOL_BASELINE = '1' }
        $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
        $workload = $null
        try {
            if (!$GameSession) {
                $workload = Start-Case "$arch-desktop-$mode" 'tearcheck12.exe' '10 80 0 3 0 120'
                Start-Sleep -Milliseconds 800
            }
            $result = Run-Probe "$arch-cross-process-$mode" $arch '--marker-process' -AppendLogs
            $childLog = Join-Path $result.Directory 'child.err.txt'
            if ($result.Exit -ne 0 -or !(Test-Path -LiteralPath $childLog) -or
                !(Select-String -LiteralPath $childLog -Pattern 'first direct GPU fence queued' -Quiet)) {
                Report "$arch $mode Phase 1 cross-process check INCONCLUSIVE."
                $failed = $true
            }
            if ($workload) {
                if ($workload.HasExited) {
                    Report "$arch $mode synthetic desktop workload exited during the observation."
                    $failed = $true
                }
                if (!$workload.WaitForExit(12000) -or $workload.ExitCode -ne 0) {
                    Report "$arch $mode synthetic desktop workload did not complete cleanly."
                    $failed = $true
                }
            }
        } catch {
            Report "$arch $mode cross-process check failed: $_"
            $failed = $true
        } finally {
            if ($workload) {
                if (!$workload.HasExited) { $workload.Kill(); $null = $workload.WaitForExit(1000) }
                $workload.Dispose()
            }
        }
    }
}
Report "ValidationExitCode=$([int]$failed)"
Report 'Copy this file to /shared'
Report $summary
if ($failed) { exit 1 }
