$ErrorActionPreference = 'Stop'
$version = '1.0.26335.2487'
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-d3d11-default-smoke-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}

$powerShell = Join-Path $PSHOME 'powershell.exe'
$interop = Join-Path $PSScriptRoot 'Run-ExplicitFenceInterop.ps1'
$desktop = Join-Path $PSScriptRoot 'Capture-DesktopFence.ps1'
Report "Results in $folder"

& $powerShell -NoProfile -ExecutionPolicy Bypass -File $interop -PrivateImport -CheckDefaultHistory -DriverVersion $version -ResultDirectory (Join-Path $folder 'interop')
$result = $LASTEXITCODE
Report "InteropExit=$result"
if ($result -eq 0) {
    & $powerShell -NoProfile -ExecutionPolicy Bypass -File $desktop -Mode on -DriverVersion $version -CleanDefaults -Seconds 10 -ResultDirectory (Join-Path $folder 'desktop')
    $result = $LASTEXITCODE
    Report "DesktopExit=$result"
}
Report "Copy the entire $folder folder to /shared."
exit $result
