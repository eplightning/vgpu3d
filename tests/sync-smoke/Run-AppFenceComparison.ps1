param([switch]$CompareStatusSampling, [switch]$CompareMarkerPolicy, [switch]$CompareStatusReads,
      [switch]$CompareWaitTimers)

$ErrorActionPreference = 'Stop'
$driverVersion = if ($CompareWaitTimers) {
    '1.0.26335.2445'
} elseif ($CompareStatusReads) {
    '1.0.26335.2444'
} elseif ($CompareMarkerPolicy) {
    '1.0.26335.2443'
} elseif ($CompareStatusSampling) {
    '1.0.26335.2442'
} else {
    '1.0.26335.2441'
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $driverVersion
} | Select-Object -First 1
if (!$adapter -or $adapter.ConfigManagerErrorCode -ne 0) {
    throw "Expected a healthy VirtIO GPU adapter on driver $driverVersion."
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-app-fence-comparison-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$status = 0
$hz = 120
$measureSeconds = 4
$invariant = [Globalization.CultureInfo]::InvariantCulture

function Report($line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Run-Workload($arch, $api, $mode) {
    $verify = $mode -like 'verify*'
    $sample = $mode -in 'verify-samples','events-samples'
    $policy = if ($CompareWaitTimers -or $CompareStatusReads -or $mode -like '*-wsi') { 'wsi' } elseif ($mode -like '*-client') { 'client' } else { 'both' }
    $batched = $CompareWaitTimers -or $mode -like '*-batched'
    $reuseTimer = $mode -like '*-reuse'
    $seconds = if ($verify) { 2 } else { $measureSeconds }
    $runtime = Join-Path $PSScriptRoot $arch
    $working = Join-Path $folder "$arch-$api"
    if (!(Test-Path -LiteralPath $working)) { New-Item -ItemType Directory -Path $working | Out-Null }
    $out = Join-Path $working "$mode.out.txt"
    $err = Join-Path $working "$mode.err.txt"

    switch ($api) {
        'grouped' {
            $exe = Join-Path $runtime "Check-RingFence-$arch.exe"
            $arguments = '--grouped-fence-waits'
        }
        'vulkan' {
            $exe = Join-Path $runtime 'tearcheckvk.exe'
            $arguments = "$seconds 24 0 0 0 $hz"
        }
        'dxvk' {
            $exe = Join-Path $runtime 'tearcheck.exe'
            $dll = if ($arch -eq 'x64') { 'dxvk_d3d11.dll' } else { 'dxvk32_d3d11.dll' }
            $arguments = '{0} 80 0 3 0 0 {1} "{2}"' -f $seconds, $hz, (Join-Path $runtime $dll)
        }
        'vkd3d' {
            $exe = Join-Path $runtime 'tearcheck12.exe'
            $arguments = "$seconds 80 0 3 0 $hz"
        }
    }

    $env:MESA_LOG_LEVEL = if ($verify) { 'debug' } else { 'error' }
    Remove-Item Env:VN_VGPU_TEST_QUEUE_TIMELINE, Env:VN_VGPU_TEST_QUEUE_HOST_EVENT,
        Env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK, Env:VN_VGPU_TEST_QUEUE_MULTI_WAIT,
        Env:VN_VGPU_TEST_QUEUE_TIMELINE_SAMPLES, Env:VN_VGPU_TEST_QUEUE_MARKER_POLICY,
        Env:VN_VGPU_TEST_QUEUE_BATCH_STATUS, Env:VN_VGPU_TEST_QUEUE_REUSE_TIMER,
        Env:VN_VGPU_TEST_QUEUE_TIMER_STATS -ErrorAction SilentlyContinue
    if ($mode -ne 'poll') {
        $env:VN_VGPU_TEST_QUEUE_TIMELINE = '1'
        $env:VN_VGPU_TEST_QUEUE_HOST_EVENT = '1'
        $env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK = '1'
        $env:VN_VGPU_TEST_QUEUE_MULTI_WAIT = '1'
        if ($sample) { $env:VN_VGPU_TEST_QUEUE_TIMELINE_SAMPLES = '1' }
        if ($CompareMarkerPolicy -or $CompareStatusReads -or $CompareWaitTimers) { $env:VN_VGPU_TEST_QUEUE_MARKER_POLICY = $policy }
        if ($batched) { $env:VN_VGPU_TEST_QUEUE_BATCH_STATUS = '1' }
        if ($reuseTimer) { $env:VN_VGPU_TEST_QUEUE_REUSE_TIMER = '1' }
        if ($CompareWaitTimers -and $verify) { $env:VN_VGPU_TEST_QUEUE_TIMER_STATS = '1' }
    }

    Write-Host "Running $arch $api $mode"
    $options = @{
        FilePath = $exe
        ArgumentList = $arguments
        WorkingDirectory = $working
        RedirectStandardOutput = $out
        RedirectStandardError = $err
        NoNewWindow = $true
        PassThru = $true
    }
    $process = Start-Process @options
    try {
        $null = $process.Handle
        if (!$process.WaitForExit(18000)) {
            $process.Kill()
            $null = $process.WaitForExit(1000)
            throw 'The workload timed out.'
        }
        $output = [string](Get-Content -LiteralPath $out -Raw)
        $errors = [string](Get-Content -LiteralPath $err -Raw)
        if ($api -eq 'grouped') {
            $passed = [regex]::Matches($output, '(?m)^PASS: (4|72) fences across two queues')
            $active = [regex]::Matches($errors, '(?m)multi_event_waits=[1-9]\d*.*timer_arms=[1-9]\d*.*timer_cancels=0')
            if ($process.ExitCode -ne 0 -or $passed.Count -ne 2 -or $active.Count -lt 2) {
                throw "Grouped wait and finite timeout regression failed (exit=$($process.ExitCode))."
            }
            Report "$arch grouped wait, finite timeout, reset and thread exit passed."
            return
        }
        $metrics = [regex]::Match($output, '(?m)^Paced frames: count=(\d+) target_hz=(\d+) fps=([0-9.]+) cycles_per_frame=(\d+) missed=(\d+)')
        $backend = switch ($api) {
            'vulkan' { $output -match '(?m)^Vulkan device: .*Venus' }
            'dxvk' { $output -match '(?m)^DXVK D3D11 module: .*\\dxvk(?:32)?_d3d11\.dll' }
            'vkd3d' {
                $output -match '(?m)^vkd3d D3D12 module: .*\\vkd3d(?:32)?_d3d12core\.dll' -and
                $output -match '(?m)^\[PASS\] final D3D12 fence:'
            }
        }
        if ($process.ExitCode -ne 0 -or $output -match '(?im)\[FAIL\]|device lost' -or !$backend -or
            $output -notmatch '(?m)^Venus ICD module: .*DriverStore.*vulkan_virtio(?:32)?\.dll' -or !$metrics.Success -or
            [int]$metrics.Groups[1].Value -ne $seconds * $hz) {
            throw "Invalid workload result (exit=$($process.ExitCode))."
        }
        if ($verify) {
            $counts = [regex]::Matches($errors, '(?m)^.*Vulkan queue timeline:.* issued=(\d+).* sampled=(\d+).* recheck_waits=(\d+).* event_wakes=(\d+)')
            $issued = 0
            $sampled = 0
            $waits = 0
            $wakes = 0
            foreach ($line in $counts) {
                $issued += [int]$line.Groups[1].Value
                $sampled += [int]$line.Groups[2].Value
                $waits += [int]$line.Groups[3].Value
                $wakes += [int]$line.Groups[4].Value
            }
            Report "$arch $api $mode diagnostic issued=$issued sampled=$sampled recheck_waits=$waits event_wakes=$wakes"
            if ($CompareStatusSampling -and
                ($issued -eq 0 -or $waits -eq 0 -or ($sample -and $sampled -eq 0) -or (!$sample -and $sampled -ne 0))) {
                throw 'The diagnostic run did not exercise the requested sampling mode.'
            }
            if ($CompareMarkerPolicy -or $CompareStatusReads -or $CompareWaitTimers) {
                $sources = [regex]::Matches($errors, ' client_markers=(\d+) wsi_markers=(\d+)')
                $client = 0
                $wsi = 0
                foreach ($source in $sources) {
                    $client += [int]$source.Groups[1].Value
                    $wsi += [int]$source.Groups[2].Value
                }
                Report "$arch $api $mode client_markers=$client wsi_markers=$wsi"
                if ($client + $wsi -ne $issued -or
                    ($policy -eq 'both' -and ($client -eq 0 -or $wsi -eq 0)) -or
                    ($policy -eq 'client' -and ($client -eq 0 -or $wsi -ne 0)) -or
                    ($policy -eq 'wsi' -and ($wsi -eq 0 -or $client -ne 0))) {
                    throw 'The diagnostic run did not exercise the requested marker policy.'
                }
            }
            if ($CompareStatusReads) {
                $reads = 0
                foreach ($line in [regex]::Matches($errors, ' submit_status_reads=(\d+)')) {
                    $reads += [int]$line.Groups[1].Value
                }
                Report "$arch $api $mode submission_status_reads=$reads"
                if ($wsi -lt $seconds * $hz -or $waits -eq 0 -or $wakes -eq 0 -or $reads -eq 0 -or
                    ($batched -and $reads -ge $wsi / 2) -or (!$batched -and $reads -lt $wsi)) {
                    throw 'The diagnostic run did not exercise the requested submission status policy.'
                }
            }
            if ($CompareWaitTimers) {
                $arms = 0
                $reuses = 0
                $cancels = 0
                foreach ($line in [regex]::Matches($errors, ' timer_arms=(\d+) timer_reuses=(\d+) timer_cancels=(\d+)')) {
                    $arms += [int]$line.Groups[1].Value
                    $reuses += [int]$line.Groups[2].Value
                    $cancels += [int]$line.Groups[3].Value
                }
                Report "$arch $api $mode timer_arms=$arms timer_reuses=$reuses timer_cancels=$cancels"
                if ($arms -eq 0 -or $wakes -eq 0 -or
                    ($reuseTimer -and $cancels -ne 0) -or (!$reuseTimer -and $cancels -eq 0)) {
                    throw 'The diagnostic run did not exercise the requested wait timer policy.'
                }
            }
        } elseif ($errors -match '(?m)^.*Vulkan queue timeline:') {
            throw 'Timeline logging was enabled during timing.'
        }
        [pscustomobject]@{
            Fps = [double]::Parse($metrics.Groups[3].Value, $invariant)
            Cycles = [uint64]$metrics.Groups[4].Value
        }
    } finally {
        if (!$process.HasExited) {
            $process.Kill()
            $null = $process.WaitForExit(1000)
        }
        Report "[$arch $api $mode]"
        foreach ($log in $out,$err) {
            if (Test-Path -LiteralPath $log) {
                Get-Content -LiteralPath $log | Add-Content -LiteralPath $summary -Encoding UTF8
            }
        }
        $process.Dispose()
    }
}

Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES,
    Env:VN_DEBUG, Env:VN_PERF, Env:VN_VGPU_TRACE_SUBMIT, Env:VN_VGPU_TEST_EVENT_FENCE_WAIT,
    Env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD, Env:VN_VGPU_TEST_DEFERRED_FENCE_WAKE,
    Env:VN_VGPU_TEST_DEFERRED_FENCE_COALESCE, Env:VGPU_D3D12_SCHEDULER_WAIT,
    Env:VGPU_D3D12_SCHEDULER_TIMING, Env:VKD3D_CONFIG, Env:DXVK_HUD, Env:DXVK_FRAME_RATE,
    Env:MESA_LOG_FILE, Env:MESA_LOG_FILE_AUTO -ErrorAction SilentlyContinue
$env:MESA_LOG = 'file'
$env:DXVK_LOG_LEVEL = 'none'
$env:VKD3D_DEBUG = 'none'
function Report-Pair($arch, $api, $results, $reference, $candidate) {
    $before = $results[$reference]
    $after = $results[$candidate]
    if (!$before -or !$after) { return }
    if ($before.Fps -lt $hz * 0.97 -or $after.Fps -lt $hz * 0.97 -or
        [math]::Abs($before.Fps - $after.Fps) -gt $hz * 0.02) {
        Report ("INCONCLUSIVE {0} {1} unmatched rates ({2}={3:F2} {4}={5:F2})" -f
            $arch,$api,$reference,$before.Fps,$candidate,$after.Fps)
        return
    }
    Report ("{0} {1} matched fps {2}={3:F2} {4}={5:F2}, process cycles/frame {2}={6} {4}={7} change={8:+0.0;-0.0;0.0}%" -f
        $arch,$api,$reference,$before.Fps,$candidate,$after.Fps,$before.Cycles,$after.Cycles,
        (100.0 * ($after.Cycles / $before.Cycles - 1)))
}

Report "Results in $folder. Leave the test windows visible."
foreach ($arch in 'x64','x86') {
    foreach ($api in 'vulkan','dxvk','vkd3d') {
        $results = @{}
        $modes = if ($CompareWaitTimers) {
            if ($api -eq 'vkd3d') { 'poll' }
            elseif ($arch -eq 'x64') {
                'verify-reset','verify-reuse','poll','events-reset','events-reuse'
            } else {
                'verify-reset','verify-reuse','events-reuse','events-reset','poll'
            }
        } elseif ($CompareStatusReads) {
            if ($api -eq 'vkd3d') { 'poll' }
            elseif ($arch -eq 'x64') {
                'verify-eager','verify-batched','poll','events-eager','events-batched'
            } else {
                'verify-eager','verify-batched','events-batched','events-eager','poll'
            }
        } elseif ($CompareMarkerPolicy) {
            if ($api -eq 'vkd3d') { 'poll' }
            elseif ($arch -eq 'x64') {
                'verify-both','verify-client','verify-wsi','poll','events-both','events-client','events-wsi'
            } else {
                'verify-both','verify-client','verify-wsi','events-wsi','events-client','events-both','poll'
            }
        } elseif ($CompareStatusSampling) {
            if ($api -eq 'vkd3d') { 'poll' }
            elseif ($arch -eq 'x64') {
                'verify-samples','verify-no-samples','poll','events-samples','events-no-samples'
            } else {
                'verify-samples','verify-no-samples','events-no-samples','events-samples','poll'
            }
        } elseif ($arch -eq 'x64') {
            'verify','poll','events'
        } else {
            'verify','events','poll'
        }
        foreach ($mode in $modes) {
            try {
                $results[$mode] = Run-Workload $arch $api $mode
            } catch {
                Report "FAIL $arch $api $mode ($($_.Exception.Message))"
                $status = 1
            }
        }
        if ($CompareWaitTimers) {
            Report-Pair $arch $api $results 'poll' 'events-reuse'
            Report-Pair $arch $api $results 'events-reset' 'events-reuse'
        } elseif ($CompareStatusReads) {
            Report-Pair $arch $api $results 'poll' 'events-batched'
            Report-Pair $arch $api $results 'events-eager' 'events-batched'
        } elseif ($CompareMarkerPolicy) {
            Report-Pair $arch $api $results 'poll' 'events-both'
            Report-Pair $arch $api $results 'poll' 'events-client'
            Report-Pair $arch $api $results 'poll' 'events-wsi'
        } elseif ($CompareStatusSampling) {
            Report-Pair $arch $api $results 'poll' 'events-no-samples'
            Report-Pair $arch $api $results 'events-samples' 'events-no-samples'
        } else {
            Report-Pair $arch $api $results 'poll' 'events'
        }
    }
    if ($CompareWaitTimers) {
        try {
            Run-Workload $arch 'grouped' 'verify-reuse'
        } catch {
            Report "FAIL $arch grouped wait ($($_.Exception.Message))"
            $status = 1
        }
    }
}
Report "AppFenceComparisonExitCode=$status"
Report "Summary saved to $summary"
exit $status
