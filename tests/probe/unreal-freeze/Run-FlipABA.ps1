param([switch]$MeasureUsage, [switch]$ResumeB, [ValidateSet('2537','2536','2538')][string]$Install, [string]$ReadyFile, [string]$SwitchLog)
$ErrorActionPreference = 'Stop'
$admin = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
function Display {
    Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
}
function Mode($v) { "$($v.CurrentHorizontalResolution)x$($v.CurrentVerticalResolution)@$($v.CurrentRefreshRate)" }
if ($Install) {
    if (!$admin) { throw 'Driver installation requires elevation.' }
    $watch = @()
    $recording = $false
    $session = "VgpuSwitch-$PID"
    function Write-Switch([string]$message) {
        if ($SwitchLog) { Add-Content -LiteralPath "$SwitchLog.txt" -Value "$([DateTime]::UtcNow.ToString('o')) $message" -Encoding UTF8 }
    }
    function Snapshot([string]$phase) {
        foreach ($term in $watch) {
            try {
                if ($term.HasExited) {
                    Write-Switch "$phase terminal=$($term.Id) exited=$($term.ExitTime.ToUniversalTime().ToString('o')) code=$($term.ExitCode)"
                } else {
                    $term.Refresh()
                    $dll = @($term.Modules | Where-Object ModuleName -match '^(vgpu_d3d11|vulkan_virtio)\.dll$' | ForEach-Object FileName)
                    Write-Switch "$phase terminal=$($term.Id) live window=$($term.MainWindowHandle) modules=$($dll -join ',')"
                }
            } catch { Write-Switch "$phase terminal=$($term.Id) inspection failed $_" }
        }
    }
    if ($SwitchLog) {
        $watch = @(Get-Process -Name WindowsTerminal -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq (Get-Process -Id $PID).SessionId })
        foreach ($term in $watch) { try { $null = $term.Handle } catch { Write-Switch "No process handle for $($term.Id)" } }
        Write-Switch "target=$Install terminals=$($watch.Count)"
        Snapshot before
        & logman.exe start $session -p '{44174f85-a3cd-4358-983a-93988331fb78}' 0x0 0x4 -bs 32 -nb 4 16 -ft 1 -f bincirc -max 32 -o "$SwitchLog.etl" -ets | Out-Null
        $recording = $LASTEXITCODE -eq 0
        Write-Switch "recording=$recording"
    }
    try {
        $current = Display
        if ($current.DriverVersion -ne "1.0.26335.$Install" -or $current.ConfigManagerErrorCode -ne 0) {
            $installer = Join-Path $PSScriptRoot "$Install\install.ps1"
            & "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File $installer
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
        for ($i = 0; $i -lt 30; ++$i) {
            Start-Sleep -Seconds 1
            $v = Display
            if ($v.DriverVersion -eq "1.0.26335.$Install" -and $v.ConfigManagerErrorCode -eq 0 -and $v.CurrentHorizontalResolution) { break }
        }
        if (!$v -or $v.DriverVersion -ne "1.0.26335.$Install" -or $v.ConfigManagerErrorCode -ne 0) { throw 'Driver not active.' }
        if ($SwitchLog) { Start-Sleep -Seconds 4 }
    } finally {
        if ($SwitchLog) {
            Snapshot after
            if ($recording) {
                & logman.exe stop $session -ets | Out-Null
                & tracerpt.exe "$SwitchLog.etl" -of XML -o "$SwitchLog.xml" -lr -y | Out-Null
            }
            foreach ($term in $watch) { $term.Dispose() }
        }
    }
    if (!$ReadyFile) { exit 0 }
    Start-Sleep -Seconds 2
    $duration = if ($Install -eq '2538') { 65 } else { 58 }
    & (Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1') -Seconds $duration -PresentRoute -FlipCheck -ReadyFile $ReadyFile
    exit 0
}
if ($admin) { throw 'Start as a normal desktop user. Approve the installer prompts.' }
if ($PSScriptRoot -match '^\\\\') { throw 'Copy the complete folder to a local Windows disk first.' }
$initial = Display
if (!$ResumeB -and $initial.DriverVersion -ne '1.0.26335.2536') { throw 'Start on .2536.' }
$mode = Mode $initial
if ($ResumeB -and $mode -ne '3840x1960@120') { throw "Expected the A1 display mode 3840x1960@120. Found $mode." }
$sessionId = (Get-Process -Id $PID).SessionId
function Game { Get-Process -Name GravityMark -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sessionId } }
function Check-Closed {
    while ((Game) -or (Get-Process -Name Muck -ErrorAction SilentlyContinue)) {
        $null = Read-Host 'Close GravityMark and Muck normally before switching drivers. Press Enter when closed'
    }
}
Check-Closed
Write-Host "Display $mode. Save other work. Expect a brief blank screen at each driver switch."
if ($ResumeB) { Write-Host 'Keeping the recorded A1. Running B on .2536, then A2 on .2537.' }
if ($MeasureUsage) { Write-Host 'After timings, .2538 records tearcheck and Muck usage before restoring .2536.' }
$image = Get-Item -LiteralPath ((Read-Host 'GravityMark Vulkan windowed 1600x900 launcher (.bat, .cmd or .exe)').Trim().Trim('"'))
if ($image.Extension -notin '.exe','.cmd','.bat') { throw 'Invalid launcher.' }
$folder = Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) ('vgpu-flip-aba-' + (Get-Date -Format yyyyMMdd-HHmmss-fff))
if ($ResumeB) { $folder = Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) 'vgpu-aba-resume' }
$null = New-Item -ItemType Directory -Path $folder -Force
function Note([string]$text) {
    Write-Host $text
    Add-Content -LiteralPath (Join-Path $folder 'sequence.txt') -Value $text -Encoding UTF8
}
function Switch-Driver([string]$version, [string]$ready) {
    Note "Approve .$version setup and capture (installation skipped when already active)"
    $line = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Install {1}' -f $PSCommandPath,$version
    $trace = Join-Path $folder ("switch-$version-" + (Get-Date -Format yyyyMMdd-HHmmss-fff))
    $line += ' -SwitchLog "{0}"' -f $trace
    if ($ready) { $line += ' -ReadyFile "{0}"' -f $ready }
    Start-Process "$PSHOME\powershell.exe" -ArgumentList $line -Verb RunAs -WindowStyle Minimized -PassThru
}
function Run-Gravity {
    $options = @{FilePath=$image.FullName; WorkingDirectory=$image.DirectoryName; PassThru=$true}
    if ($image.Extension -ne '.exe') {
        $options.FilePath = $env:ComSpec
        $options.NoNewWindow = $true
        $options.ArgumentList = '/d /s /c ""{0}""' -f $image.FullName
    }
    $launcher = Start-Process @options
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep -Milliseconds 250
        $game = Game | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
    } until ($game -or $clock.Elapsed.TotalSeconds -gt 15)
    if (!$game) { throw 'GravityMark window missing.' }
    $null = $game.Handle
    Note "GravityMark PID=$($game.Id). Keep it visible. Closing after 40 seconds."
    if ($game.WaitForExit(40000)) { throw 'GravityMark exited early.' }
    $null = $game.CloseMainWindow()
    if (!$game.WaitForExit(6000)) { Note 'Please close GravityMark normally.' }
    Check-Closed
}
function Run-Leg([string]$label, [string]$version) {
    Check-Closed
    $done = Join-Path $folder "$label.done"
    $dest = Join-Path $folder $label
    if ((Test-Path $done) -and (Test-Path (Join-Path $dest 'presents.csv'))) {
        Note "Keeping completed $label"
        return
    }
    if (Test-Path $dest) { Move-Item -LiteralPath $dest -Destination "$dest-partial-$(Get-Date -Format yyyyMMdd-HHmmss-fff)" }
    $ready = Join-Path $folder "$label-$(Get-Date -Format yyyyMMdd-HHmmss-fff).ready"
    $proc = Switch-Driver $version $ready
    $capture = $null
    try {
        while (!$proc.HasExited -and !(Test-Path -LiteralPath $ready)) { Start-Sleep -Milliseconds 250 }
        if (!(Test-Path -LiteralPath $ready)) { throw "No capture for $label. Installer exit $($proc.ExitCode)." }
        Start-Sleep -Milliseconds 200
        $capture = (Get-Content -LiteralPath $ready -Raw).Trim()
        $v = Display
        Note "$label active=$($v.DriverVersion) mode=$(Mode $v)"
        if ($v.DriverVersion -ne "1.0.26335.$version" -or (Mode $v) -ne $mode) { throw 'Driver or display mode changed unexpectedly.' }
        if ($version -eq '2538') {
            $probe = Start-Process (Join-Path $PSScriptRoot 'tearcheck-x64.exe') -ArgumentList '4 80 0 3 0 0' -NoNewWindow -PassThru -WorkingDirectory $folder -RedirectStandardOutput (Join-Path $folder 'tearcheck.txt') -RedirectStandardError (Join-Path $folder 'tearcheck.stderr.txt')
            if (!$probe.WaitForExit(12000)) { throw 'Usage control timed out.' }
            Note "Control PID=$($probe.Id) exit=$($probe.ExitCode)"
            Note 'Launch Muck from Steam NOW. Close it normally after 10 seconds at the menu. Recording for about 60 seconds.'
        } else { Run-Gravity }
    } finally {
        $proc.WaitForExit()
        if ($capture -and (Test-Path -LiteralPath $capture)) {
            Move-Item -LiteralPath $capture -Destination (Join-Path $folder $label)
        }
        if ($proc.ExitCode -eq 3010 -or $proc.ExitCode -eq 3) { $script:needsRestart = $true }
    }
    if ($proc.ExitCode -ne 0 -or !(Test-Path -LiteralPath (Join-Path $folder "$label\presents.csv"))) { throw "Incomplete $label. Exit $($proc.ExitCode)." }
    if ($version -ne '2538') { Measure-Section $label }
    Set-Content -LiteralPath $done -Value $version
}
function Measure-Section([string]$label) {
    $csv = Join-Path $folder "$label\presents.csv"
    $rows = @(Import-Csv -LiteralPath $csv | Where-Object Application -eq 'GravityMark.exe')
    if (!$rows.Count) { throw "No GravityMark samples for $label." }
    $t = [double]$rows[0].TimeInSeconds
    $end = [double]$rows[-1].TimeInSeconds
    if ($end - $t -lt 36) { throw "$label did not cover the required 36 seconds." }
    $section = @($rows | Where-Object { [double]$_.TimeInSeconds -ge ($t + 6) -and [double]$_.TimeInSeconds -lt ($t + 36) })
    $values = @($section | ForEach-Object { [double]$_.msInPresentAPI } | Sort-Object)
    if (!$values.Count) { throw "Empty interval for $label." }
    $median = $values[[int][Math]::Floor($values.Count * 0.5)]
    $p95 = $values[[int][Math]::Floor($values.Count * 0.95)]
    Note ('{0} FPS={1:F2} PresentMedianMs={2:F4} PresentP95Ms={3:F4}' -f $label,($section.Count / 30.0),$median,$p95)
}
Remove-Item Env:VGPU_FLIP_SYNC -ErrorAction SilentlyContinue
$needsRestart = $false
Note "Results in $folder"
function Save-History([string]$phase) {
    try { & (Join-Path $PSScriptRoot 'Terminal-History.ps1') -OutputFile (Join-Path $folder "terminal-$phase.txt") }
    catch { Note "History unavailable $_" }
}
Save-History before
try {
    if (!$ResumeB) { Run-Leg 'A1' '2537' }
    Run-Leg 'B' '2536'
    Run-Leg 'A2' '2537'

    if ($MeasureUsage) { Run-Leg 'Usage' '2538' }
} catch {
    Note ("Stopped at line {0}: {1}" -f $_.InvocationInfo.ScriptLineNumber,$_.Exception.Message)
    throw
} finally {
    if ($needsRestart) { Note 'Windows requested a reboot. Stop here and check the active driver afterward.' }
    elseif ((Display).DriverVersion -ne '1.0.26335.2536') {
        Check-Closed
        $restore = Switch-Driver '2536' ''
        $restore.WaitForExit()
        if ($restore.ExitCode -ne 0 -or (Display).DriverVersion -ne '1.0.26335.2536') { throw 'Check restore. Use 2536\install.ps1 if needed.' }
        Note 'Restored .2536.'
    }
    Save-History after
    Note "Copy the complete folder $folder to the share."
}
