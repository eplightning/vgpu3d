$ErrorActionPreference = 'Stop'

$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$driver -or $driver.DriverVersion -notin '1.0.26335.2416','1.0.26335.2417','1.0.26335.2418') {
    throw 'Expected the working VirtIO GPU driver .2416 through .2418.'
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-venus-alloc-bench-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
$probe = Join-Path $PSScriptRoot 'Bench-VenusAlloc.exe'
$icd = Join-Path $PSScriptRoot 'vulkan_virtio.dll'
$tearcheck = Join-Path $PSScriptRoot 'tearcheck12.exe'
foreach ($file in @($probe, $icd, $tearcheck)) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing $file" }
}

@(
    "DriverVersion=$($driver.DriverVersion)"
    "Display=$($driver.CurrentHorizontalResolution)x$($driver.CurrentVerticalResolution) at $($driver.CurrentRefreshRate) Hz"
    "ProbeIcdSHA256=$((Get-FileHash -LiteralPath $icd).Hash)"
) | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Results in $folder. Keep the test windows visible."

function Invoke-Benchmark($name, $exe, $arguments, $kind) {
    $options = @{
        FilePath = $exe
        ArgumentList = $arguments
        WorkingDirectory = $folder
        PassThru = $true
        RedirectStandardOutput = Join-Path $folder "$name.out.txt"
        RedirectStandardError = Join-Path $folder "$name.err.txt"
    }

    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    $process = Start-Process @options
    $null = $process.Handle
    if (!$process.WaitForExit(20000)) {
        if (!$process.HasExited) { $process.Kill() }
        $null = $process.WaitForExit(1000)
        "$name FAIL timed out" | Tee-Object -FilePath $summary -Append | Write-Host
        return $false
    }
    $watch.Stop()

    $output = [string](Get-Content -LiteralPath $options.RedirectStandardOutput -Raw)
    $passed = $process.ExitCode -eq 0
    if ($kind -eq 'alloc') {
        $passed = $passed -and $output -match '(?m)^PASS: all allocation and bind batches drained'
    } else {
        $passed = $passed -and $output -match '(?m)^\[PASS\] final D3D12 fence:' -and
            $output -match '(?m)^\[PASS\] mixed-frame captures: 0 of [1-9]\d*'
    }
    "$name pass=$passed exit=$($process.ExitCode) wall_ms=$($watch.ElapsedMilliseconds)" |
        Tee-Object -FilePath $summary -Append | Write-Host
    $output -split '\r?\n' | Where-Object {
        $_ -match '^(Venus device:|Private device-local memory:|Allocation call:|Batch median:|PASS:|FAIL:|\[(PASS|FAIL)\]|frames |ExecuteCommandLists:|Present:|BackBufferWait:)'
    } | ForEach-Object { "  $_" | Tee-Object -FilePath $summary -Append | Write-Host }
    return $passed
}

Remove-Item Env:VN_DEBUG, Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_ASYNC_PRESENT_COPY -ErrorAction SilentlyContinue
$status = 0
$round = 0
foreach ($pair in @('async sync', 'sync async')) {
    ++$round
    foreach ($mode in ($pair -split ' ')) {
        if ($mode -eq 'sync') {
            $env:VN_PERF = 'no_async_mem_alloc'
        } else {
            Remove-Item Env:VN_PERF -ErrorAction SilentlyContinue
        }
        $allocArgs = ('"{0}" --bench-allocations' -f $icd)
        if (!(Invoke-Benchmark "$round-$mode-alloc" $probe $allocArgs 'alloc')) { $status = 1 }
        if (!(Invoke-Benchmark "$round-$mode-d3d12" $tearcheck '3 80 0 3 0' 'd3d12')) { $status = 1 }
    }
}
"BenchmarkExitCode=$status" | Tee-Object -FilePath $summary -Append
Write-Host "Summary: $summary"
exit $status
