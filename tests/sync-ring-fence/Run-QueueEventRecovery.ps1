param([switch]$Guard, [ValidateSet('1.0.26335.2436','1.0.26335.2437','1.0.26335.2438','1.0.26335.2439','1.0.26335.2440','1.0.26335.2441')][string]$DriverVersion,
      [string]$ResultDirectory)

$ErrorActionPreference = 'Stop'
$driver = if ($DriverVersion) { $DriverVersion } elseif ($Guard) { '1.0.26335.2437' } else { '1.0.26335.2436' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $driver
} | Select-Object -First 1
if (!$adapter -or $adapter.ConfigManagerErrorCode -ne 0) {
    throw "Expected a healthy VirtIO GPU adapter on driver $driver."
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = if ($ResultDirectory) { $ResultDirectory } else {
    Join-Path $desktop ('vgpu-queue-event-recovery-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
}
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$children = @()
$readyEvents = @()
$arches = 'x64','x86'
$failed = 0

function Report($line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Start-Probe($arch, $name, $arguments) {
    $out = Join-Path $folder "$name-$arch.out.txt"
    $err = Join-Path $folder "$name-$arch.err.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot "Check-RingFence-$arch.exe"
        ArgumentList = $arguments
        WorkingDirectory = $folder
        RedirectStandardOutput = $out
        RedirectStandardError = $err
        PassThru = $true
    }
    $process = Start-Process @options
    $null = $process.Handle
    [pscustomobject]@{ Name = "$name-$arch"; Process = $process; Log = $err }
}

function Check-Probe($probe, $timeoutMs) {
    if (!$probe.Process.WaitForExit($timeoutMs)) {
        $probe.Process.Kill()
        throw "$($probe.Name) timed out."
    }
    Report "$($probe.Name) exit=$($probe.Process.ExitCode)"
    if ($probe.Process.ExitCode -ne 0) { throw "$($probe.Name) failed." }
    if (!(Select-String -LiteralPath $probe.Log -Pattern 'issued=[1-9]\d* .*recheck_waits=[1-9]\d*' -Quiet)) {
        throw "$($probe.Name) did not record a marker and a fence recheck."
    }
    if ($Guard -and $probe.Name -like 'wait-before-signal-*') {
        $published = @(Select-String -LiteralPath $probe.Log -Pattern 'deferred=2 published=2 guarded=1 discarded=0')
        $serial = @(Select-String -LiteralPath $probe.Log -Pattern 'published after marker 1$')
        if ($published.Count -ne 2 -or $serial.Count -ne 2) {
            throw "$($probe.Name) did not defer the successor and tail on both submit APIs."
        }
    }
    if ($Guard -and $probe.Name -like 'active-*') {
        $discarded = 'deferred=2 published=0 guarded=0 discarded=2'
        if ($driver -in '1.0.26335.2438','1.0.26335.2439','1.0.26335.2440','1.0.26335.2441') { $discarded += ' event=dedicated' }
        if ($driver -in '1.0.26335.2439','1.0.26335.2440','1.0.26335.2441') { $discarded += ' .*wake_markers=0 wake_marker_failures=0' }
        if (!(Select-String -LiteralPath $probe.Log -Pattern $discarded -Quiet)) {
            throw "$($probe.Name) did not discard both unsent submits on removal."
        }
        if ($driver -eq '1.0.26335.2441' -and
            !(Select-String -LiteralPath $probe.Log -Pattern 'multi_event_waits=[1-9]\d*' -Quiet)) {
            throw "$($probe.Name) did not enter a grouped wait before removal."
        }
    }
}

Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
$env:VN_VGPU_TEST_QUEUE_TIMELINE = '1'
$env:VN_VGPU_TEST_QUEUE_HOST_EVENT = '1'
$env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK = '1'
if ($Guard) {
    $env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD = '1'
    Remove-Item Env:VN_VGPU_TEST_QUEUE_GUARD_SHARED_WAKE -ErrorAction SilentlyContinue
    if ($driver -in '1.0.26335.2439','1.0.26335.2440','1.0.26335.2441') {
        $env:VN_VGPU_TEST_DEFERRED_FENCE_WAKE = '1'
    }
    if ($driver -in '1.0.26335.2440','1.0.26335.2441') {
        $env:VN_VGPU_TEST_DEFERRED_FENCE_COALESCE = '1'
    }
    if ($driver -eq '1.0.26335.2441') { $env:VN_VGPU_TEST_QUEUE_MULTI_WAIT = '1' }
} else {
    Remove-Item Env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD -ErrorAction SilentlyContinue
}
$env:MESA_LOG = 'file'
$env:MESA_LOG_LEVEL = 'debug'
Report "Results in $folder"

try {
    foreach ($arch in $arches) {
        try {
            $probe = Start-Probe $arch 'wait-before-signal' '--ordinary-wait-before-signal'
            $children += $probe
            Check-Probe $probe 15000
        } catch {
            Report "FAIL ($($_.Exception.Message))"
            $failed = 1
        }
    }

    $active = foreach ($arch in $arches) {
        $eventName = "Local\VgpuQueueEvent-$PID-$arch-$([Guid]::NewGuid())"
        $ready = [Threading.EventWaitHandle]::new($false, [Threading.EventResetMode]::ManualReset, $eventName)
        $readyEvents += $ready
        $mode = if ($driver -eq '1.0.26335.2441') { '--grouped-restart-wait' } else { '--ordinary-restart-wait' }
        $probe = Start-Probe $arch 'active' ('{0} "{1}"' -f $mode, $eventName)
        $children += $probe
        [pscustomobject]@{ Probe = $probe; Ready = $ready }
    }
    foreach ($entry in $active) {
        $clock = [Diagnostics.Stopwatch]::StartNew()
        while (!$entry.Ready.WaitOne(50)) {
            if ($entry.Probe.Process.HasExited -or $clock.Elapsed.TotalSeconds -ge 8) {
                throw "$($entry.Probe.Name) did not reach the held Vulkan wait."
            }
        }
    }
    if (@($active | Where-Object { $_.Probe.Process.HasExited }).Count) {
        throw 'A Vulkan waiter exited before the adapter restart.'
    }

    Report 'Both Vulkan fences are held. Approve the prompt to restart the display adapter once.'
    $restart = Start-Process -FilePath "$env:SystemRoot\System32\pnputil.exe" `
        -ArgumentList ('/restart-device "{0}"' -f $adapter.PNPDeviceID) -Verb RunAs -PassThru
    $null = $restart.Handle
    if (!$restart.WaitForExit(25000)) { throw 'The adapter restart timed out.' }
    Report "PnP restart exit=$($restart.ExitCode)"
    if ($restart.ExitCode -ne 0) { throw 'The adapter restart failed.' }

    foreach ($entry in $active) {
        try {
            Check-Probe $entry.Probe 8000
        } catch {
            Report "FAIL ($($_.Exception.Message))"
            $failed = 1
        }
    }
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        $health = Get-PnpDevice -InstanceId $adapter.PNPDeviceID -ErrorAction SilentlyContinue
        if ($health.Status -eq 'OK') { break }
        Start-Sleep -Milliseconds 100
    } while ($clock.Elapsed.TotalSeconds -lt 5)
    Report "Adapter status=$($health.Status)"
    if ($health.Status -ne 'OK') { throw 'The adapter did not return to OK status.' }

    foreach ($arch in $arches) {
        try {
            $probe = Start-Probe $arch 'fresh' '--ordinary-restart-fresh'
            $children += $probe
            Check-Probe $probe 12000
        } catch {
            Report "FAIL ($($_.Exception.Message))"
            $failed = 1
        }
    }
} catch {
    Report "FAIL ($($_.Exception.Message))"
    $failed = 1
} finally {
    foreach ($probe in $children) {
        if (!$probe.Process.HasExited) {
            $probe.Process.Kill()
            $null = $probe.Process.WaitForExit(1000)
        }
    }
    foreach ($event in $readyEvents) { $event.Dispose() }
    Get-ChildItem -LiteralPath $folder -Filter '*.txt' -File | Where-Object {
        $_.Name -ne 'summary.txt'
    } | Sort-Object Name | ForEach-Object {
        Add-Content -LiteralPath $summary -Value $_.Name -Encoding UTF8
        Get-Content -LiteralPath $_.FullName | Add-Content -LiteralPath $summary -Encoding UTF8
    }
}
Report "QueueEventRecoveryExitCode=$failed"
Report "Summary saved to $summary"
exit $failed
