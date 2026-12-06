param([switch]$Vkd3dOnly, [switch]$Vkd3dTiming, [switch]$OrdinaryFenceWait,
      [switch]$MarkerLateness, [switch]$MarkerIndependence,
      [switch]$RequireIndependentPublication, [string]$DriverVersion, [string]$ResultDirectory)

$ErrorActionPreference = 'Stop'
if ($Vkd3dTiming) { $Vkd3dOnly = $true }
if (!$Vkd3dOnly -and !$OrdinaryFenceWait -and !$MarkerLateness -and !$MarkerIndependence) {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run the bridge recovery suite as Administrator.'
    }
}
$versions = if ($DriverVersion) { $DriverVersion } else {
    '1.0.26335.2430','1.0.26335.2431','1.0.26335.2432','1.0.26335.2433','1.0.26335.2434','1.0.26335.2435','1.0.26335.2436'
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -in $versions -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter with driver $($versions -join ' or ')." }

$desktop = [Environment]::GetFolderPath('Desktop')
$prefix = if ($MarkerIndependence) { 'vgpu-marker-independence' } elseif ($MarkerLateness) { 'vgpu-marker-lateness' } elseif ($OrdinaryFenceWait) { 'vgpu-vulkan-fence-waits' } elseif ($Vkd3dTiming) { 'vgpu-vkd3d-fence-timing' } elseif ($Vkd3dOnly) { 'vgpu-vkd3d-fence' } else { 'vgpu-bridge-recovery' }
$folder = if ($ResultDirectory) { $ResultDirectory } else { Join-Path $desktop ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $prefix, (Get-Date)) }
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report($line) {
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
    Write-Host $line
}

function Start-Probe($name, $arguments, $arch, $program = 'Check-RingFence') {
    $caseFolder = Join-Path $folder $name
    New-Item -ItemType Directory -Path $caseFolder | Out-Null
    $exe = if ($program -eq 'Check-Vkd3dMarker') {
        Join-Path (Join-Path $PSScriptRoot $arch) "$program.exe"
    } else {
        Join-Path $PSScriptRoot "$program-$arch.exe"
    }
    $options = @{
        FilePath = $exe
        ArgumentList = $arguments
        WorkingDirectory = $caseFolder
        RedirectStandardOutput = Join-Path $caseFolder 'probe.out.txt'
        RedirectStandardError = Join-Path $caseFolder 'probe.err.txt'
        PassThru = $true
    }
    $process = Start-Process @options
    $null = $process.Handle
    return $process
}

function Wait-Probe($process, $name, $timeoutMs) {
    if (!$process.WaitForExit($timeoutMs)) {
        if (!$process.HasExited) { $process.Kill() }
        $null = $process.WaitForExit(1000)
        throw "$name timed out."
    }
    Report "$name exit=$($process.ExitCode)"
    if ($process.ExitCode -ne 0) { throw "$name failed. See its probe log." }
}

function Wait-Armed($process, $readyEvent) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!$readyEvent.WaitOne(50)) {
        if ($process.HasExited -or $clock.Elapsed.TotalSeconds -ge 8) {
            throw 'The probe did not arm a pending WDDM wait and Vulkan submission.'
        }
    }
    if ($process.HasExited) { throw 'The pending probe exited before the test action.' }
}

Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
$testOptions = 'Env:VN_VGPU_TEST_D3D12_FENCE_IMPORT','Env:VN_VGPU_TEST_D3D12_FENCE_EXPORT',
               'Env:VN_VGPU_TEST_D3D12_FENCE_TRACE','Env:VN_VGPU_TEST_D3D12_FENCE_COARSE_TIMER',
               'Env:VN_VGPU_TEST_EVENT_FENCE_WAIT','Env:VN_VGPU_TEST_EVENT_FENCE_WAIT_TRACE',
               'Env:VN_VGPU_TEST_QUEUE_TIMELINE','Env:VN_VGPU_TEST_QUEUE_TIMELINE_SAMPLES','Env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK',
               'Env:VN_VGPU_TEST_QUEUE_HOST_EVENT'
