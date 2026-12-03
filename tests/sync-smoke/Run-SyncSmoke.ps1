param([switch]$SchedulerPair, [switch]$CommanderCheck, [switch]$Phase1Compare, [switch]$Phase1Present)

$ErrorActionPreference = 'Stop'

$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*'
} | Select-Object -First 1
if (!$driver) { throw 'Run this on the Windows VM with the VirtIO GPU attached.' }
if ($SchedulerPair -and ($driver.DriverVersion -ne '1.0.26335.2404' -or $driver.ConfigManagerErrorCode -ne 0)) {
    throw 'Expected a working VirtIO GPU driver 1.0.26335.2404.'
}

if ($CommanderCheck -and ($driver.DriverVersion -ne '1.0.26335.2407' -or $driver.ConfigManagerErrorCode -ne 0)) {
    throw 'Expected a working VirtIO GPU driver 1.0.26335.2407.'
}
if ($Phase1Compare -and ($driver.DriverVersion -ne '1.0.26335.2408' -or $driver.ConfigManagerErrorCode -ne 0)) {
    throw 'Expected a working VirtIO GPU driver 1.0.26335.2408.'
}
if ($Phase1Present -and ($driver.DriverVersion -ne '1.0.26335.2410' -or $driver.ConfigManagerErrorCode -ne 0)) {
    throw 'Expected a working VirtIO GPU driver 1.0.26335.2410.'
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-sync-smoke-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
@(
    "Driver=$($driver.Name)"
    "DriverVersion=$($driver.DriverVersion)"
    "Display=$($driver.CurrentHorizontalResolution)x$($driver.CurrentVerticalResolution) at $($driver.CurrentRefreshRate) Hz"
) | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Results in $folder. Keep the test windows visible."

function Read-SyncTiming {
    $rows = & (Join-Path $PSScriptRoot 'Read-SyncTiming.exe')
    if ($LASTEXITCODE -ne 0 -or @($rows).Count -ne 2) {
        throw 'Could not read the driver sync counters.'
    }
    $rows | ConvertFrom-Csv
}

function Report-SyncTiming($before, $after) {
    $ringCount = [long]$after.ring_count - [long]$before.ring_count
    $ringTicks = [long]$after.ring_ticks - [long]$before.ring_ticks
    $bltCount = [long]$after.blt_count - [long]$before.blt_count
    $bltTicks = [long]$after.blt_ticks - [long]$before.blt_ticks
    $frequency = [long]$after.frequency
    $ringMean = if ($ringCount) { 1000.0 * $ringTicks / $ringCount / $frequency } else { 0.0 }
    $bltMean = if ($bltCount) { 1000.0 * $bltTicks / $bltCount / $frequency } else { 0.0 }
    $slowRing = [long]$after.slow_ring - [long]$before.slow_ring
    $ringWithBlt = [long]$after.ring_with_blt - [long]$before.ring_with_blt
    $slowRingWithoutBlt = [long]$after.slow_ring_without_blt - [long]$before.slow_ring_without_blt
    $slowBlt = [long]$after.slow_blt - [long]$before.slow_blt
    $bltParked = [long]$after.blt_parked - [long]$before.blt_parked
    ('  KMD ring replies={0} mean_ms={1:F3} slow={2} overlapping_blt={3} slow_without_blt={4}' -f
        $ringCount, $ringMean, $slowRing, $ringWithBlt, $slowRingWithoutBlt) | Add-Content -LiteralPath $summary
    if ($ringCount) {
        $publishTicks = [long]$after.ring_publish_ticks - [long]$before.ring_publish_ticks
        $irqSamples = [long]$after.ring_irq_samples - [long]$before.ring_irq_samples
        $irqTicks = [long]$after.ring_irq_to_reply_ticks - [long]$before.ring_irq_to_reply_ticks
        $publishMean = 1e6 * $publishTicks / $ringCount / $frequency
        $irqMean = if ($irqSamples) { 1e6 * $irqTicks / $irqSamples / $frequency } else { 0.0 }
        ('  KMD ring submit_to_publish_us={0:F1} last_irq_to_callback_us={1:F1} irq_samples={2}/{3}' -f
            $publishMean, $irqMean, $irqSamples, $ringCount) | Add-Content -LiteralPath $summary
    }
    ('  KMD deferred blts={0} mean_ms={1:F3} slow={2} parked={3}' -f
        $bltCount, $bltMean, $slowBlt, $bltParked) | Add-Content -LiteralPath $summary
}

function Run-Sample($name, $exe, $arguments, $seconds, $kind) {
    $caseDir = Join-Path $folder $name
    New-Item -ItemType Directory -Path $caseDir | Out-Null
    $stdout = Join-Path $caseDir 'stdout.txt'
    $stderr = Join-Path $caseDir 'stderr.txt'
    Write-Host "Running $name"
    $elapsed = [System.Diagnostics.Stopwatch]::StartNew()
    $relay = if ($name -like '*-threadpool') { 'threadpool' } elseif ($name -like '*-worker') { 'worker' } elseif ($name -like '*-native') { 'native' }
    $scheduler = $null -ne $relay
    $before = $null
    try {
        if ($CommanderCheck) { $before = Read-SyncTiming }
        $options = @{
            FilePath = $exe
            ArgumentList = $arguments
            WorkingDirectory = $caseDir
            PassThru = $true
            RedirectStandardOutput = $stdout
            RedirectStandardError = $stderr
        }
        $process = Start-Process @options
        $null = $process.Handle
        if (!$process.WaitForExit($seconds * 1000)) {
            if (!$process.HasExited) { $process.Kill() }
            $null = $process.WaitForExit(2000)
            throw "timed out after $seconds seconds"
        }

        $stdoutText = [string](Get-Content -LiteralPath $stdout -Raw)
        $stderrText = [string](Get-Content -LiteralPath $stderr -Raw)
        $exitCode = $process.ExitCode
        $result = 'PASS'
        if ($kind -eq 'evr') {
            $frames = [regex]::Matches($stdoutText, '(?im)^EVR frame .*checksum ([a-f0-9]+)')
            $changes = @($frames | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)
            if ($exitCode -ne 0 -or $stdoutText -notmatch '(?im)^EVR startup sample completed: 0x00000000') {
                $result = 'FAIL'
            } elseif ($changes.Count -lt 2) {
                $result = 'INCONCLUSIVE (fewer than two distinct frame checksums)'
            }
        } else {
            $frames = [regex]::Match($stdoutText, '(?im)^frames (\d+)')
            $capture = [regex]::Match($stdoutText, '(?im)^captures (\d+): red (\d+), blue (\d+), mixed (\d+), mostly-other (\d+)')
            if (($null -eq $exitCode) -or ($exitCode -ne 0 -and $exitCode -ne 2) -or
                ($stdoutText + $stderrText) -match '(?im)^\[FAIL\](?! mixed-frame captures)|device lost|recreate failed' -or
                ($kind -eq 'd3d12' -and $stdoutText -notmatch '(?im)^\[PASS\] final D3D12 fence:')) {
                $result = 'FAIL'
            } elseif ($scheduler -and
                       $stderrText -match '(?m)^Triton scheduler wait: (WDDM signal failed|host marker and native fence did not complete)') {
                $result = 'FAIL'
            } elseif ($scheduler -and
                       ($stderrText -notmatch '(?m)^Triton scheduler wait: first host marker relayed' -or
                        $stderrText -notmatch ('(?m)^Triton scheduler timing: queued=.* relay=' + $relay + '\r?$'))) {
                $result = 'INCONCLUSIVE (scheduler fence path or timing summary missing)'
            } elseif ($Phase1Present -and $stderrText -notmatch '(?m)^Triton present timing:') {
                $result = 'INCONCLUSIVE (no D3D12 present-stage timing)'
            } elseif ($Phase1Present -and $scheduler -and
                      $stderrText -notmatch ('(?m)^Triton scheduler timing: present_batches=[1-9]\d* present_copy=' +
                                             $presentCopy + '\r?$')) {
                $result = 'INCONCLUSIVE (no present-copy batches in the requested mode)'
            } elseif ($relay -eq 'native' -and $stderrText -notmatch '(?m)^Triton scheduler timing: queued=.* native_signals=[1-9][0-9]* relay=native\r?$') {
                $result = 'INCONCLUSIVE (no native completion was relayed)'
            } elseif ($kind -eq 'vulkan' -and $stdoutText -notmatch '(?im)^Vulkan device: .*Venus') {
                $result = 'INCONCLUSIVE (Venus adapter not identified)'
            } elseif (!$frames.Success -or [int]$frames.Groups[1].Value -lt 8 -or
                      !$capture.Success -or [int]$capture.Groups[1].Value -lt 5) {
                $result = 'INCONCLUSIVE (insufficient frame or capture samples)'
            } elseif ([int]$capture.Groups[5].Value * 2 -gt [int]$capture.Groups[1].Value) {
                $result = 'INCONCLUSIVE (most captures lack the test colours)'
            } elseif ([int]$capture.Groups[4].Value -gt 0) {
                $result = 'MIXED'
            } elseif ([int]$capture.Groups[2].Value -le [int]$capture.Groups[5].Value -or
                      [int]$capture.Groups[3].Value -le [int]$capture.Groups[5].Value) {
                $result = 'INCONCLUSIVE (both test colours were not confirmed)'
            }
        }
        $line = "$name $result (exit=$exitCode, elapsed=$([math]::Round($elapsed.Elapsed.TotalSeconds, 1))s)"
    } catch {
        $result = 'FAIL'
        $line = "$name FAIL ($($_.Exception.Message))"
    }
    $line | Add-Content -LiteralPath $summary
    Write-Host $line
    if (Test-Path -LiteralPath $stdout) {
        Get-Content -LiteralPath $stdout | Where-Object {
            $_ -match '^frames |^captures |^Vulkan device:|^ExecuteCommandLists:|^Present:|^QueueSignal:|^BackBufferWait:|^vkWaitForFences:|^\[(PASS|FAIL)\]|^EVR (frame |startup sample completed:)'
        } | ForEach-Object { "  $_" } | Add-Content -LiteralPath $summary
    }
    if (($scheduler -or $Phase1Present) -and (Test-Path -LiteralPath $stderr)) {
        Get-Content -LiteralPath $stderr | Where-Object {
            $_ -match '^Triton scheduler (wait|timing):|^Triton present timing:'
        } | ForEach-Object { "  $_" } | Add-Content -LiteralPath $summary
    }
    if ($before) {
        try {
            $after = Read-SyncTiming
            Report-SyncTiming $before $after
            $samples = & (Join-Path $PSScriptRoot 'Read-SyncTiming.exe') --ring-samples
            if ($LASTEXITCODE -ne 0) { throw 'Could not read ring fence samples.' }
            $samples | Set-Content -LiteralPath (Join-Path $caseDir 'ring-samples.csv') -Encoding UTF8
            if ($scheduler -and ([long]$after.ring_count - [long]$before.ring_count) -le 0) {
                '  INCONCLUSIVE (no kernel ring replies recorded)' | Add-Content -LiteralPath $summary
                $result = 'INCONCLUSIVE'
            }
        } catch {
            "  FAIL ($($_.Exception.Message))" | Add-Content -LiteralPath $summary
            $result = 'FAIL'
        }
    }
    $result -eq 'PASS'
}

$pass = 0
$total = 0
foreach ($arch in 'x64', 'x86') {
    $archDir = Join-Path $PSScriptRoot $arch
    if ($Phase1Present) {
        $exe = Join-Path $archDir 'tearcheck12.exe'
        $env:VGPU_D3D12_PRESENT_TIMING = '1'
        $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
        $env:VGPU_D3D12_SCHEDULER_SINGLE_MARKER = '0'
        foreach ($mode in 'drain', 'boundary-threadpool', 'async-present-threadpool') {
            $presentCopy = if ($mode -eq 'async-present-threadpool') { 'relay' } else { 'drain' }
            $env:VGPU_D3D12_SCHEDULER_WAIT = if ($mode -eq 'drain') { '0' } else { '1' }
            $env:VGPU_D3D12_ASYNC_PRESENT_COPY = if ($presentCopy -eq 'relay') { '1' } else { '0' }
            ++$total
            if (Run-Sample "$arch-d3d12-$mode" $exe '4 80 0 3 0' 18 'd3d12') { ++$pass }
        }
        Remove-Item Env:VGPU_D3D12_PRESENT_TIMING, Env:VGPU_D3D12_SCHEDULER_TIMING,
            Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_SCHEDULER_SINGLE_MARKER, Env:VGPU_D3D12_ASYNC_PRESENT_COPY
        continue
    }
    if ($Phase1Compare) {
        $exe = Join-Path $archDir 'tearcheck12.exe'
        $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
        $env:VGPU_D3D12_SCHEDULER_WAIT = '0'
        ++$total
        if (Run-Sample "$arch-d3d12-drain" $exe '4 80 0 3 0' 18 'd3d12') { ++$pass }
        $env:VGPU_D3D12_SCHEDULER_WAIT = '1'
        ++$total
        if (Run-Sample "$arch-d3d12-threadpool" $exe '4 80 0 3 0' 18 'd3d12') { ++$pass }
        Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_SCHEDULER_TIMING
        continue
    }
    if ($CommanderCheck) {
        $env:VGPU_D3D12_SCHEDULER_WAIT = '1'
        $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
        $env:VGPU_D3D12_SCHEDULER_WORKER = '0'
        $env:VGPU_D3D12_SCHEDULER_NATIVE_ASSIST = '0'
        ++$total
        if (Run-Sample "$arch-d3d12-threadpool" (Join-Path $archDir 'tearcheck12.exe') '4 80 0 3 0' 18 'd3d12') {
            ++$pass
        }
        Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_SCHEDULER_TIMING, Env:VGPU_D3D12_SCHEDULER_WORKER, Env:VGPU_D3D12_SCHEDULER_NATIVE_ASSIST
        continue
    }
    if ($SchedulerPair) {
        $exe = Join-Path $archDir 'tearcheck12.exe'
        $env:VGPU_D3D12_SCHEDULER_WAIT = '1'
        $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
        $env:VGPU_D3D12_SCHEDULER_WORKER = '0'
        $env:VGPU_D3D12_SCHEDULER_NATIVE_ASSIST = '0'
        ++$total
        if (Run-Sample "$arch-d3d12-threadpool" $exe '4 80 0 3 0' 18 'd3d12') { ++$pass }
        $env:VGPU_D3D12_SCHEDULER_WORKER = '1'
        ++$total
        if (Run-Sample "$arch-d3d12-worker" $exe '4 80 0 3 0' 18 'd3d12') { ++$pass }
        $env:VGPU_D3D12_SCHEDULER_WORKER = '0'
        $env:VGPU_D3D12_SCHEDULER_NATIVE_ASSIST = '1'
        ++$total
        if (Run-Sample "$arch-d3d12-native" $exe '4 80 0 3 0' 18 'd3d12') { ++$pass }
        Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_SCHEDULER_TIMING, Env:VGPU_D3D12_SCHEDULER_WORKER, Env:VGPU_D3D12_SCHEDULER_NATIVE_ASSIST
        continue
    }
    $clip = Join-Path $PSScriptRoot 'sync-10s.wmv'
    foreach ($case in @(
        @{ Name = 'd3d11-flip'; Exe = 'tearcheck.exe'; Args = '4 80 0 3 0'; Limit = 16; Kind = 'd3d11' }
        @{ Name = 'd3d11-blt'; Exe = 'tearcheck.exe'; Args = '4 80 0 1 1'; Limit = 16; Kind = 'd3d11' }
        @{ Name = 'd3d12'; Exe = 'tearcheck12.exe'; Args = '4 80 0 3 0'; Limit = 18; Kind = 'd3d12' }
        @{ Name = 'vulkan-fifo'; Exe = 'tearcheckvk.exe'; Args = '4 4 2'; Limit = 16; Kind = 'vulkan' }
        @{ Name = 'evr-wmv'; Exe = 'Check-Evr-Startup.exe'; Args = ('--evr-start-video "{0}"' -f $clip); Limit = 14; Kind = 'evr' }
    )) {
        ++$total
        if (Run-Sample "$arch-$($case.Name)" (Join-Path $archDir $case.Exe) $case.Args $case.Limit $case.Kind) {
            ++$pass
        }
    }
}
"$pass/$total checks passed. Results in $folder" | Add-Content -LiteralPath $summary
Write-Host "$pass/$total checks passed. Results in $folder"
if ($pass -ne $total) { exit 1 }
