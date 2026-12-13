#Requires -RunAsAdministrator
param([ValidatePattern('^vgpu-recovery-[0-9]{8}-[0-9]{6}-[0-9]{3}$')][string]$Batch)
$ErrorActionPreference = 'Stop'
$start = Get-Date
$dir = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-install-{0:yyyyMMdd-HHmmss}' -f $start)
if ($Batch) { $dir = Join-Path ([Environment]::GetFolderPath('Desktop')) "$Batch\install\trace" }
$null = New-Item -ItemType Directory -Path $dir
function Note([string]$message) {
    $line = "$(Get-Date -Format o) $message"
    Add-Content "$dir\summary.txt" $line -Encoding UTF8
    Write-Host $line
}
function Adapter {
    Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
}
Note "Results in $dir"
$gpu = Adapter
if (!$gpu -or $gpu.ConfigManagerErrorCode) { throw 'Expected a healthy running VirtIO GPU before updating.' }
Note "Previous driver $($gpu.DriverVersion)"
if ([version]$gpu.DriverVersion -ge [version]'1.0.26335.2550') { throw 'Already running this version or newer. No update attempted.' }
& "$PSScriptRoot\Enable-DwmDumps.ps1"
$ps = "$PSHOME\powershell.exe"
& $ps -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\vgpu3d\install.ps1" -SkipInstall
if ($LASTEXITCODE) { throw "Package signing stopped with code $LASTEXITCODE." }
$session = "VgpuInstall$PID"
& logman.exe start $session -p '{44174f85-a3cd-4358-983a-93988331fb78}' 0x0 0x4 -bs 64 -nb 8 64 -ft 1 -o "$dir\switch.etl" -ets
if ($LASTEXITCODE) { throw 'Trace startup failed. No update attempted.' }
try {
    $argsLine = '-NoProfile -ExecutionPolicy Bypass -File "{0}\Trace-Restart.ps1" -Observe -Output "{1}"' -f $PSScriptRoot,$dir
    Start-Process -FilePath $ps -ArgumentList $argsLine -WindowStyle Hidden
    Start-Sleep 2
    Note 'Starting in-place update'
    & pnputil.exe /add-driver "$PSScriptRoot\vgpu3d\vgpu3d.inf" /install | Tee-Object -FilePath "$dir\install.txt"
    $rc = $LASTEXITCODE
    Note "PnP exit=$rc"
    Start-Sleep 20
} finally {
    New-Item "$dir\stop" -ItemType File -Force | Out-Null
    & logman.exe stop $session -ets *> "$dir\stop.log"
    Note "Trace stop exit=$LASTEXITCODE"
}
foreach ($log in 'Application','System') {
    Get-WinEvent -FilterHashtable @{LogName=$log;StartTime=$start} -ErrorAction SilentlyContinue |
        Where-Object { $_.ProviderName -match 'Application Error|Windows Error Reporting|Dwm|Display|Kernel-PnP|DxgKrnl' } |
        Format-List TimeCreated,ProviderName,Id,Message | Out-File "$dir\$log.txt" -Encoding utf8
}
$gpu = Adapter
Note "Driver=$($gpu.DriverVersion) Status=$($gpu.ConfigManagerErrorCode) Refresh=$($gpu.CurrentRefreshRate)"
if ($rc -eq 3010) { throw 'Windows requested a reboot.' }
if ($rc -ne 0) { throw "PnP failed with exit $rc." }
if ($gpu.DriverVersion -ne '1.0.26335.2550' -or $gpu.ConfigManagerErrorCode) { throw 'Could not confirm an active .2550 adapter.' }
Note 'Driver active. Check taskbar, thumbnails and title bars.'