if ($MarkerLateness -or $MarkerIndependence) {
    $testOptions += 'Env:VGPU_D3D12_SCHEDULER_WAIT','Env:VGPU_D3D12_SCHEDULER_TIMING'
}
Remove-Item -Path $testOptions -ErrorAction SilentlyContinue
$mesaLog = $env:MESA_LOG
$mesaLogLevel = $env:MESA_LOG_LEVEL
Report "Results in $folder"

$status = 0
$restartSucceeded = $false
$cases = foreach ($arch in 'x64','x86') {
    if ($MarkerIndependence) {
        @{ Name = "marker-independence-$arch"; Arguments = '--marker-independence'; Arch = $arch }
        @{ Name = "marker-process-$arch"; Arguments = '--marker-process'; Arch = $arch }
        @{ Name = "d3d12-forward-progress-$arch"; Arguments = '--d3d12-forward-progress'; Arch = $arch }
        continue
    }
    if ($MarkerLateness) {
        @{ Name = "marker-lateness-$arch"; Arguments = '--marker-lateness'; Arch = $arch }
        @{ Name = "d3d12-forward-progress-$arch"; Arguments = '--d3d12-forward-progress'; Arch = $arch }
        continue
    }
    if ($OrdinaryFenceWait) {
        @{ Name = "ordinary-fence-poll-$arch"; Arguments = '--ordinary-fence-wait'; Arch = $arch }
        if ($adapter.DriverVersion -eq '1.0.26335.2432') {
            @{ Name = "ordinary-fence-event-$arch"; Arguments = '--ordinary-fence-wait'; Arch = $arch; QueueEvent = $true }
        }
        if ($adapter.DriverVersion -in '1.0.26335.2434','1.0.26335.2435','1.0.26335.2436' -or $RequireIndependentPublication) {
            @{ Name = "ordinary-fence-timeline-$arch"; Arguments = '--ordinary-fence-wait'; Arch = $arch; QueueTimeline = $true }
        }
        if ($adapter.DriverVersion -in '1.0.26335.2435','1.0.26335.2436' -or $RequireIndependentPublication) {
            @{ Name = "ordinary-fence-recheck-$arch"; Arguments = '--ordinary-fence-wait'; Arch = $arch; QueueTimeline = $true; Recheck = $true }
        }
        if ($adapter.DriverVersion -eq '1.0.26335.2436') {
            @{ Name = "ordinary-fence-host-event-$arch"; Arguments = '--ordinary-fence-wait'; Arch = $arch; QueueTimeline = $true; Recheck = $true; HostEvent = $true }
        }
        continue
    }
    if ($Vkd3dTiming) {
        if ($adapter.DriverVersion -in '1.0.26335.2431','1.0.26335.2432','1.0.26335.2434','1.0.26335.2435') {
            @{ Name = "vkd3d-timing-high-res-$arch"; Arguments = '--shared-fence-timing'; Arch = $arch; Timer = 'high resolution' }
            @{ Name = "vkd3d-timing-coarse-$arch"; Arguments = '--shared-fence-timing'; Arch = $arch; Timer = 'coarse' }
            @{ Name = "public-$arch"; Arguments = '--public-fence-import'; Arch = $arch }
            @{ Name = "export-$arch"; Arguments = '--public-fence-export'; Arch = $arch }
        } else {
            @{ Name = "vkd3d-timing-default-$arch"; Arguments = '--shared-fence-timing'; Arch = $arch }
            @{ Name = "vkd3d-timing-1ms-$arch"; Arguments = '--shared-fence-timing-1ms'; Arch = $arch }
        }
        continue
    }
    if (!$Vkd3dOnly) {
        @{ Name = "forward-$arch"; Arguments = '--d3d12-fence'; Arch = $arch }
        @{ Name = "reverse-$arch"; Arguments = '--d3d12-to-vulkan'; Arch = $arch }
        @{ Name = "cancel-$arch"; Arguments = '--cancel-bridge'; Arch = $arch }
        @{ Name = "public-$arch"; Arguments = '--public-fence-import'; Arch = $arch }
        @{ Name = "export-$arch"; Arguments = '--public-fence-export'; Arch = $arch }
    }
    @{ Name = "vkd3d-regular-$arch"; Arguments = '--regular-fence'; Arch = $arch }
    @{ Name = "vkd3d-shared-$arch"; Arguments = '--shared-fence'; Arch = $arch }
}
if (!$Vkd3dOnly -and !$OrdinaryFenceWait -and !$MarkerLateness -and !$MarkerIndependence) {
    $cases += @{ Name = 'active-public-x64'; Arguments = '--restart-public-bridge'; Arch = 'x64' }
}
foreach ($case in $cases) {
    $probe = $null
    $ready = $null
    $cancel = $null
    try {
        if ($case.Arguments -in '--regular-fence','--shared-fence','--shared-fence-timing','--shared-fence-timing-1ms') {
            if ($case.Timer -eq 'coarse') { $env:VN_VGPU_TEST_D3D12_FENCE_COARSE_TIMER = '1' }
            $shared = $case.Arguments -ne '--regular-fence'
            if ($shared) {
                $env:VN_VGPU_TEST_D3D12_FENCE_IMPORT = '1'
                $env:VN_VGPU_TEST_D3D12_FENCE_EXPORT = '1'
                $env:VN_VGPU_TEST_D3D12_FENCE_TRACE = '1'
                $env:MESA_LOG = 'file'
                $env:MESA_LOG_LEVEL = 'debug'
            }
            $probe = Start-Probe $case.Name $case.Arguments $case.Arch 'Check-Vkd3dMarker'
            Wait-Probe $probe $case.Name 20000
            if ($shared) {
                $log = Join-Path (Join-Path $folder $case.Name) 'probe.err.txt'
                foreach ($api in 'vkCreateSemaphore exportable timeline',
                                 'vkGetSemaphoreWin32HandleKHR succeeded','vkImportSemaphoreWin32HandleKHR succeeded') {
                    if (!(Select-String -LiteralPath $log -Pattern "D3D12 fence: $api" -SimpleMatch -Quiet)) {
                        throw "vkd3d did not reach Venus $api"
                    }
                }
                if ($case.Timer -and !(Select-String -LiteralPath $log -Pattern "D3D12 fence: publication timer $($case.Timer)" -SimpleMatch -Quiet)) {
                    throw "Venus did not select the $($case.Timer) publication timer"
                }
                Report "$($case.Name) Vulkan create/export/import verified"
            }
            continue
        }
        if ($case.Arguments -in '--public-fence-import','--public-fence-export','--restart-public-bridge') {
            $env:VN_VGPU_TEST_D3D12_FENCE_IMPORT = '1'
        }
        if ($case.Arguments -eq '--public-fence-export') {
            $env:VN_VGPU_TEST_D3D12_FENCE_EXPORT = '1'
        }
        if ($case.Arguments -in '--d3d12-fence','--d3d12-to-vulkan','--public-fence-import','--public-fence-export','--ordinary-fence-wait','--marker-lateness','--d3d12-forward-progress','--marker-independence','--marker-process') {
            if ($MarkerLateness) { $env:MESA_LOG_LEVEL = 'error' }
            if ($case.Arguments -in '--d3d12-forward-progress','--marker-process') {
                $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
            }
            if ($case.QueueEvent) {
                $env:VN_VGPU_TEST_EVENT_FENCE_WAIT = '1'
                $env:VN_VGPU_TEST_EVENT_FENCE_WAIT_TRACE = '1'
                $env:MESA_LOG = 'file'
                $env:MESA_LOG_LEVEL = 'debug'
            }
            if ($case.QueueTimeline) {
                $env:VN_VGPU_TEST_QUEUE_TIMELINE = '1'
                $env:VN_VGPU_TEST_QUEUE_TIMELINE_SAMPLES = '1'
                $env:MESA_LOG = 'file'
                $env:MESA_LOG_LEVEL = 'debug'
            }
            if ($case.Recheck) { $env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK = '1' }
            if ($case.HostEvent) { $env:VN_VGPU_TEST_QUEUE_HOST_EVENT = '1' }
            $probe = Start-Probe $case.Name $case.Arguments $case.Arch
            $probeTimeout = if ($case.Arguments -eq '--marker-process') { 22000 } else { 15000 }
            Wait-Probe $probe $case.Name $probeTimeout
            if ($RequireIndependentPublication -and $case.Arguments -in '--marker-independence','--marker-process') {
                $crossProcess = $case.Arguments -eq '--marker-process'
                $file = if ($crossProcess) { 'child.out.txt' } else { 'probe.out.txt' }
                $expected = if ($crossProcess) {
                    'Cross-process marker progress during hold: host=completed WDDM=completed D3D12=completed'
                } else {
                    'Independent marker progress during hold: host=completed WDDM=completed'
                }
                $resultLog = Join-Path (Join-Path $folder $case.Name) $file
                if (!(Select-String -LiteralPath $resultLog -Pattern $expected -SimpleMatch -Quiet)) {
                    throw 'The independent fence did not publish while the first queue was held.'
                }
            }
            if ($case.Arguments -eq '--d3d12-forward-progress') {
                $log = Join-Path (Join-Path $folder $case.Name) 'probe.err.txt'
                if (!(Select-String -LiteralPath $log -Pattern 'first direct GPU fence queued' -SimpleMatch -Quiet)) {
                    throw 'The D3D12 test did not exercise the Phase 1 direct GPU fence.'
                }
                Report "$($case.Name) Phase 1 direct path verified"
            }
            if ($case.Arguments -eq '--marker-process') {
                $caseFolder = Join-Path $folder $case.Name
                $childErr = Join-Path $caseFolder 'child.err.txt'
                $childOut = Join-Path $caseFolder 'child.out.txt'
                if (!(Select-String -LiteralPath $childErr -Pattern 'first direct GPU fence queued' -SimpleMatch -Quiet) -or
                    !(Select-String -LiteralPath $childOut -Pattern 'Phase 1 D3D12 timing:' -SimpleMatch -Quiet)) {
                    throw 'The child did not report timing on the Phase 1 direct GPU fence path.'
                }
                Report "$($case.Name) Phase 1 direct path and timing verified"
            }
            if ($case.QueueEvent) {
                $log = Join-Path (Join-Path $folder $case.Name) 'probe.err.txt'
                $wakes = @(Select-String -LiteralPath $log -Pattern 'Vulkan fence wait: queue event armed, woke=1' -SimpleMatch)
                Report "$($case.Name) queue event wakes=$($wakes.Count)"
                if (!$wakes.Count) { throw 'Venus did not observe a queue event wake.' }
            }
            if ($case.QueueTimeline) {
                $log = Join-Path (Join-Path $folder $case.Name) 'probe.err.txt'
                $timelines = @(Select-String -LiteralPath $log -Pattern 'Vulkan queue timeline: ring=\d+ issued=[1-9]\d* flagged=\d+ sampled=[1-9]\d*')
                if ($timelines.Count -ne 2) {
                    throw 'Expected one active and sampled queue timeline for each fence-count case.'
                }
                foreach ($timeline in $timelines) { Report $timeline.Line }
                if ($case.Recheck -and @($timelines | Where-Object { $_.Line -match 'recheck_success=[1-9]\d*' }).Count -ne 2) {
                    throw 'Expected a successful feedback recheck wait in each fence-count case.'
                }
                if ($case.HostEvent -and !(Select-String -LiteralPath $log -Pattern 'event_wakes=[1-9]\d*' -Quiet)) {
                    throw 'The registered per-queue event did not wake a waiter.'
                }
            }
            continue
        }

        $eventPrefix = "Local\VgpuBridge-$PID-$([Guid]::NewGuid())"
        $cancelName = "$eventPrefix-cancel"
        $readyName = "$eventPrefix-ready"
        $cancel = [Threading.EventWaitHandle]::new($false, [Threading.EventResetMode]::ManualReset, $cancelName)
        $ready = [Threading.EventWaitHandle]::new($false, [Threading.EventResetMode]::ManualReset, $readyName)
        $probe = Start-Probe $case.Name ('{0} "{1}" "{2}"' -f $case.Arguments, $cancelName, $readyName) $case.Arch
        Wait-Armed $probe $ready

        if ($case.Arguments -eq '--cancel-bridge') {
            Report 'WDDM and Vulkan waits armed. Requesting explicit cancellation.'
            $null = $cancel.Set()
            Wait-Probe $probe $case.Name 8000
            continue
        }

        Report 'Public Vulkan GPU signals pending. Restarting the display adapter once.'
        $restartOptions = @{
            FilePath = "$env:SystemRoot\System32\pnputil.exe"
            ArgumentList = ('/restart-device "{0}"' -f $adapter.PNPDeviceID)
            RedirectStandardOutput = Join-Path $folder 'pnputil.out.txt'
            RedirectStandardError = Join-Path $folder 'pnputil.err.txt'
            PassThru = $true
        }
        $restart = Start-Process @restartOptions
        $null = $restart.Handle
        if (!$restart.WaitForExit(30000)) { throw 'Adapter restart did not return within 30 seconds.' }
        Report "PnP restart exit=$($restart.ExitCode)"
        if ($restart.ExitCode -ne 0) { throw 'Adapter restart failed. See pnputil logs.' }
        $restartSucceeded = $true
        Wait-Probe $probe $case.Name 8000
    } catch {
        Report "FAIL $($case.Name) ($($_.Exception.Message))"
        $status = 1
    } finally {
        Remove-Item -Path $testOptions -ErrorAction SilentlyContinue
        $env:MESA_LOG = $mesaLog
        $env:MESA_LOG_LEVEL = $mesaLogLevel
        if ($cancel) { $null = $cancel.Set() }
        if ($probe -and !$probe.HasExited -and !$probe.WaitForExit(2000)) {
            $probe.Kill()
            $null = $probe.WaitForExit(1000)
        }
        if ($ready) { $ready.Dispose() }
        if ($cancel) { $cancel.Dispose() }
    }
}

