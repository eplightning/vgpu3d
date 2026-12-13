param(
    [ValidateRange(20, 1800)][int]$Seconds = 180,
    [switch]$Recover,
    [switch]$PresentRoute,
    [switch]$FlipCheck,
    [string]$ReadyFile,
    [string]$ImageName,
    [switch]$RestartBarAdapter
)

$ErrorActionPreference = 'Stop'
$provider = '{a7ed71db-3f75-4d45-934a-70160924db8e}'
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this launcher as administrator.'
}

function NowUtc { [DateTime]::UtcNow.ToString('o') }

function Record([string]$File, [string]$Message) {
    Add-Content -LiteralPath (Join-Path $folder $File) -Value "$(NowUtc) $Message" -Encoding UTF8
}

function Finish-Capture {
    $etl = Join-Path $folder 'blt-import.etl'
    $nativeLog = Join-Path $folder 'recorder.txt'
    if (Test-Path -LiteralPath $etl) {
        & tracerpt.exe $etl -of XML -o (Join-Path $folder 'blt-import.xml') -lr -y |
            Out-File -LiteralPath $nativeLog -Append
        Record 'summary.txt' "DecodeExitCode=$LASTEXITCODE"
    }

    $metadata = Get-Content -LiteralPath (Join-Path $folder 'run.json') -Raw | ConvertFrom-Json
    $since = ([DateTimeOffset]::Parse([string]$metadata.StartUtc)).LocalDateTime
    $eventFilters = @(
        @{LogName='System'; StartTime=$since; Id=4101,41,219,6008},
        @{LogName='Application'; StartTime=$since; Id=1000,1001,1002}
    )
    foreach ($filter in $eventFilters) {
        Get-WinEvent -FilterHashtable $filter -MaxEvents 30 -ErrorAction SilentlyContinue |
            Select-Object TimeCreated, ProviderName, Id, Message |
            Format-List | Out-File -LiteralPath (Join-Path $folder 'windows-events.txt') -Append
    }
    Write-Host "Copy the whole $folder folder back to /shared."
}

if ($Recover) {
    $latest = Get-ChildItem -LiteralPath $desktop -Directory -Filter 'vgpu-unreal-freeze-*' |
        Sort-Object Name -Descending | Select-Object -First 1
    if (!$latest) { throw 'No Unreal freeze capture exists on the desktop.' }
    $folder = $latest.FullName
    $metadata = Get-Content -LiteralPath (Join-Path $folder 'run.json') -Raw | ConvertFrom-Json
    & logman.exe stop $metadata.Session -ets |
        Out-File -LiteralPath (Join-Path $folder 'recorder.txt') -Append
    Record 'summary.txt' 'Recovery requested after capture'
    Finish-Capture
    exit
}

$presentMon = Join-Path $PSScriptRoot 'PresentMon.exe'
if (Test-Path -LiteralPath $presentMon) {
    Add-Type -Namespace Vgpu -Name FreezeWindow -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern System.IntPtr GetForegroundWindow();
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern uint GetWindowThreadProcessId(System.IntPtr window, out uint pid);
'@
}

$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -in '1.0.26335.2501','1.0.26335.2502','1.0.26335.2503','1.0.26335.2504','1.0.26335.2505','1.0.26335.2506','1.0.26335.2507','1.0.26335.2508','1.0.26335.2509','1.0.26335.2511','1.0.26335.2512','1.0.26335.2513','1.0.26335.2514','1.0.26335.2515','1.0.26335.2516','1.0.26335.2517','1.0.26335.2518','1.0.26335.2519','1.0.26335.2520','1.0.26335.2521','1.0.26335.2522','1.0.26335.2526','1.0.26335.2527','1.0.26335.2528','1.0.26335.2529','1.0.26335.2530','1.0.26335.2531','1.0.26335.2532','1.0.26335.2533','1.0.26335.2534','1.0.26335.2535','1.0.26335.2536','1.0.26335.2537','1.0.26335.2538','1.0.26335.2540','1.0.26335.2541' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on a .2501 through .2522, .2526 through .2538 or .2540 through .2541 diagnostic build.' }

