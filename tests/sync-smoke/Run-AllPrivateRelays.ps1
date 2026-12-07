$ErrorActionPreference = 'Stop'
$role = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if ($role.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Start the batch as your normal desktop user. Approve elevation when prompted.'
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter -or $adapter.DriverVersion -notin '1.0.26335.2492','1.0.26335.2493') {
    throw 'Expected a healthy VirtIO GPU adapter on .2492 for the baseline or .2493 for the full suite.'
}

$version = $adapter.DriverVersion
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-all-private-relays-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$version" | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Saving results to $folder"
$ps = Join-Path $PSHOME 'powershell.exe'
$pass = $true

function Note([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Value $Line -Encoding UTF8
}

if ($version -eq '1.0.26335.2493') {
    $interop = Join-Path $PSScriptRoot 'Run-ExplicitFenceInterop.ps1'
    & $ps -NoProfile -ExecutionPolicy Bypass -File $interop -DriverVersion $version -PrivateImport -CheckDefaultHistory -CheckPrivateRelay -RestartAdapter -D3D12Recovery -ResultDirectory (Join-Path $folder 'interop')
    $exitCode = $LASTEXITCODE
    Note "InteropWithRestartExitCode=$exitCode"
    $pass = $pass -and $exitCode -eq 0

    $d3d12 = Join-Path $PSScriptRoot 'Run-PrivateFenceRelay.ps1'
    & $ps -NoProfile -ExecutionPolicy Bypass -File $d3d12 -ResultDirectory (Join-Path $folder 'd3d12')
    $exitCode = $LASTEXITCODE
    Note "D3D12AndBltExitCode=$exitCode"
    $pass = $pass -and $exitCode -eq 0
} else {
    Note 'Capturing the .2492 desktop baseline.'
}

$capture = Join-Path $PSScriptRoot 'Capture-DesktopFence.ps1'
$desktopResult = Join-Path $folder 'desktop'
& $ps -NoProfile -ExecutionPolicy Bypass -File $capture -Mode on -CleanDefaults -Seconds 10 -DriverVersion $version -ResultDirectory $desktopResult
$exitCode = $LASTEXITCODE
Note "DesktopExitCode=$exitCode"
if ($version -eq '1.0.26335.2493' -and $exitCode -eq 0) {
    $appErrorLog = Join-Path $desktopResult 'app.err.txt'
    $private = Select-String -LiteralPath $appErrorLog -Pattern 'inner completion published from private device' -SimpleMatch -Quiet
    Note "DesktopTestAppPrivateRelay=$private"
    $pass = $pass -and $private
}
Note "OverallPass=$($pass -and $exitCode -eq 0)"
Write-Host "Copy the entire $folder folder to /shared."
if (!$pass -or $exitCode -ne 0) { exit 1 }