if ($restartSucceeded) {
    try {
        $healthClock = [Diagnostics.Stopwatch]::StartNew()
        do {
            $health = Get-PnpDevice -InstanceId $adapter.PNPDeviceID -ErrorAction SilentlyContinue
            if ($health.Status -eq 'OK' -or $healthClock.Elapsed.TotalSeconds -ge 5) { break }
            Start-Sleep -Milliseconds 100
        } while ($true)
        Report "Adapter status=$($health.Status)"
        if ($health.Status -ne 'OK') { throw 'The adapter did not return to OK status.' }
        foreach ($arch in 'x64','x86') {
            $name = "fresh-$arch"
            try {
                $fresh = Start-Probe $name '--cross-process-fence' $arch
                Wait-Probe $fresh $name 30000
            } catch {
                Report "FAIL $name ($($_.Exception.Message))"
                $status = 1
            }
        }
    } catch {
        Report "FAIL recovery ($($_.Exception.Message))"
        $status = 1
    }
}

Get-ChildItem -LiteralPath $folder -Recurse -File | Sort-Object FullName | ForEach-Object {
    if ($_.Name -like '*.out.txt' -or $_.Name -like '*.err.txt') {
        Add-Content -LiteralPath $summary -Value $_.FullName.Substring($folder.Length + 1) -Encoding UTF8
        Get-Content -LiteralPath $_.FullName | Add-Content -LiteralPath $summary -Encoding UTF8
    }
}
if ($MarkerIndependence) { Report "MarkerIndependenceExitCode=$status" }
elseif ($MarkerLateness) { Report "MarkerLatenessExitCode=$status" }
elseif ($OrdinaryFenceWait) { Report "OrdinaryFenceWaitExitCode=$status" }
elseif ($Vkd3dOnly) { Report "Vkd3dFenceExitCode=$status" }
else { Report "BridgeRecoveryExitCode=$status" }
exit $status
