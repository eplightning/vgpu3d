param([string]$Game, [string]$Launcher, [string]$GameArguments)

$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this launcher normally. Only the WPR worker should be elevated.'
}
if (!(Get-Command wpr.exe -ErrorAction SilentlyContinue)) { throw 'wpr.exe is required.' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2445' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2445.' }

if (!$Game) {
    Add-Type -AssemblyName System.Windows.Forms
    $picker = New-Object System.Windows.Forms.OpenFileDialog
    try {
        $picker.Title = 'Select the game executable, Heaven launcher, or SiglusEngine.exe.'
        $picker.Filter = 'Windows programs (*.exe)|*.exe'
        if ($picker.ShowDialog() -ne 'OK') { return }
        $Game = $picker.FileName
    } finally {
        $picker.Dispose()
    }
}
$exe = Get-Item -LiteralPath $Game
$workingDirectory = $exe.DirectoryName
$heavenRenderer = $null
$heavenBrowser = $null
if (!$Launcher) {
    $heavenBin = if ($exe.Directory.Name -eq 'bin') { $exe.DirectoryName } else { Join-Path $exe.DirectoryName 'bin' }
    $heavenConfig = Join-Path (Split-Path -Parent $heavenBin) 'data\launcher\launcher.xml'
    $candidate = Join-Path $heavenBin 'heaven.exe'
    $browser = Join-Path $heavenBin 'browser_x86.exe'
    if ($exe.Name -in 'heaven.exe','browser_x86.exe' -and
        (Test-Path -LiteralPath $heavenConfig -PathType Leaf) -and
        (Test-Path -LiteralPath $candidate -PathType Leaf) -and
        (Test-Path -LiteralPath $browser -PathType Leaf)) {
        $heavenRenderer = (Get-Item -LiteralPath $candidate).FullName
        $heavenBrowser = (Get-Item -LiteralPath $browser).FullName
    }
}

function Get-HeavenRenderer {
    Get-CimInstance Win32_Process -Filter "Name = 'heaven.exe'" |
        Where-Object ExecutablePath -eq $heavenRenderer |
        Select-Object -First 1
}

