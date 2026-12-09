$ErrorActionPreference = 'Stop'
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$log = Join-Path $desktop ('vgpu-bar-after-restart-{0:yyyyMMdd-HHmmss-fff}.txt' -f (Get-Date))
function Report([string]$Line) {
    Add-Content -LiteralPath $log -Value $Line -Encoding UTF8
    Write-Host $Line
}

$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*'
} | Select-Object -First 1
Report "DriverVersion=$($adapter.DriverVersion) AdapterErrorCode=$($adapter.ConfigManagerErrorCode)"
$overall = $adapter -and $adapter.DriverVersion -eq '1.0.26335.2506' -and $adapter.ConfigManagerErrorCode -eq 0
if ($overall) {
    foreach ($arch in 'x64','x86') {
        Report "Running $arch. Keep the probe window visible."
        $exe = Join-Path $PSScriptRoot "Check-BltReadbackExport-$arch.exe"
        & $exe --present | ForEach-Object { Report $_ }
        $passed = $LASTEXITCODE -eq 0
        Report "$arch visible=$passed exit=$LASTEXITCODE"
        $overall = $overall -and $passed
    }
}
Report "OverallPass=$overall"
Write-Host "Copy this output file to /shared: $log"
if (!$overall) { exit 1 }
