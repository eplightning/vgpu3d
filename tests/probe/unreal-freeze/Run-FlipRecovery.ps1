$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Start as a normal desktop user. Only recording and adapter restart elevate.'
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2529' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected healthy VirtIO GPU driver 1.0.26335.2529.' }
function Get-Game {
    Get-Process -Name GravityMark -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sessionId }
}
$sessionId = (Get-Process -Id $PID).SessionId
if (Get-Game) { throw 'Close GravityMark first.' }
Write-Host 'This runs GravityMark twice. The second run includes one display adapter restart. Save other work first.'
$image = Get-Item -LiteralPath ((Read-Host 'Path to the GravityMark Vulkan windowed .bat, .cmd or .exe').Trim().Trim('"'))
if ($image.Extension -notin '.exe','.cmd','.bat') { throw 'Expected a launcher file.' }
$ready = Join-Path $env:TEMP ('vgpu-flip-' + [guid]::NewGuid().ToString('N') + '.ready')
$rec = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds 120 -PresentRoute -FlipCheck -ReadyFile "{1}"' -f $rec,$ready
$worker = Start-Process "$PSHOME\powershell.exe" -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
function Note([string]$Text) {
    Write-Host $Text
    Add-Content -LiteralPath (Join-Path $folder 'recovery.txt') -Value "$([DateTime]::UtcNow.ToString('o')) $Text" -Encoding UTF8
}
function Test-Present([string]$Label, [string]$Arch, [switch]$Terminate) {
    $seconds = if ($Terminate) { 30 } else { 4 }
    $output = Join-Path $folder "$Label.stdout.txt"
    $test = Start-Process (Join-Path $PSScriptRoot "tearcheck-$Arch.exe") -ArgumentList "$seconds 80 0 3 0 0" -WorkingDirectory $folder -PassThru -NoNewWindow -RedirectStandardOutput $output -RedirectStandardError (Join-Path $folder "$Label.stderr.txt")
    $null = $test.Handle
    Note "$Label PID=$($test.Id)"
    if ($Terminate) {
        Start-Sleep -Milliseconds 2800
        if ($test.HasExited) { throw "$Label exited before termination." }
        $test.Kill()
    }
    if (!$test.WaitForExit(12000)) { throw "$Label did not exit in time." }
    Note "$Label exit=$($test.ExitCode)"
    if (!$Terminate -and ($test.ExitCode -ne 0 -or (Get-Content $output -Raw) -notmatch 'captures \d+: red [1-9]\d*, blue [1-9]\d*, mixed 0, mostly-other 0')) {
        Note "$Label needs review. Check pixel counts and exit status."
    }
}
function Start-Game([string]$Mode) {
    if (Get-Game) { throw 'Another GravityMark process is still present.' }
    if ($Mode -eq 'sync') { $env:VGPU_FLIP_SYNC = '1' }
    else { Remove-Item Env:VGPU_FLIP_SYNC -ErrorAction SilentlyContinue }
    $options = @{ FilePath=$image.FullName; WorkingDirectory=$image.DirectoryName; PassThru=$true }
    if ($image.Extension -ne '.exe') {
        $options.FilePath = $env:ComSpec
        $options.NoNewWindow = $true
        $options.ArgumentList = '/d /s /c ""{0}""' -f $image.FullName
    }
    $launcher = Start-Process @options
    Note "$Mode launcher PID=$($launcher.Id)"
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep -Milliseconds 300
        $game = Get-Game | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
    } while (!$game -and $timer.Elapsed.TotalSeconds -lt 20)
    if (!$game) { throw 'No GravityMark window found.' }
    $null = $game.Handle
    Note "$Mode GravityMark PID=$($game.Id)"
    Start-Sleep -Seconds 22
    if ($game.HasExited) { throw "$Mode stopped before sampling finished." }
    return $game
}
$original = $env:VGPU_FLIP_SYNC
try {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path $ready) -and !$worker.HasExited -and $clock.Elapsed.TotalSeconds -lt 20) { Start-Sleep -Milliseconds 100 }
    if (!(Test-Path $ready)) { throw 'Recorder did not start.' }
    $folder = (Get-Content $ready -Raw).Trim()
    Note "Results in $folder"
    Remove-Item Env:VGPU_FLIP_SYNC -ErrorAction SilentlyContinue
    Test-Present 'terminate-x64' 'x64' -Terminate
    Test-Present 'close-x86' 'x86'
    $syncGame = Start-Game 'sync'
    Note 'Closing the synchronous run. Close its window normally if needed.'
    $null = $syncGame.CloseMainWindow()
    if (!$syncGame.WaitForExit(15000)) { throw 'Synchronous game did not exit.' }
    Note "sync exit=$($syncGame.ExitCode)"
    $relayGame = Start-Game 'relay'
    Note 'Approve the adapter restart now.'
    $restart = Start-Process "$env:SystemRoot\System32\pnputil.exe" -ArgumentList ('/restart-device "{0}"' -f $adapter.PNPDeviceID) -Verb RunAs -PassThru -WindowStyle Hidden
    if (!$restart.WaitForExit(30000)) { throw 'PnP restart timed out.' }
    Note "Restart exit=$($restart.ExitCode)"
    if ($restart.ExitCode -ne 0) { throw 'Adapter restart failed.' }
    Start-Sleep -Seconds 3
    $status = Get-PnpDevice -InstanceId $adapter.PNPDeviceID
    Note "Adapter=$($status.Status) GravityMark exited=$($relayGame.HasExited)"
    if ($status.Status -ne 'OK') { throw 'Adapter is not ready.' }
    if (!$relayGame.HasExited) {
        Note 'Close the game or dismiss its device-loss dialog if still visible.'
        $null = $relayGame.CloseMainWindow()
    }
    Test-Present 'fresh-x64' 'x64'
    Test-Present 'fresh-x86' 'x86'
    Note "GravityMark exited after recovery=$($relayGame.HasExited)"
} catch {
    if ($folder) { Note "ERROR $_" }
    throw
} finally {
    $env:VGPU_FLIP_SYNC = $original
    if ($folder) {
        Note 'Waiting for the recorder to finish.'
        if (!$worker.WaitForExit(200000) -or $worker.ExitCode -ne 0) { Note 'Recorder incomplete' }
        Note "Copy the complete results folder $folder"
    }
    Remove-Item $ready -ErrorAction SilentlyContinue
    $worker.Dispose()
}