$prefix = if ($FlipCheck) { 'vgpu-flip' } else { 'vgpu-unreal-freeze' }
$folder = Join-Path $desktop ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $prefix,(Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$session = "VgpuUnrealImport-$PID"
$startUtc = NowUtc
@{StartUtc=$startUtc; Session=$session; DriverVersion=$adapter.DriverVersion;
    Qpc=[Diagnostics.Stopwatch]::GetTimestamp(); QpcFrequency=[Diagnostics.Stopwatch]::Frequency} |
    ConvertTo-Json | Set-Content -LiteralPath (Join-Path $folder 'run.json') -Encoding UTF8
Record 'summary.txt' ("Driver={0} mode={1}x{2}@{3} duration={4}s" -f $adapter.DriverVersion,
    $adapter.CurrentHorizontalResolution,$adapter.CurrentVerticalResolution,$adapter.CurrentRefreshRate,$Seconds)
$etl = Join-Path $folder 'blt-import.etl'
$nativeLog = Join-Path $folder 'recorder.txt'
$providers = Join-Path $folder 'providers.txt'
$lines = @("$provider 0x0 0x4")
if ($PresentRoute) { $lines += '{44174f85-a3cd-4358-983a-93988331fb78} 0x0 0x4' }
$lines | Set-Content -LiteralPath $providers -Encoding ASCII
$traceMB = if ($FlipCheck -and $Seconds -gt 100) { 192 } else { 64 }
$start = & logman.exe start $session -pf $providers -bs 32 -nb 4 16 -ft 1 -f bincirc -max $traceMB -o $etl -ets
$code = $LASTEXITCODE
$start | Out-File -LiteralPath $nativeLog
if ($code -ne 0) { throw "Logman could not start the trace. See $nativeLog." }

$presentRecorder = $null
if (Test-Path -LiteralPath $presentMon) {
    $argsLine = '--qpc_time --v2_metrics --no_console_stats --timed {0} --terminate_after_timed --session_name "{1}" --output_file "{2}"' -f
        $Seconds,"$session-Presents",(Join-Path $folder 'presents.csv')
    if ($FlipCheck) { $argsLine = $argsLine.Replace('--v2_metrics', '--v1_metrics') }
    try {
        $presentRecorder = Start-Process -FilePath $presentMon -ArgumentList $argsLine -PassThru -NoNewWindow `
            -RedirectStandardOutput (Join-Path $folder 'presentmon.stdout.txt') `
            -RedirectStandardError (Join-Path $folder 'presentmon.stderr.txt')
        $null = $presentRecorder.Handle
        Record 'summary.txt' "PresentMon pid=$($presentRecorder.Id)"
    } catch {
        Record 'summary.txt' "PresentMon startup failed: $_"
    }
}
$ownSession = (Get-Process -Id $PID).SessionId
$seen = @{}
$previous = ''
$previousForeground = 0
$clock = [Diagnostics.Stopwatch]::StartNew()
Write-Host "Capture armed for $Seconds seconds in $folder"
try {
    if ($ReadyFile) { Set-Content -LiteralPath $ReadyFile -Value $folder -Encoding UTF8 }
    else { Write-Host 'Start the benchmark normally now. The recorder stops by itself.' }
    $restartSeen = $false
    $barRestartLog = Join-Path $folder 'bar-stop.stdout.txt'
    while ($clock.Elapsed.TotalSeconds -lt $Seconds) {
        if ($RestartBarAdapter -and !$restartSeen -and (Test-Path -LiteralPath $barRestartLog)) {
            $barOutput = [string](Get-Content -LiteralPath $barRestartLog -Raw -ErrorAction SilentlyContinue)
            if ($barOutput -match 'Visible BAR buffer held for adapter restart') {
                $restartSeen = $true
                Record 'summary.txt' 'Restarting VirtIO GPU during legacy BAR presents'
                $restartOutput = & pnputil.exe /restart-device $adapter.PNPDeviceID
                $restartExit = $LASTEXITCODE
                $restartOutput | Out-File -LiteralPath (Join-Path $folder 'bar-restart.txt') -Encoding UTF8
                Record 'summary.txt' "BAR adapter restart exit=$restartExit"
                "ExitCode=$restartExit" | Add-Content -LiteralPath (Join-Path $folder 'bar-restart.txt') -Encoding UTF8
            }
        }
        Record 'heartbeat.txt' ('alive elapsed={0:F1}s' -f $clock.Elapsed.TotalSeconds)
        $foreground = 0
        if ($presentRecorder) {
            [uint32]$foregroundPid = 0
            $null = [Vgpu.FreezeWindow]::GetWindowThreadProcessId(
                [Vgpu.FreezeWindow]::GetForegroundWindow(), [ref]$foregroundPid)
            $foreground = $foregroundPid
            if ($foreground -ne $previousForeground) {
                $renderer = Get-Process -Id $foreground -ErrorAction SilentlyContinue
                Record 'processes.txt' "foreground=$($renderer.ProcessName):$foreground"
                $previousForeground = $foreground
            }
        }
        $processes = @(Get-Process | Where-Object {
            $_.SessionId -eq $ownSession -and (
                $_.ProcessName -eq 'dwm' -or
                $_.Id -eq $foreground -or
                $_.ProcessName -like '*Elemental*' -or
                $_.ProcessName -like '*-Win64-Shipping' -or
                $_.ProcessName -like 'UE4-*' -or
                ($ImageName -and $_.ProcessName -eq [IO.Path]::GetFileNameWithoutExtension($ImageName))
            )
        })
        $active = ($processes | ForEach-Object { "$($_.ProcessName):$($_.Id)" }) -join ','
        if ($active -ne $previous) {
            Record 'processes.txt' "active=$active"
            $previous = $active
        }
        foreach ($proc in $processes) {
            $modules = try {
                ($proc.Modules | ForEach-Object ModuleName | Where-Object {
                    $_ -match '^(d3d|dxgi|vulkan|vgpu|vkd3d|dxvk|SteamOverlayVulkanLayer|VkLayer)'
                } | Sort-Object -Unique) -join ','
            } catch { '<module list unavailable>' }
            if ($seen[$proc.Id] -ne $modules) {
                Record 'processes.txt' "$($proc.ProcessName) pid=$($proc.Id) modules=$modules"
                $seen[$proc.Id] = $modules
            }
        }
        Start-Sleep -Seconds 2
    }
} finally {
    & logman.exe stop $session -ets | Out-File -LiteralPath $nativeLog -Append
    Record 'summary.txt' "Recorder stopped exit=$LASTEXITCODE"
    if ($presentRecorder) {
        if ($presentRecorder.WaitForExit(5000)) {
            Record 'summary.txt' "PresentMon exited code=$($presentRecorder.ExitCode)"
        } else {
            Record 'summary.txt' 'PresentMon still finishing its timed capture'
        }
        $presentRecorder.Dispose()
    }
}
Finish-Capture
