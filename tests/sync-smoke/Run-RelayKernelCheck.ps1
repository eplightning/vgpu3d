param([switch]$Reproduce)

$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2489' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2489.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-relay-kernel-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Saving results to $folder"

foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES',
    'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY','VGPU_D3D12_ASYNC_PRESENT_COPY',
    'VGPU_D3D11_FENCE_TRACE','VGPU_D3D11_SHARED_ORDER','VGPU_D3D11_RESOLVE_HISTORY',
    'VGPU_TEARCHECK_IDLE_SHARED','VGPU_TEARCHECK_BUFFER_SIZE','VGPU_TEARCHECK_COUNTS_ONLY',
    'VGPU_TEARCHECK_WAITABLE') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}

function Report([string]$Message) {
    Write-Host $Message
    Add-Content -LiteralPath $summary -Value $Message -Encoding UTF8
}

function Run-Case([string]$Name, [string]$Image, [string]$Arguments, [int]$TimeoutSec) {
    $out = Join-Path $folder "$Name.stdout.txt"
    $err = Join-Path $folder "$Name.stderr.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot $Image
        ArgumentList = $Arguments
        WorkingDirectory = $folder
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    $process = Start-Process @options
    try {
        $null = $process.Handle
        $pidHex = '{0:x}' -f $process.Id
        Report "Running $Name PID=$($process.Id) (0x$pidHex)"
        if (!$process.WaitForExit($TimeoutSec * 1000)) {
            Report "$Name timed out and is still running. PID=$($process.Id) (0x$pidHex)"
            Report 'Before ending the process, use Task Manager > Details > System (PID 4) > Create live kernel memory dump file > Full live kernel memory dump.'
            Report 'Save the dump and this entire results folder. No termination or adapter restart was requested.'
            throw "Capture the live kernel dump now while PID $($process.Id) is hung."
        }
        $exitCode = $process.ExitCode
        $stdout = [string](Get-Content -LiteralPath $out -Raw)
        $stderr = [string](Get-Content -LiteralPath $err -Raw)
        Report "$Name exit=$exitCode"
        Get-Content -LiteralPath $out,$err | Select-String -Pattern 'PASS|FAIL|BLT pressure|BLT maximum|flush relay queued|inner completion published|first .* fence' |
            ForEach-Object { Report $_.Line }
        [pscustomobject]@{ ExitCode=$exitCode; Stdout=$stdout; Stderr=$stderr }
    } finally {
        $process.Dispose()
    }
}

$pass = $true
try {
    $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
    $control = Run-Case 'x86-d3d9on12-default' 'x86\d3d9test.exe' '--on12' 18
    $pass = $control.ExitCode -eq 0 -and
        $control.Stdout -match '(?m)^\[PASS\] presented ' -and
        $control.Stderr -match '(?m)^Triton scheduler wait: first direct GPU fence queued'

    $env:VGPU_TEARCHECK_BLT_PRESSURE = '1'
    $env:VGPU_TEARCHECK_NO_CAPTURE = '1'
    $env:VGPU_TEARCHECK_FLUSHES = '20'
    foreach ($arch in 'x86','x64') {
        foreach ($mode in 'off','on') {
            $env:VGPU_D3D11_EXPLICIT_FENCE = if ($mode -eq 'on') { '1' } else { '0' }
            $seconds = if ($mode -eq 'on') { 30 } else { 10 }
            $res = Run-Case "$arch-d3d11-relay-$mode" "$arch\Tearcheck-Blt.exe" "$seconds 80 1 1 1 0" ($seconds + 15)
            $armed = $res.Stderr -match '(?m)^Triton explicit fence: flush relay queued'
            $published = $res.Stderr -match '(?m)^Triton explicit fence: inner completion published'
            $frameStats = [regex]::Match($res.Stdout, '(?m)^BLT pressure frames=([1-9][0-9]*) presents_over_1ms=([0-9]+)')
            $underPressure = $frameStats.Success -and [int]$frameStats.Groups[2].Value -gt 0
            $valid = $res.ExitCode -eq 0 -and $underPressure -and
                $res.Stdout -match '(?m)^BLT maximum frame latency=1' -and
                $res.Stdout -notmatch '(?m)^\[FAIL\]' -and
                (($mode -eq 'on' -and $armed -and $published) -or ($mode -eq 'off' -and !$armed))
            Report "$arch-d3d11-relay-$mode pass=$valid pressureObserved=$underPressure armed=$armed published=$published"
            $pass = $pass -and $valid
        }
    }
    if ($Reproduce) {
        $env:VGPU_D3D12_DRAIN_FENCE_RELAY = '1'
        Report 'Starting the known x86 D3D9On12 CPU-relay repro. This is the last case.'
        $repro = Run-Case 'x86-d3d9on12-cpu-relay-repro' 'x86\d3d9test.exe' '--on12' 18
        $usedRelay = $repro.Stderr -match '(?m)^Triton scheduler wait: first inner drain fence relayed'
        Report "Repro returned without a hang. Exit=$($repro.ExitCode) CpuRelayActive=$usedRelay"
    }
} catch {
    Report "$_"
    $pass = $false
} finally {
    Report "ChecksPassed=$pass"
    Write-Host "Copy the entire $folder folder to /shared, and include the kernel dump if captured."
}
if (!$pass) { exit 1 }
