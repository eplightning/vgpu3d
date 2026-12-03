$ErrorActionPreference = 'Stop'
$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2401'
} | Select-Object -First 1
if (!$driver) { throw 'Expected VirtIO GPU driver 1.0.26335.2401.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-vkd3d-marker-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($driver.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

$icd = Join-Path $PSScriptRoot 'vulkan-1.dll'
$stdout = Join-Path $folder 'probe.out.txt'
$stderr = Join-Path $folder 'probe.err.txt'
$options = @{
    FilePath = Join-Path $PSScriptRoot 'Check-Vkd3dMarker.exe'
    ArgumentList = ('"{0}"' -f $icd)
    WorkingDirectory = $folder
    RedirectStandardOutput = $stdout
    RedirectStandardError = $stderr
    PassThru = $true
}
Write-Host "Results in $folder"
$process = Start-Process @options
$null = $process.Handle
if (!$process.WaitForExit(15000)) {
    if (!$process.HasExited) { $process.Kill() }
    $null = $process.WaitForExit(2000)
    'Probe timed out after 15 seconds' | Add-Content -LiteralPath $summary
    $status = 1
} else {
    $status = $process.ExitCode
    "ProbeExitCode=$status" | Add-Content -LiteralPath $summary
}
Get-Content -LiteralPath $stdout,$stderr | Add-Content -LiteralPath $summary
Get-Content -LiteralPath $summary
exit $status
