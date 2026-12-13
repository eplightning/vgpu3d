#Requires -RunAsAdministrator
param([ValidatePattern('^vgpu-recovery-[0-9]{8}-[0-9]{6}-[0-9]{3}$')][string]$Batch, [switch]$Light, [string]$Output, [switch]$Observe, [ValidatePattern('^vgpu-recreate-[0-9]{8}-[0-9]{6}-[0-9]{3}$')][string]$RunName)
$ErrorActionPreference = 'Stop'
if ($Observe) {
    . "$PSScriptRoot\ShellGeometry.ps1"
    $until = [DateTime]::UtcNow.AddSeconds(65)
    $last = ''
    while ([DateTime]::UtcNow -lt $until) {
        $stamp = (Get-Date).ToString('o')
        $text = [ShellGeometry]::Read()
        $pids = Get-Process explorer,dwm -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Name)=$($_.Id)" }
        $text = "$pids`r`n$text"
        if ($text -ne $last -or (Test-Path "$Output\stop")) {
            Add-Content "$Output\geometry.txt" "$stamp`r`n$text" -Encoding UTF8
            $last = $text
        }
        if (Test-Path "$Output\stop") { break }
        Start-Sleep -Milliseconds 250
    }
    return
}
$failure = Join-Path ([Environment]::GetFolderPath('Desktop')) 'vgpu-restart-error.txt'
trap {
    Write-Host "$_" -ForegroundColor Red
    $_ | Out-File $failure -Encoding utf8
    exit 1
}
$gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
if (!$gpu -or $gpu.DriverVersion -ne '1.0.26335.2550' -or $gpu.ConfigManagerErrorCode) { throw 'Expected a running .2550 VirtIO GPU.' }
$xperf = (Get-Command xperf.exe -ErrorAction SilentlyContinue).Source
if (!$xperf) { $xperf = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Windows Performance Toolkit\xperf.exe' }
if (!(Test-Path $xperf)) { throw 'Windows Performance Toolkit xperf is missing. No restart attempted.' }
$start = Get-Date
$dir = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-restart-waits-{0:yyyyMMdd-HHmmss}' -f $start)
if ($Batch) {
    $dir = Join-Path ([Environment]::GetFolderPath('Desktop')) "$Batch\restart\trace"
} elseif ($RunName) {
    $base = Join-Path ([Environment]::GetFolderPath('Desktop')) $RunName
    $dir = Join-Path $base 'trace'
}
$null = New-Item -ItemType Directory -Path $dir
function Note([string]$line) {
    $msg = "$(Get-Date -Format o) $line"
    Write-Host $msg
    Add-Content "$dir\summary.txt" $msg -Encoding UTF8
}
Note "Results in $dir. Driver=$($gpu.DriverVersion) Refresh=$($gpu.CurrentRefreshRate) Hz"
$observerArgs = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Observe -Output "{1}"' -f $PSCommandPath,$dir
$watch = Start-Process "$PSHOME\powershell.exe" -ArgumentList $observerArgs -WindowStyle Hidden -PassThru -RedirectStandardError "$dir\observer-errors.txt"
$session = "VgpuWait$PID"
$kernel = $false
$events = $false
$pnpEvents = $false
$finished = $false
try {
    for ($i=0; $i -lt 60 -and !(Test-Path "$dir\geometry.txt"); $i++) { Start-Sleep -Milliseconds 150 }
    if (!(Test-Path "$dir\geometry.txt")) { throw 'Geometry sampler unavailable. No restart attempted.' }
    Note "Geometry ready. Starting ETW."
    & logman.exe start $session -p '{44174f85-a3cd-4358-983a-93988331fb78}' 0x0 0x4 -bs 64 -nb 8 64 -ft 1 -o "$dir\switch.etl" -ets *> "$dir\events.log"
    $events = $LASTEXITCODE -eq 0
    if (!$events) { throw 'ETW start failed. No restart attempted. See events.log.' }
    & logman.exe start "${session}PnP" -p 'Microsoft-Windows-Kernel-PnP' '0xffffffffffffffff' 5 -bs 64 -nb 8 64 -ft 1 -o "$dir\pnp.etl" -ets *> "$dir\pnp-events.log"
    $pnpEvents = $LASTEXITCODE -eq 0
    if (!$pnpEvents) { Note 'Optional PnP trace unavailable. Using the Windows event log for PnP.' }
    if (!$Light) {
        Note "ETW ready. Starting kernel stack capture."
        & $xperf -on PROC_THREAD+LOADER+CSWITCH -stackwalk CSwitch -buffersize 1024 -minbuffers 64 -maxbuffers 128 -f "$dir\waits.etl" *> "$dir\kernel.log"
        $kernel = $LASTEXITCODE -eq 0
        if (!$kernel) { throw 'Kernel trace could not start. No restart attempted. See kernel.log.' }
    }
    Start-Sleep -Seconds 1
    Note 'Requesting one adapter restart. Capture finishes automatically.'
    $p = Start-Process "$env:SystemRoot\System32\pnputil.exe" -ArgumentList ('/restart-device "{0}"' -f $gpu.PNPDeviceID) -WindowStyle Hidden -PassThru -RedirectStandardOutput "$dir\pnp.txt" -RedirectStandardError "$dir\pnp-error.txt"
    $null = $p.Handle
    if (!$p.WaitForExit(30000)) { throw 'PnP still pending after 30 seconds' }
    Note "PnP exit=$($p.ExitCode)"
    if ($p.ExitCode -ne 0) { throw 'Adapter restart failed' }
    Start-Sleep -Seconds 8
    $finished = $true
} catch {
    Note "ERROR $_"
} finally {
    if ($kernel) { & $xperf -stop *>> "$dir\kernel.log"; Note "Kernel stop=$LASTEXITCODE" }
    if ($pnpEvents) { & logman.exe stop "${session}PnP" -ets *>> "$dir\pnp-events.log"; Note "PnP ETW stop=$LASTEXITCODE" }
    if ($events) { & logman.exe stop $session -ets *>> "$dir\events.log"; Note "ETW stop=$LASTEXITCODE" }
    New-Item -ItemType File -Path "$dir\stop" | Out-Null
    $null = $watch.WaitForExit(2000)
    Note "Capture cleanup finished."
}
if (!$finished) { exit 1 }
Get-WinEvent -FilterHashtable @{LogName='Application','System','Microsoft-Windows-Kernel-PnP/Configuration';StartTime=$start} -ErrorAction SilentlyContinue |
    Where-Object { $_.ProviderName -match 'Display|Dwm|Kernel-PnP|DxgKrnl' -or $_.Message -match 'dwm.exe|explorer.exe|vgpu|VioGpu' } |
    Format-List TimeCreated,Id,ProviderName,Message | Out-File "$dir\events.txt" -Encoding utf8 -Width 500
Note "Done. Copy the entire $dir folder."
