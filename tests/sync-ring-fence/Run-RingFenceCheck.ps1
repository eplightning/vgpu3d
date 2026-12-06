param([switch]$Gate, [switch]$SchedulerWait, [switch]$DirectPublish, [switch]$D3D12Fence, [switch]$D3D12ToVulkan, [switch]$CrossProcessFence)

$ErrorActionPreference = 'Stop'
$progressVersions = '1.0.26335.2413','1.0.26335.2414','1.0.26335.2415','1.0.26335.2416','1.0.26335.2417'
$legacyVersion = '1.0.26335.2401'
$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*'
} | Select-Object -First 1
if (!$driver) { throw 'VirtIO GPU adapter was not found.' }

if (!$CrossProcessFence -and !$D3D12Fence -and !$D3D12ToVulkan -and !$Gate -and !$SchedulerWait -and $driver.DriverVersion -in $progressVersions) {
    $DirectPublish = $true
}
$versions = if ($D3D12ToVulkan -or $CrossProcessFence) { '1.0.26335.2426','1.0.26335.2427','1.0.26335.2428','1.0.26335.2429','1.0.26335.2430' } elseif ($D3D12Fence) { '1.0.26335.2421','1.0.26335.2422','1.0.26335.2423','1.0.26335.2424','1.0.26335.2425','1.0.26335.2426','1.0.26335.2427','1.0.26335.2428','1.0.26335.2429','1.0.26335.2430' } elseif ($DirectPublish) { $progressVersions } else { $legacyVersion }
if ($driver.DriverVersion -notin $versions) {
    throw "Detected VirtIO GPU driver $($driver.DriverVersion). Expected $($versions -join ' or ') for this check."
}

$desktop = [Environment]::GetFolderPath('Desktop')
$prefix = if ($CrossProcessFence) { 'vgpu-cross-process-fence' } elseif ($D3D12ToVulkan) { 'vgpu-d3d12-to-vulkan' } elseif ($D3D12Fence) { 'vgpu-d3d12-fence-interop' } elseif ($DirectPublish) { 'vgpu-direct-fence-progress' } else { 'vgpu-ring-fence' }
$folder = Join-Path $desktop ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $prefix, (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($driver.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
if ($DirectPublish) {
    $parameters = 'HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D\Parameters'
    $override = Get-ItemProperty -LiteralPath $parameters -Name RefreshRateHz -ErrorAction SilentlyContinue
    "RefreshRateOverrideHz=$($override.RefreshRateHz)" | Add-Content -LiteralPath $summary
    "WmiCurrentRefreshRateHz=$($driver.CurrentRefreshRate)" | Add-Content -LiteralPath $summary
}
$exe = Join-Path $PSScriptRoot 'Check-RingFence.exe'
$icd = Join-Path $PSScriptRoot 'vulkan_virtio_probe.dll'
if ($D3D12Fence -or $D3D12ToVulkan -or $CrossProcessFence) {
    Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
    $env:VN_DEBUG = 'init'
}
$stdout = Join-Path $folder 'probe.out.txt'
$stderr = Join-Path $folder 'probe.err.txt'
$options = @{
    FilePath = $exe
    ArgumentList = if ($CrossProcessFence) { '--cross-process-fence' }
                   elseif ($D3D12ToVulkan) { '--d3d12-to-vulkan' }
                   elseif ($D3D12Fence) { '--d3d12-fence' }
                   elseif ($DirectPublish) { ('"{0}" --direct-publish' -f $icd) }
                   elseif ($SchedulerWait) { ('"{0}" --scheduler-wait' -f $icd) }
                   elseif ($Gate) { ('"{0}" --gate' -f $icd) }
                   else { ('"{0}"' -f $icd) }
    WorkingDirectory = $folder
    PassThru = $true
    RedirectStandardOutput = $stdout
    RedirectStandardError = $stderr
}
Write-Host "Results in $folder"
$process = Start-Process @options
$null = $process.Handle
if (!$process.WaitForExit(30000)) {
    if (!$process.HasExited) { $process.Kill() }
    $null = $process.WaitForExit(2000)
    'Probe timed out after 30 seconds' | Add-Content -LiteralPath $summary
    $status = 1
} else {
    $status = $process.ExitCode
    "ProbeExitCode=$status" | Add-Content -LiteralPath $summary
}
Get-Content -LiteralPath $stdout,$stderr | Add-Content -LiteralPath $summary
if ($CrossProcessFence) {
    foreach ($name in 'child.out.txt','child.err.txt') {
        $log = Join-Path $folder $name
        if (Test-Path -LiteralPath $log) {
            $name | Add-Content -LiteralPath $summary
            Get-Content -LiteralPath $log | Add-Content -LiteralPath $summary
        }
    }
}
Get-Content -LiteralPath $summary
exit $status
