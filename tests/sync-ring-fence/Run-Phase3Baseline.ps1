param([switch]$GateRetest)

$ErrorActionPreference = 'Stop'
$expectedVersion = if ($GateRetest) { '1.0.26335.2449' } else { '1.0.26335.2448' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $expectedVersion -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $expectedVersion." }
Get-ChildItem Env: | Where-Object {
    $_.Name -like 'VN_VGPU_TEST_*' -or
    $_.Name -in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_D3D12_SCHEDULER_WAIT',
                'VGPU_D3D12_ASYNC_PRESENT_COPY','VGPU_D3D12_DRAIN_FENCE_RELAY'
} | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase3-baseline-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$message) {
    Write-Host $message
    Add-Content -LiteralPath $summary -Value $message -Encoding UTF8
}

function Run-Case([string]$name, [string]$program, [string]$arguments, [int]$timeoutMs) {
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $out = Join-Path $directory 'stdout.txt'
    $err = Join-Path $directory 'stderr.txt'
    $options = @{
        FilePath = Join-Path $PSScriptRoot $program
        ArgumentList = $arguments
        NoNewWindow = $true
        PassThru = $true
        WorkingDirectory = $directory
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    Write-Host "Running $name"
    $process = Start-Process @options
    try {
        $null = $process.Handle
        $code = if ($process.WaitForExit($timeoutMs)) { $process.ExitCode } else { -1 }
    } finally {
        if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
        $process.Dispose()
    }
    Report "$name exit=$code"
    $output = [string](Get-Content -LiteralPath $out -Raw)
    $errors = [string](Get-Content -LiteralPath $err -Raw)
    $output | Add-Content -LiteralPath $summary -Encoding UTF8
    $errors | Add-Content -LiteralPath $summary -Encoding UTF8
    [pscustomobject]@{ Exit = $code; Output = $output; Errors = $errors }
}

Report 'Keep the test windows visible for the presentation checks.'
if (!$GateRetest) { Report 'The BLT baseline takes about four minutes.' }
$probeIcd = Join-Path $PSScriptRoot 'vulkan_virtio_probe.dll'
$gate = Run-Case 'same-node-gate' 'Check-RingFence-x64.exe' ('"{0}" --same-node-gate' -f $probeIcd) 15000
$gatePass = $gate.Exit -eq 0 -and $gate.Output -match '(?m)^PASS: a different context completed its transport'
Report "SameNodeGatePass=$gatePass"
$failed = !$gatePass

if ($gatePass) {
    $env:VGPU_D3D12_PRESENT_TIMING = '1'
    $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
    foreach ($arch in 'x64','x86') {
        foreach ($mode in 'drain','async') {
            $env:VGPU_D3D12_ASYNC_PRESENT_COPY = if ($mode -eq 'async') { '1' } else { '0' }
            $result = Run-Case "$arch-d3d12-$mode" "$arch\tearcheck12.exe" '8 80 0 3 0' 22000
            if ($result.Exit -ne 0 -or $result.Output -notmatch '(?m)^\[PASS\] final D3D12 fence:' -or
                $result.Output -notmatch '(?m)^\[PASS\] mixed-frame captures: 0 of [1-9]\d*') {
                $failed = $true
            }
        }
    }
    foreach ($name in 'VGPU_D3D12_PRESENT_TIMING','VGPU_D3D12_SCHEDULER_TIMING','VGPU_D3D12_ASYNC_PRESENT_COPY') {
        Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
    }
} else {
    Report 'Async present comparison skipped because the same-node gate check did not pass.'
}

if (!$GateRetest) {
    foreach ($arch in 'x64','x86') {
        $result = Run-Case "$arch-d3d11-blt-baseline" "$arch\tearcheck.exe" '120 80 0 1 1 0' 140000
        $captures = [regex]::Match($result.Output, '(?m)^captures (\d+): red (\d+), blue (\d+), mixed (\d+), mostly-other (\d+)')
        if ($captures.Success) {
            $usable = [int]$captures.Groups[1].Value - [int]$captures.Groups[5].Value
            Report "$arch BLT baseline usable=$usable mixed=$($captures.Groups[4].Value)"
        } else {
            Report "$arch BLT baseline capture counts unavailable."
            $usable = 0
        }
        if ($result.Exit -ne 0 -or $usable -lt 2000 -or
            $captures.Groups[2].Value -eq '0' -or $captures.Groups[3].Value -eq '0' -or
            $result.Output -notmatch '(?m)^frames .*blt model') {
            $failed = $true
        }
    }
}
Report "ValidationExitCode=$([int]$failed)"
Write-Host "Copy $summary to /shared."
if ($failed) { exit 1 }
