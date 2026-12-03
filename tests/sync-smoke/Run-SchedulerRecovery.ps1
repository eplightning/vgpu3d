$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this check as Administrator so it can restart the VirtIO display adapter.'
}

$driverVersion = '1.0.26335.2411'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $driverVersion
} | Select-Object -First 1
if (!$adapter -or $adapter.ConfigManagerErrorCode -ne 0) {
    throw "Expected a healthy VirtIO GPU adapter with driver $driverVersion."
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-scheduler-recovery-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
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
        RedirectStandardOutput = $stdout
        RedirectStandardError = $stderr
    }
    $process = Start-Process @options
    $null = $process.Handle
    [pscustomobject]@{ Name = $name; Process = $process; Out = $stdout; Err = $stderr; Output = $null; Errors = $null }
}

function Has-Relay($check) {
    (Get-Content -LiteralPath $check.Err -Raw -ErrorAction SilentlyContinue) -match '(?m)^Triton scheduler wait: first host marker relayed'
}

function Write-CheckResult($check) {
    $check.Output = Get-Content -LiteralPath $check.Out -Raw -ErrorAction SilentlyContinue
    $check.Errors = Get-Content -LiteralPath $check.Err -Raw -ErrorAction SilentlyContinue
    Report "$($check.Name) exit=$($check.Process.ExitCode)"
    foreach ($line in (($check.Output + "`n" + $check.Errors) -split '\r?\n')) {
        if ($line -match '^D3D12 device lost|^\[(PASS|FAIL)\]|^frames |^Triton scheduler (wait|timing):') {
            Report "  $line"
        }
    }
}

Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_SCHEDULER_SINGLE_MARKER,
    Env:VGPU_D3D12_ASYNC_PRESENT_COPY -ErrorAction SilentlyContinue
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'
$status = 0

try {
    foreach ($arch in 'x64', 'x86') {
        $children += Start-Check $arch "active-$arch" 20
    }
    $ready = [System.Diagnostics.Stopwatch]::StartNew()
    while (@($children | Where-Object { !(Has-Relay $_) }).Count -ne 0) {
        if ($ready.Elapsed.TotalSeconds -ge 8 -or @($children | Where-Object { $_.Process.HasExited }).Count) {
            throw 'Both scheduler workloads must relay a marker before restarting the adapter.'
        }
        Start-Sleep -Milliseconds 50
    }
    Report 'Both scheduler workloads are running. Restarting the display adapter once.'
    $restartOptions = @{
        FilePath = "$env:SystemRoot\System32\pnputil.exe"
        ArgumentList = ('/restart-device "{0}"' -f $adapter.PNPDeviceID)
        PassThru = $true
        RedirectStandardOutput = Join-Path $folder 'pnputil.out.txt'
        RedirectStandardError = Join-Path $folder 'pnputil.err.txt'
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
        $check = Start-Check $arch "fresh-$arch" 4
        $children += $check
        if (!$check.Process.WaitForExit(18000)) {
            Report "$($check.Name) FAIL (fresh workload timed out)"
            $status = 1
            $check.Process.Kill()
            $null = $check.Process.WaitForExit(1000)
        }
        Write-CheckResult $check
        if ($check.Process.ExitCode -ne 0 -or
            $check.Output -notmatch '(?m)^\[PASS\] final D3D12 fence:' -or
            $check.Output -notmatch '(?m)^\[PASS\] mixed-frame captures: 0 of [1-9]\d*\s*$' -or
            $check.Errors -notmatch '(?m)^Triton scheduler timing: queued=[1-9]\d* relayed=[1-9]\d* fallback_busy=\d+ fallback_disabled=0 fallback_failed=0 timeouts=0 native_signals=0 relay=threadpool\s*$' -or
            $check.Errors -notmatch '(?m)^Triton scheduler timing: marker_slots=8 peak_pending=[1-8]\s*$' -or
            $check.Errors -notmatch '(?m)^Triton scheduler timing: present_batches=[1-9]\d* present_copy=drain\s*$' -or
            $check.Errors -match '(?m)^Triton scheduler wait: WDDM signal failed' -or
            !(Has-Relay $check)) {
            Report "$($check.Name) did not pass the final fence, frame capture and marker relay checks."
            $status = 1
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
