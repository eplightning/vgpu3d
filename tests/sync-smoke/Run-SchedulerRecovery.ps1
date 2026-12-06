param([switch]$DirectFence, [switch]$DrainFenceRelay, [string]$ExpectedDriverVersion, [string]$ResultDirectory,
      [switch]$ElevateRestartOnly)

$ErrorActionPreference = 'Stop'
if ($DirectFence -and $DrainFenceRelay) { throw 'Choose one scheduler path.' }
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
$isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (!$ElevateRestartOnly -and !$isAdmin) {
    throw 'Run this check as Administrator so it can restart the VirtIO display adapter.'
}

$driverVersion = if ($ExpectedDriverVersion) { $ExpectedDriverVersion } elseif ($DrainFenceRelay) { '1.0.26335.2446' } elseif ($DirectFence) { '1.0.26335.2417' } else { '1.0.26335.2411' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $driverVersion
} | Select-Object -First 1
if (!$adapter -or $adapter.ConfigManagerErrorCode -ne 0) {
    throw "Expected a healthy VirtIO GPU adapter with driver $driverVersion."
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = if ($ResultDirectory) { $ResultDirectory } else { Join-Path $desktop ('vgpu-scheduler-recovery-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date)) }
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
@(
    "DriverVersion=$($adapter.DriverVersion)"
    "Display=$($adapter.CurrentHorizontalResolution)x$($adapter.CurrentVerticalResolution) at $($adapter.CurrentRefreshRate) Hz"
) | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Results in $folder. Keep the test windows visible."
$children = @()

function Report($line) {
    Add-Content -LiteralPath $summary -Value $line
    Write-Host $line
}

function Start-Check($arch, $name, $seconds) {
    $case = Join-Path $folder $name
    New-Item -ItemType Directory -Path $case | Out-Null
    $stdout = Join-Path $case 'stdout.txt'
    $stderr = Join-Path $case 'stderr.txt'
    $options = @{
        FilePath = Join-Path (Join-Path $PSScriptRoot $arch) 'tearcheck12.exe'
        ArgumentList = "$seconds 80 0 3 0"
        WorkingDirectory = $case
        PassThru = $true
        NoNewWindow = $true
        RedirectStandardOutput = $stdout
        RedirectStandardError = $stderr
    }
    $process = Start-Process @options
    $null = $process.Handle
    [pscustomobject]@{ Name = $name; Process = $process; Out = $stdout; Err = $stderr; Output = $null; Errors = $null }
}

function Has-SchedulerPath($check) {
    $message = if ($DrainFenceRelay) { 'first inner drain fence relayed' } elseif ($DirectFence) { 'first direct GPU fence queued' } else { 'first host marker relayed' }
    (Get-Content -LiteralPath $check.Err -Raw -ErrorAction SilentlyContinue) -match "(?m)^Triton scheduler wait: $message"
}

function Passed-Workload($check) {
    $check.Process.ExitCode -eq 0 -and
        $check.Output -match '(?m)^\[PASS\] final D3D12 fence:' -and
        $check.Output -match '(?m)^\[PASS\] mixed-frame captures: 0 of [1-9]\d*\s*$'
}

function Run-FreshCheck($arch, $name) {
    $check = Start-Check $arch $name 4
    try {
        if (!$check.Process.WaitForExit(18000)) {
            Report "$name FAIL (fresh workload timed out)"
            if (!$check.Process.HasExited) { $check.Process.Kill() }
            $null = $check.Process.WaitForExit(1000)
        }
        Write-CheckResult $check
        $check
    } finally {
        if (!$check.Process.HasExited) { $check.Process.Kill() }
    }
}

function Get-Fps($check) {
    $sample = [regex]::Match([string]$check.Output, '(?m)^frames \d+ \(([0-9.]+) fps')
    if ($sample.Success) {
        return [double]::Parse($sample.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture)
    }
    return 0.0
}

function Write-CheckResult($check) {
    $check.Output = Get-Content -LiteralPath $check.Out -Raw -ErrorAction SilentlyContinue
    $check.Errors = Get-Content -LiteralPath $check.Err -Raw -ErrorAction SilentlyContinue
    Report "$($check.Name) exit=$($check.Process.ExitCode)"
    foreach ($line in (($check.Output + "`n" + $check.Errors) -split '\r?\n')) {
        if ($line -match '^D3D12 device lost|^\[(PASS|FAIL)\]|^frames |^Triton scheduler (wait|timing|relay):') {
            Report "  $line"
        }
    }
}

$schedulerOptions = 'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_SCHEDULER_SINGLE_MARKER',
    'VGPU_D3D12_ASYNC_PRESENT_COPY','VGPU_D3D12_DRAIN_FENCE_RELAY'
foreach ($option in $schedulerOptions) {
    Remove-Item -LiteralPath "Env:$option" -ErrorAction SilentlyContinue
}
if ($DrainFenceRelay) { $env:VGPU_D3D12_DRAIN_FENCE_RELAY = '1' }
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'
$status = 0

try {
    $activeSeconds = if ($DrainFenceRelay) { 60 } else { 20 }
    foreach ($arch in 'x64', 'x86') {
        $children += Start-Check $arch "active-$arch" $activeSeconds
    }
    $ready = [System.Diagnostics.Stopwatch]::StartNew()
    while (@($children | Where-Object { !(Has-SchedulerPath $_) }).Count -ne 0) {
        if ($ready.Elapsed.TotalSeconds -ge 8 -or @($children | Where-Object { $_.Process.HasExited }).Count) {
            throw 'Both workloads must queue scheduler fences before restarting the adapter.'
        }
        Start-Sleep -Milliseconds 50
    }
    Report 'Both scheduler workloads are running. Restarting the display adapter once.'
    $restartOptions = @{
        FilePath = "$env:SystemRoot\System32\pnputil.exe"
        ArgumentList = ('/restart-device "{0}"' -f $adapter.PNPDeviceID)
        PassThru = $true
    }
    if ($ElevateRestartOnly -and !$isAdmin) {
        $restartOptions.Verb = 'RunAs'
    } else {
        $restartOptions.RedirectStandardOutput = Join-Path $folder 'pnputil.out.txt'
        $restartOptions.RedirectStandardError = Join-Path $folder 'pnputil.err.txt'
    }
    $restart = Start-Process @restartOptions
    $null = $restart.Handle
    if (!$restart.WaitForExit(30000)) {
        throw 'The adapter restart did not return within 30 seconds.'
    }
    Report "PnP restart exit=$($restart.ExitCode)"
    if ($restart.ExitCode -ne 0) {
        throw "The adapter restart returned $($restart.ExitCode). See the pnputil log."
    }
    $health = Get-PnpDevice -InstanceId $adapter.PNPDeviceID
    Report "Adapter status=$($health.Status)"
    if ($health.Status -ne 'OK') {
        throw "The adapter did not return to OK status."
    }

    $leave = [System.Diagnostics.Stopwatch]::StartNew()
    while (@($children | Where-Object { !$_.Process.HasExited }).Count -and $leave.Elapsed.TotalSeconds -lt 20) {
        Start-Sleep -Milliseconds 100
    }
    foreach ($check in $children) {
        if (!$check.Process.HasExited) {
            Report "$($check.Name) FAIL (old workload remained stuck after restart)"
            $status = 1
            $check.Process.Kill()
            $null = $check.Process.WaitForExit(1000)
        }
        Write-CheckResult $check
        if ($check.Process.ExitCode -ne 3 -or $check.Output -notmatch '(?m)^D3D12 device lost at ') {
            Report "$($check.Name) did not report a clean device-loss exit."
            $status = 1
        }
    }

    foreach ($arch in 'x64', 'x86') {
        $check = Run-FreshCheck $arch "fresh-$arch"
        $freshPassed = (Passed-Workload $check) -and (Has-SchedulerPath $check)
        if ($DrainFenceRelay) {
            $freshPassed = $freshPassed -and
                $check.Errors -match '(?m)^Triton scheduler relay: queued=[1-9]\d* published=[1-9]\d* busy=\d+ failed=0\s*$'
        } elseif ($DirectFence) {
            $freshPassed = $freshPassed -and
                $check.Errors -notmatch '(?m)^Triton scheduler wait:.*using synchronous drain'
        } else {
            $freshPassed = $freshPassed -and
                $check.Errors -match '(?m)^Triton scheduler timing: queued=[1-9]\d* relayed=[1-9]\d* fallback_busy=\d+ fallback_disabled=0 fallback_failed=0 timeouts=0 native_signals=0 relay=threadpool\s*$' -and
                $check.Errors -match '(?m)^Triton scheduler timing: marker_slots=8 peak_pending=[1-8]\s*$' -and
                $check.Errors -match '(?m)^Triton scheduler timing: present_batches=[1-9]\d* present_copy=drain\s*$' -and
                $check.Errors -notmatch '(?m)^Triton scheduler wait: WDDM signal failed'
        }
        if (!$freshPassed) {
            Report "$($check.Name) did not pass the final fence, frame capture and scheduler checks."
            $status = 1
        }

        if ($DirectFence) {
            $env:VGPU_D3D12_SCHEDULER_WAIT = '0'
            try {
                $control = Run-FreshCheck $arch "synchronous-$arch"
            } finally {
                Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT -ErrorAction SilentlyContinue
            }
            $directFps = Get-Fps $check
            $controlFps = Get-Fps $control
            if (!(Passed-Workload $control) -or (Has-SchedulerPath $control) -or
                $directFps -le 0 -or $controlFps -le 0) {
                Report "$arch comparison failed to establish a valid synchronous control."
                $status = 1
            } else {
                Report ('{0} comparison FPS: direct={1:F1} synchronous={2:F1} change={3:+0.0;-0.0;0.0}%' -f
                    $arch, $directFps, $controlFps, (100 * ($directFps / $controlFps - 1)))
            }
        }
    }
} catch {
    Report "FAIL ($($_.Exception.Message))"
    $status = 1
} finally {
    foreach ($check in $children) {
        if (!$check.Process.HasExited) { $check.Process.Kill() }
    }
}
Report "RecoveryExitCode=$status"
exit $status
