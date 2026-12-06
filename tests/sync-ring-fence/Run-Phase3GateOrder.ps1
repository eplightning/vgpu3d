$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2449' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2449.' }

Get-ChildItem Env: | Where-Object {
    $_.Name -like 'VN_VGPU_TEST_*' -or
    $_.Name -in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES'
} | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase3-gate-order-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$icd = Join-Path $PSScriptRoot 'vulkan_virtio_probe.dll'
$cases = 'same-node-gate','same-node-gate-peer-first',
    'same-node-gate-without-signal','same-node-gate-without-signal-peer-first'
foreach ($case in $cases) {
    $out = Join-Path $folder "$case.out.txt"
    $err = Join-Path $folder "$case.err.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot 'Check-RingFence-x64.exe'
        ArgumentList = ('"{0}" --{1}' -f $icd,$case)
        WorkingDirectory = $folder
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    $process = Start-Process @options
    try {
        $null = $process.Handle
        $code = if ($process.WaitForExit(15000)) { $process.ExitCode } else { -1 }
    } finally {
        if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
        $process.Dispose()
    }
    "$case exit=$code" | Add-Content -LiteralPath $summary -Encoding UTF8
    Write-Host "$case exit=$code"
    foreach ($file in $out,$err) { Get-Content -LiteralPath $file | Add-Content -LiteralPath $summary -Encoding UTF8 }
}
Write-Host "Copy $summary to /shared."