if ($heavenRenderer) {
    $existing = Get-CimInstance Win32_Process -Filter "Name = 'heaven.exe' OR Name = 'browser_x86.exe'" |
        Where-Object { $_.ExecutablePath -in $heavenRenderer,$heavenBrowser,$exe.FullName }
    if ($existing) { throw 'Close Heaven and its launcher before starting the capture.' }
    $filePath = $heavenBrowser
    $workingDirectory = Split-Path -Parent $heavenBrowser
    $GameArguments = ('-config ../data/launcher/launcher.xml {0}' -f $GameArguments).Trim()
} else {
    if (Get-Process -Name $exe.BaseName -ErrorAction SilentlyContinue) {
        throw "Close $($exe.Name) so the new process inherits the event-mode options."
    }
    if (!$Launcher -and $exe.Name -eq 'SiglusEngine.exe') {
        $Launcher = Join-Path $exe.DirectoryName 'AlphaROMdiE.exe'
    }
    if ($Launcher) {
        $launcherFile = Get-Item -LiteralPath $Launcher
        $filePath = $launcherFile.FullName
        $GameArguments = ('"{0}" {1}' -f $exe.FullName, $GameArguments).Trim()
    } else {
        $filePath = $exe.FullName
    }
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-sync-profile-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$status = Join-Path $folder 'record-status.txt'
$worker = Join-Path $folder 'Record-SyncProfile.ps1'
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Record-SyncProfile.ps1') -Destination $worker
$dwm = Get-Process -Name dwm -ErrorAction SilentlyContinue |
    Where-Object SessionId -eq (Get-Process -Id $PID).SessionId
$gameImage = if ($heavenRenderer) { [IO.Path]::GetFileName($heavenRenderer) } else { $exe.Name }
"DwmPid=$($dwm.Id) GameImage=$gameImage" | Add-Content -LiteralPath $summary -Encoding UTF8

function Stamp([string]$message) {
    $line = '{0:o} qpc={1} frequency={2} {3}' -f [DateTime]::UtcNow,
        [Diagnostics.Stopwatch]::GetTimestamp(), [Diagnostics.Stopwatch]::Frequency, $message
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Invoke-HolProbe([string]$mode) {
    $directory = Join-Path $folder $mode
    $null = New-Item -ItemType Directory -Path $directory
    if ($mode -eq 'baseline') { $env:VGPU_PHASE2_HOL_BASELINE = '1' }
    else { Remove-Item Env:VGPU_PHASE2_HOL_BASELINE -ErrorAction SilentlyContinue }
    $options = @{
        FilePath = Join-Path $PSScriptRoot 'Check-RingFence-x64.exe'
        ArgumentList = '--marker-process'
        WorkingDirectory = $directory
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = Join-Path $directory 'probe.out.txt'
        RedirectStandardError = Join-Path $directory 'probe.err.txt'
    }
    Stamp "$mode probe starting"
    $process = Start-Process @options
    try {
        $null = $process.Handle
        if (!$process.WaitForExit(30000)) { throw "$mode probe timed out." }
        Stamp "$mode probe exit=$($process.ExitCode)"
        if ($process.ExitCode -ne 0) { Write-Warning "$mode probe did not complete." }
    } finally {
        if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
        $process.Dispose()
        foreach ($name in 'probe.out.txt','probe.err.txt','child.out.txt','child.err.txt') {
            $path = Join-Path $directory $name
            if (Test-Path -LiteralPath $path) {
                Add-Content -LiteralPath $summary -Value "[$mode/$name]" -Encoding UTF8
                Get-Content -LiteralPath $path | Add-Content -LiteralPath $summary -Encoding UTF8
            }
        }
    }
}

$wprArgs = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -OutputDirectory "{1}" -OwnerPid {2}' -f $worker,$folder,$PID
$recorder = $null
$heavenStage = $null
try {
    if ($heavenRenderer) {
        $dxvk = Join-Path $PSScriptRoot 'heaven-dxvk'
        if (!(Test-Path -LiteralPath (Join-Path $dxvk 'd3d11.dll')) -or
            !(Test-Path -LiteralPath (Join-Path $dxvk 'dxgi.dll'))) {
            throw 'The capture folder is missing the Heaven DXVK DLLs. Recopy the entire capture folder.'
        }
        $heavenStage = Join-Path $env:LOCALAPPDATA ('vgpu-heaven-profile-' + [Guid]::NewGuid().ToString('N'))
        Write-Host 'Preparing a temporary Heaven copy with the 32-bit DXVK pair.'
        Copy-Item -LiteralPath (Split-Path -Parent $workingDirectory) -Destination $heavenStage -Recurse
        $workingDirectory = Join-Path $heavenStage 'bin'
        Copy-Item -LiteralPath (Join-Path $dxvk 'd3d11.dll'),(Join-Path $dxvk 'dxgi.dll') -Destination $workingDirectory -Force
        $heavenRenderer = Join-Path $workingDirectory 'heaven.exe'
        $heavenBrowser = Join-Path $workingDirectory 'browser_x86.exe'
        $filePath = $heavenBrowser
    }
    $recorder = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $wprArgs -Verb RunAs -WindowStyle Hidden -PassThru
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $status)) {
        if ($recorder.HasExited -or $clock.Elapsed.TotalSeconds -gt 30) {
            throw "WPR did not start. See $folder."
        }
        Start-Sleep -Milliseconds 200
    }
    if ((Get-Content -LiteralPath $status -Raw).Trim() -ne 'RECORDING') {
        throw "WPR did not start. See $folder."
    }
    Get-ChildItem Env: | Where-Object {
        $_.Name -like 'VN_VGPU_TEST_*' -or $_.Name -in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES'
    } | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
    $env:VN_VGPU_TEST_QUEUE_TIMELINE = '1'
    $env:VN_VGPU_TEST_QUEUE_HOST_EVENT = '1'
    $env:VN_VGPU_TEST_QUEUE_TIMELINE_RECHECK = '1'
    $env:VN_VGPU_TEST_QUEUE_MULTI_WAIT = '1'
    $env:VN_VGPU_TEST_QUEUE_SUBMIT_GUARD = '1'
    $env:MESA_LOG = 'file'
    $env:MESA_LOG_LEVEL = 'debug'
    $env:DXVK_LOG_LEVEL = 'info'
    $env:DXVK_LOG_PATH = $folder
    $gameOptions = @{
        FilePath = $filePath
        WorkingDirectory = $workingDirectory
        RedirectStandardOutput = Join-Path $folder 'game.out.txt'
        RedirectStandardError = Join-Path $folder 'game.err.txt'
        NoNewWindow = $true
        PassThru = $true
    }
    if ($GameArguments) { $gameOptions.ArgumentList = $GameArguments }
    Stamp 'event-mode game launch'
    $gameProcess = Start-Process @gameOptions
    Stamp "game launcher pid=$($gameProcess.Id)"
    $gameProcess.Dispose()
    if ($heavenRenderer) {
        Write-Host 'Choose DirectX 11, clear Full Screen, and click Run in Heaven.'
        Write-Host 'The capture will continue automatically as soon as the renderer is ready.'
        $launchClock = [Diagnostics.Stopwatch]::StartNew()
        $renderProcess = Get-HeavenRenderer
        while (!$renderProcess -and $launchClock.Elapsed.TotalSeconds -lt 100) {
            Start-Sleep -Milliseconds 500
            $renderProcess = Get-HeavenRenderer
        }
        if (!$renderProcess) { throw 'Heaven did not start its renderer. Click Run in the Heaven launcher.' }
        $gamePids = [int]$renderProcess.ProcessId
        Stamp "Heaven renderer started pid=$gamePids"
        $readyClock = [Diagnostics.Stopwatch]::StartNew()
        $venusModule = $null
        $probe = Join-Path $PSScriptRoot 'Check-RingFence-x64.exe'
        do {
            $renderApp = Get-Process -Id $gamePids -ErrorAction SilentlyContinue
            if (!$renderApp) { throw 'The Heaven renderer exited before the capture could start.' }
            $moduleList = @(& $probe --graphics-modules $gamePids 2>$null)
            $venusModule = $moduleList | Where-Object { $_ -match '^vulkan_virtio(32)?\.dll=' } | Select-Object -First 1
            if (!$renderApp.MainWindowHandle -or !$venusModule) { Start-Sleep -Milliseconds 500 }
        } until (($renderApp.MainWindowHandle -and $venusModule) -or $readyClock.Elapsed.TotalSeconds -ge 15)
        Stamp "Heaven renderer window=$($renderApp.MainWindowHandle) VenusICD=$([bool]$venusModule)"
        Add-Content -LiteralPath $summary -Value $moduleList -Encoding UTF8
        if (!$venusModule) {
            Write-Warning 'Heaven did not show a loaded Venus ICD. Event-path profiling may be unavailable.'
        }
    } else {
        $null = Read-Host 'Get the game rendering in a window, then press Enter and immediately switch back to the game'
        $gamePids = @(Get-Process -Name $exe.BaseName -ErrorAction SilentlyContinue).Id -join ','
    }
    Stamp "steady-state game start pids=$gamePids"
    Write-Host 'Keep the game rendering in the foreground for the next 25 seconds.'
    Start-Sleep -Seconds 12
    Stamp 'steady-state game end'

    Get-ChildItem Env:VN_VGPU_TEST_* | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
    $env:MESA_LOG_LEVEL = 'error'
    $env:VGPU_PHASE2_HOL_DESKTOP = '1'
    $env:VGPU_PHASE2_HOL_TRACE = '1'
    $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
    Invoke-HolProbe 'baseline'
    Invoke-HolProbe 'held'
    $closePrompt = if ($heavenRenderer) {
        'Close the Heaven renderer and its launcher normally, then press Enter'
    } else {
        'Close the game normally to flush Venus marker counts, then press Enter'
    }
    $null = Read-Host $closePrompt
    Stamp 'game closed'
    $gameLog = Join-Path $folder 'game.err.txt'
    $totals = @(Select-String -LiteralPath $gameLog -Pattern 'Vulkan queue timeline: .*issued=')
    if ($totals.Count) {
        Add-Content -LiteralPath $summary -Value '[Venus queue totals at teardown]' -Encoding UTF8
        $totals.Line | Add-Content -LiteralPath $summary -Encoding UTF8
    } else {
        Write-Warning 'No Venus queue totals reached stderr. The trace will still be saved.'
        Stamp 'No Venus queue totals reached stderr'
    }
} finally {
    if ($recorder) {
        New-Item -ItemType File -Path (Join-Path $folder 'record-stop') -Force | Out-Null
        $null = $recorder.WaitForExit(120000)
        $recorder.Dispose()
    }
    if ($heavenStage -and (Test-Path -LiteralPath $heavenStage)) {
        $running = Get-CimInstance Win32_Process -Filter "Name = 'heaven.exe' OR Name = 'browser_x86.exe'" |
            Where-Object { $_.ExecutablePath -like "$heavenStage\*" }
        if (!$running) {
            Remove-Item -LiteralPath $heavenStage -Recurse -Force -ErrorAction SilentlyContinue
        }
        if (Test-Path -LiteralPath $heavenStage) { Write-Host "Temporary Heaven copy is at $heavenStage." }
    }
    if (Test-Path -LiteralPath $status) { Write-Host (Get-Content -LiteralPath $status -Raw) }
    Write-Host "Copy sync-profile.etl, summary.txt, game.err.txt and any heaven_*.log files from $folder to /shared."
}
