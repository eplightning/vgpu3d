param([switch]$Baseline, [switch]$RestartAdapter,
      [ValidatePattern('^\d+\.\d+\.\d+\.\d+$')][string]$DriverVersion = '1.0.26335.2435')

$ErrorActionPreference = 'Stop'
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-marker-publication-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"ExpectedDriverVersion=$DriverVersion" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report($line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

$shell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$bridge = Join-Path $PSScriptRoot 'Run-BridgeRecovery.ps1'
$status = 0
foreach ($mode in 'MarkerIndependence','OrdinaryFenceWait') {
    $destination = Join-Path $folder $mode
    $argsForProbe = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $bridge,
                      "-$mode", '-DriverVersion', $DriverVersion, '-ResultDirectory', $destination)
    if (!$Baseline) { $argsForProbe += '-RequireIndependentPublication' }
    & $shell @argsForProbe
    Report "$mode exit=$LASTEXITCODE"
    if ($LASTEXITCODE -ne 0) { $status = 1 }
}

if ($RestartAdapter -or !$Baseline) {
    $destination = Join-Path $folder 'SchedulerRecovery'
    $script = Join-Path $PSScriptRoot 'scheduler\Run-SchedulerRecovery.ps1'
    try {
        Report 'Starting the D3D12 throughput and adapter restart check. Approve the elevation prompt.'
        & $shell -NoProfile -ExecutionPolicy Bypass -File $script -DirectFence -ElevateRestartOnly -ExpectedDriverVersion $DriverVersion -ResultDirectory $destination
        Report "SchedulerRecovery exit=$LASTEXITCODE"
        if ($LASTEXITCODE -ne 0) { $status = 1 }
    } catch {
        Report "SchedulerRecovery failed ($($_.Exception.Message))"
        $status = 1
    }
}

foreach ($mode in 'MarkerIndependence','OrdinaryFenceWait','SchedulerRecovery') {
    $part = Join-Path (Join-Path $folder $mode) 'summary.txt'
    if (Test-Path -LiteralPath $part) {
        Add-Content -LiteralPath $summary -Value "[$mode]" -Encoding UTF8
        Get-Content -LiteralPath $part | Add-Content -LiteralPath $summary -Encoding UTF8
    }
}
Report "MarkerPublicationExitCode=$status"
Report "Summary saved to $summary"
exit $status
