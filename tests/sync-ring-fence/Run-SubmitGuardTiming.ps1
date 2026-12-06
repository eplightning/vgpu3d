param([switch]$CompareGuardWake, [switch]$CompareDeferredWake, [switch]$CompareCoalescing,
      [switch]$CheckGroupedWaits)

$ErrorActionPreference = 'Stop'
$driver = if ($CheckGroupedWaits) {
    '1.0.26335.2441'
} elseif ($CompareCoalescing) {
    '1.0.26335.2440'
} elseif ($CompareDeferredWake) {
    '1.0.26335.2439'
} elseif ($CompareGuardWake) {
    '1.0.26335.2438'
} else {
    '1.0.26335.2437'
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $driver
} | Select-Object -First 1
if (!$adapter -or $adapter.ConfigManagerErrorCode -ne 0) {
    throw "Expected a healthy VirtIO GPU adapter on driver $driver."
}

$desktop = [Environment]::GetFolderPath('Desktop')
$prefix = if ($CheckGroupedWaits) { 'vgpu-grouped-fence-waits' } else { 'vgpu-submit-guard-timing' }
$folder = Join-Path $desktop ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $prefix, (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$status = 0

function Report($line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Run-Check($arch, $mode) {
    $name = "$mode-$arch"
    $out = Join-Path $folder "$name.out.txt"
    $err = Join-Path $folder "$name.err.txt"
    $verifying = $mode -like 'verify*'
    $boundary = $mode -eq 'verify-coalesced-boundary'
    $multi = $mode -like '*-grouped'
    $shared = $mode -like '*-shared'
    Remove-Item Env:VN_VGPU_TEST_QUEUE_TIMELINE, Env:VN_VGPU_TEST_QUEUE_HOST_EVENT,
        Env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK, Env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD,
        Env:VN_VGPU_TEST_QUEUE_GUARD_SHARED_WAKE, Env:VN_VGPU_TEST_DEFERRED_FENCE_WAKE,
        Env:VN_VGPU_TEST_DEFERRED_FENCE_COALESCE, Env:VN_VGPU_TEST_QUEUE_MULTI_WAIT -ErrorAction SilentlyContinue
    if ($mode -ne 'poll') {
        $env:VN_VGPU_TEST_QUEUE_TIMELINE = '1'
        $env:VN_VGPU_TEST_QUEUE_HOST_EVENT = '1'
        $env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK = '1'
    }
    if (!$CheckGroupedWaits -and ($verifying -or $mode -like 'guard*')) { $env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD = '1' }
    if ($multi) { $env:VN_VGPU_TEST_QUEUE_MULTI_WAIT = '1' }
    if ($shared) { $env:VN_VGPU_TEST_QUEUE_GUARD_SHARED_WAKE = '1' }
    $coalesced = $mode -like '*-coalesced*'
    $deferredWake = $coalesced -or $mode -like '*-per-fence' -or $mode -like '*-deferred-on'
    if ($deferredWake) { $env:VN_VGPU_TEST_DEFERRED_FENCE_WAKE = '1' }
    if ($coalesced) { $env:VN_VGPU_TEST_DEFERRED_FENCE_COALESCE = '1' }
    $env:MESA_LOG_LEVEL = if ($verifying) { 'debug' } else { 'error' }
    $env:MESA_LOG = 'file'
    $argsForCheck = if ($CheckGroupedWaits) {
        '--grouped-fence-waits'
    } elseif ($boundary) {
        '--deferred-wake-boundaries'
    } elseif ($verifying) {
        '--submit-guard-verify'
    } else {
        '--submit-guard-timing'
    }
    $options = @{
        FilePath = Join-Path $PSScriptRoot "Check-RingFence-$arch.exe"
        ArgumentList = $argsForCheck
        WorkingDirectory = $folder
        RedirectStandardOutput = $out
        RedirectStandardError = $err
        PassThru = $true
    }
    $process = Start-Process @options
    try {
        $null = $process.Handle
        if (!$process.WaitForExit(18000)) {
            $process.Kill()
            $null = $process.WaitForExit(1000)
            throw "$name timed out."
        }
        Report "$name exit=$($process.ExitCode)"
        if ($process.ExitCode -ne 0) { throw "$name failed." }
        if ($CheckGroupedWaits) {
            $passed = @(Select-String -LiteralPath $out -Pattern '^PASS: (4|72) fences across two queues')
            if ($passed.Count -ne 2) { throw "$name did not cover both fence counts." }
            if ($verifying) {
                $grouped = @(Select-String -LiteralPath $err -Pattern 'multi_event_waits=[1-9]\d*')
                if (($multi -and $grouped.Count -lt 2) -or (!$multi -and $grouped.Count -ne 0)) {
                    throw "$name did not exercise the selected wait path."
                }
            }
        } elseif ($boundary) {
            $expected = 'deferred=7 published=7 guarded=2 discarded=0 .*wake_fences=7 wake_markers=3 wake_marker_failures=0'
            if (!(Select-String -LiteralPath $err -Pattern $expected -Quiet)) {
                throw "$name did not verify the four-fence limit and the boundary before a later wait."
            }
        } elseif ($verifying) {
            $counts = @(Select-String -LiteralPath $err -Pattern 'deferred=16 published=16 guarded=8 discarded=0')
            if ($counts.Count -ne 2) {
                throw "$name did not validate eight guarded rounds for both submit APIs."
            }
            if ($CompareGuardWake -or $CompareDeferredWake -or $CompareCoalescing) {
                $eventKind = if ($shared) { 'shared' } else { 'dedicated' }
                $events = @($counts | Where-Object { $_.Line -match "event=$eventKind retirement_wakes=\d+ retirement_timeouts=\d+" })
                if ($events.Count -ne 2) { throw "$name did not use the requested guard event." }
                if (!$shared -and !($events.Line -match 'retirement_wakes=[1-9]\d*')) {
                    throw "$name did not record any dedicated retirement wakes."
                }
            }
            if ($CompareDeferredWake -or $CompareCoalescing) {
                $expected = if ($coalesced) { 8 } elseif ($deferredWake) { 16 } else { 0 }
                $markerPattern = "wake_markers=$expected wake_marker_failures=0$"
                if ($CompareCoalescing) { $markerPattern = "wake_fences=16 $markerPattern" }
                $marked = @($counts | Where-Object { $_.Line -match $markerPattern })
                if ($marked.Count -ne 2) { throw "$name did not record the expected wake markers for both submit APIs." }
                if ($deferredWake -and
                    !(Select-String -LiteralPath $err -Pattern 'deferred_event_wakes=[1-9]\d*' -Quiet)) {
                    throw "$name did not record any wakes while waiting on deferred fences."
                }
            }
        } else {
            $timings = @(Select-String -LiteralPath $out -Pattern '^Repeated cycles per round:')
            if ($timings.Count -ne 2 -or (Select-String -LiteralPath $err -Pattern 'Vulkan submit guard:' -Quiet)) {
                throw "$name did not produce two trace-free timing blocks."
            }
        }
    } finally {
        if (!$process.HasExited) {
            $process.Kill()
            $null = $process.WaitForExit(1000)
        }
        foreach ($log in $out,$err) {
            if (Test-Path -LiteralPath $log) {
                Add-Content -LiteralPath $summary -Value (Split-Path -Leaf $log) -Encoding UTF8
                Get-Content -LiteralPath $log | Add-Content -LiteralPath $summary -Encoding UTF8
            }
        }
        $process.Dispose()
    }
}

Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES,
    Env:VN_PERF, Env:VN_DEBUG, Env:VN_VGPU_TRACE_SUBMIT, Env:VN_VGPU_TEST_EVENT_FENCE_WAIT,
    Env:MESA_LOG_FILE, Env:MESA_LOG_FILE_AUTO -ErrorAction SilentlyContinue
Report "Results in $folder"
$modes = if ($CheckGroupedWaits) {
    'verify-single','verify-grouped','measure-single','measure-grouped'
} elseif ($CompareCoalescing) {
    'verify-per-fence','verify-coalesced','verify-coalesced-boundary',
    'poll','guard-deferred-off','guard-per-fence','guard-coalesced'
} elseif ($CompareDeferredWake) {
    'verify-deferred-off','verify-deferred-on','poll','event','guard-deferred-off','guard-deferred-on'
} elseif ($CompareGuardWake) {
    'verify-shared','verify-dedicated','poll','event','guard-shared','guard-dedicated'
} else {
    'verify','poll','event','guard'
}
foreach ($arch in 'x64','x86') {
    foreach ($mode in $modes) {
        Write-Host "Running $mode-$arch"
        try {
            Run-Check $arch $mode
        } catch {
            Report "FAIL ($($_.Exception.Message))"
            $status = 1
        }
    }
}
if ($CompareGuardWake -or $CompareDeferredWake -or $CompareCoalescing -or $CheckGroupedWaits) {
    try {
        $recovery = Join-Path $folder 'Recovery'
        $script = Join-Path $PSScriptRoot 'Run-QueueEventRecovery.ps1'
        $shell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
        Report 'Starting the guarded Vulkan adapter restart check.'
        & $shell -NoProfile -ExecutionPolicy Bypass -File $script -Guard -DriverVersion $driver -ResultDirectory $recovery
        $exit = $LASTEXITCODE
        Report "QueueEventRecovery exit=$exit"
        if ($exit -ne 0) { $status = 1 }
        $recoverySummary = Join-Path $recovery 'summary.txt'
        if (Test-Path -LiteralPath $recoverySummary) {
            Get-Content -LiteralPath $recoverySummary | Add-Content -LiteralPath $summary -Encoding UTF8
        }
    } catch {
        Report "FAIL ($($_.Exception.Message))"
        $status = 1
    }
}
if ($CheckGroupedWaits) { Report "GroupedFenceWaitExitCode=$status" }
else { Report "SubmitGuardTimingExitCode=$status" }
Report "Summary saved to $summary"
exit $status
