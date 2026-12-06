param(
    [ValidateRange(1,16)][int]$Textures = 12,
    [ValidateRange(2,15)][int]$Seconds = 4,
    [ValidateRange(0,240)][int]$Hz = 0
)

$ErrorActionPreference = 'Stop'
$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$driver) { throw 'Expected a working VirtIO GPU display adapter.' }

if (!$Hz) {
    $Hz = if ($driver.CurrentRefreshRate -ge 30 -and $driver.CurrentRefreshRate -le 240) {
        [int]$driver.CurrentRefreshRate
    } else { 120 }
}
if ($Hz -lt 30) { throw 'Specify a frame budget from 30 through 240 Hz.' }

$exe = Join-Path $PSScriptRoot 'Bench-VenusStreaming.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw "Missing $exe" }
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-venus-streaming-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
@(
    "DriverVersion=$($driver.DriverVersion)"
    "Display=$($driver.CurrentHorizontalResolution)x$($driver.CurrentVerticalResolution) at $($driver.CurrentRefreshRate) Hz"
    "TargetFrames=$($Seconds * $Hz) TargetHz=$Hz TexturesPerStreamingFrame=$Textures"
) | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Results in $folder. Keep the test window visible."

Remove-Item Env:VN_DEBUG -ErrorAction SilentlyContinue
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
        $name = "$round-$mode"
        Write-Host "Running $name"
        $stdout = Join-Path $folder "$name.out.txt"
        $stderr = Join-Path $folder "$name.err.txt"
        $options = @{
            FilePath = $exe
            ArgumentList = "$Seconds 1 0 0 $Textures $Hz"
            WorkingDirectory = $folder
            PassThru = $true
            RedirectStandardOutput = $stdout
            RedirectStandardError = $stderr
        }
        $process = Start-Process @options
        $null = $process.Handle
        if (!$process.WaitForExit([Math]::Max(30000, 3000 * $Seconds))) {
            if (!$process.HasExited) { $process.Kill() }
            $null = $process.WaitForExit(1000)
            "$name FAIL timed out" | Tee-Object -FilePath $summary -Append
            $status = 1
            continue
        }

        $output = [string](Get-Content -LiteralPath $stdout -Raw)
        $passed = $process.ExitCode -eq 0 -and
            $output -match '(?m)^Streaming allocations=[1-9]\d*' -and
            $output -match '(?m)^\[PASS\] mixed-frame captures: 0 of [1-9]\d*'
        if (!$passed) { $status = 1 }
        "$name pass=$passed exit=$($process.ExitCode)" | Tee-Object -FilePath $summary -Append
        $output -split '\r?\n' | Where-Object {
            $_ -match '^(Vulkan device:|Streaming|Quiet frames:|frames |vkWaitForFences:|\[(PASS|FAIL)\])'
        } | ForEach-Object { "  $_" | Tee-Object -FilePath $summary -Append }
    }
}
"BenchmarkExitCode=$status" | Tee-Object -FilePath $summary -Append
Write-Host "Summary: $summary"
exit $status
