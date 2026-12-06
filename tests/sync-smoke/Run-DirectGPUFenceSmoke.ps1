param([switch]$PresentPair)

$ErrorActionPreference = 'Stop'
$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -in '1.0.26335.2413','1.0.26335.2414','1.0.26335.2415','1.0.26335.2416','1.0.26335.2417','1.0.26335.2418','1.0.26335.2419'
} | Select-Object -First 1
if (!$driver) { throw 'Expected VirtIO GPU driver .2413 through .2419.' }
if ($PresentPair -and ($driver.DriverVersion -ne '1.0.26335.2417' -or $driver.ConfigManagerErrorCode -ne 0)) {
    throw 'Expected a healthy VirtIO GPU adapter with driver 1.0.26335.2417.'
}

$desktop = [Environment]::GetFolderPath('Desktop')
$prefix = if ($PresentPair) { 'vgpu-present-copy-pair' } else { 'vgpu-direct-gpu-fence' }
$folder = Join-Path $desktop ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $prefix, (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
@(
    "DriverVersion=$($driver.DriverVersion)"
    "Display=$($driver.CurrentHorizontalResolution)x$($driver.CurrentVerticalResolution) at $($driver.CurrentRefreshRate) Hz"
) | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Results in $folder. Keep the test windows visible."

function Report($line) {
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
    Write-Host $line
}

Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_ASYNC_PRESENT_COPY -ErrorAction SilentlyContinue
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'
$status = 0
$workloads = 'd3d9-x86', 'd3d12-x86', 'd3d12-x64'
$cases = if ($PresentPair) {
    $env:VGPU_D3D12_PRESENT_TIMING = '1'
    foreach ($workload in $workloads) {
        "$workload-drain"
        "$workload-async"
    }
} else {
    $workloads
}
foreach ($name in $cases) {
    if ($name -like '*-async') {
        $env:VGPU_D3D12_ASYNC_PRESENT_COPY = '1'
    } else {
        Remove-Item Env:VGPU_D3D12_ASYNC_PRESENT_COPY -ErrorAction SilentlyContinue
    }
    $d3d9 = $name -like 'd3d9-*'
    $exe = if ($d3d9) { 'x86\d3d9test.exe' } elseif ($name -like 'd3d12-x86*') { 'x86\tearcheck12.exe' } else { 'x64\tearcheck12.exe' }
    $stdout = Join-Path $folder "$name.out.txt"
    $stderr = Join-Path $folder "$name.err.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot $exe
        WorkingDirectory = $folder
        PassThru = $true
        RedirectStandardOutput = $stdout
        RedirectStandardError = $stderr
    }
    if (!$d3d9) { $options.ArgumentList = '4 80 0 3 0' }
    $process = Start-Process @options
    $null = $process.Handle
    if (!$process.WaitForExit(20000)) {
        if (!$process.HasExited) { $process.Kill() }
        Report "$name FAIL timed out"
        $status = 1
        continue
    }

    $out = Get-Content -LiteralPath $stdout -Raw
    $err = Get-Content -LiteralPath $stderr -Raw
    $direct = $err -match 'first direct GPU fence queued'
    $fallback = $err -match 'Triton scheduler wait:.*using synchronous drain'
    $completed = if ($d3d9) { $out -match '\[PASS\] presented [1-9]\d* frames' }
                 else { $out -match '\[PASS\] final D3D12 fence' }
    $readback = if ($d3d9) { $out -match '(?m)^\[PASS\] readback pixel' }
                else { $out -match '(?m)^\[PASS\] mixed-frame captures: 0 of [1-9]\d*\s*$' }
    $blt = [regex]::Matches([string]$err, '(?m)^Triton present timing:.*\bblt=[1-9]\d*\b[^\r\n]*')
    $passed = $process.ExitCode -eq 0 -and $direct -and !$fallback -and $completed
    if ($PresentPair) {
        $passed = $passed -and $readback -and ($d3d9 -or $blt.Count -gt 0)
    }
    Report "$name pass=$passed exit=$($process.ExitCode) direct=$direct fallback=$fallback completed=$completed readback=$readback bltSamples=$($blt.Count)"
    if (!$passed) { $status = 1 }
    $lines = @($out -split '\r?\n' | Where-Object {
        $_ -match '^\[|^frames |^ExecuteCommandLists:|^Present:|^BackBufferWait:'
    }) + @($err -split '\r?\n' | Where-Object { $_ -match '^Triton scheduler wait:' })
    foreach ($line in $lines) { Report $line }
    if ($PresentPair -and $blt.Count -gt 0) {
        Report ($blt[$blt.Count - 1].Value)
    }
}
"Summary: $summary" | Write-Host
exit $status
