param([switch]$Recorder, [string]$Directory, [switch]$Handoffs)

$ErrorActionPreference = 'Stop'
if ($Recorder) {
    $statusPath = Join-Path $Directory 'record-status.txt'
    $log = Join-Path $Directory 'recorder.txt'
    $etl = Join-Path $Directory 'triton.etl'
    $session = "VgpuDwmFence-$PID"
    $provider = '{44174f85-a3cd-4358-983a-93988331fb78}'
    $started = $false
    $presentMon = $null
    $result = 'FAILED'
    function Run-RecorderCommand([string]$Program, [string[]]$Arguments) {
        $ErrorActionPreference = 'Continue'
        & $Program @Arguments 2>&1 | Out-File -LiteralPath $log -Encoding UTF8 -Append
        return $LASTEXITCODE
    }
    try {
        if ((Run-RecorderCommand logman.exe @('start',$session,'-p',$provider,'0x0','0x4','-ct','perf','-o',$etl,'-ets')) -ne 0) {
            throw 'Could not start the Triton ETW provider.'
        }
        $started = $true
        $csv = Join-Path $Directory 'presents.csv'
        $presentMonArgs = '--process_name dwm.exe --process_name tearcheck.exe --timed 26 --terminate_after_timed --v1_metrics --qpc_time --no_console_stats --session_name "{0}-present" --output_file "{1}"' -f $session,$csv
        $options = @{
            FilePath = Join-Path $PSScriptRoot 'PresentMon.exe'
            ArgumentList = $presentMonArgs
            RedirectStandardOutput = Join-Path $Directory 'presentmon.out.txt'
            RedirectStandardError = Join-Path $Directory 'presentmon.err.txt'
            WindowStyle = 'Hidden'
            PassThru = $true
        }
        $presentMon = Start-Process @options
        $null = $presentMon.Handle
        'RECORDING' | Set-Content -LiteralPath $statusPath -Encoding ASCII
        if (!$presentMon.WaitForExit(36000)) {
            $presentMon.Kill()
            $null = $presentMon.WaitForExit(2000)
            throw 'PresentMon did not finish.'
        }
        if ($presentMon.ExitCode -ne 0 -or !(Test-Path -LiteralPath $csv)) {
            throw "PresentMon failed with exit $($presentMon.ExitCode)."
        }
        $result = 'SAVED'
    } catch {
        $result = "FAILED: $($_.Exception.Message)"
    } finally {
        if ($presentMon) { $presentMon.Dispose() }
        if ($started) {
            $saved = (Run-RecorderCommand logman.exe @('stop',$session,'-ets')) -eq 0
            if (!$saved -or !(Test-Path -LiteralPath $etl)) {
                $result = 'FAILED: Triton ETW recording did not save.'
            } else {
                $xml = Join-Path $Directory 'triton.xml'
                $null = Run-RecorderCommand tracerpt.exe @($etl,'-o',$xml,'-of','XML','-y')
            }
        }
        $result | Set-Content -LiteralPath $statusPath -Encoding ASCII
    }
    if ($result -ne 'SAVED') { exit 1 }
    exit 0
}

$expectedDriver = if ($Handoffs) { '1.0.26335.2480' } else { '1.0.26335.2478' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $expectedDriver -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $expectedDriver." }
$registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
$key = $null
try {
    $key = $registry.OpenSubKey('SOFTWARE\vgpu')
    if ($key -and $key.GetValue('D3D11ExplicitFence', 0) -ne 0) {
        throw 'Set the machine D3D11ExplicitFence policy to 0 before capturing.'
    }
} finally {
    if ($key) { $key.Dispose() }
    $registry.Dispose()
}

$sessionId = (Get-Process -Id $PID).SessionId
$dwm = Get-CimInstance Win32_Process -Filter "Name='dwm.exe' AND SessionId=$sessionId" | Select-Object -First 1
if (!$dwm) { throw 'Could not find DWM in this desktop session.' }
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-dwm-fence-profile-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}
Report "DriverVersion=$($adapter.DriverVersion) RefreshRate=$($adapter.CurrentRefreshRate) DwmProcessId=$($dwm.ProcessId) QpcFrequency=$([Diagnostics.Stopwatch]::Frequency)"
Report "Results in $folder"
$recorderProcess = $null
$app = $null
try {
    $arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Recorder -Directory "{1}"' -f $PSCommandPath,$folder
    $recorderProcess = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
    $statusPath = Join-Path $folder 'record-status.txt'
    $start = [Diagnostics.Stopwatch]::StartNew()
    do {
        $state = if (Test-Path -LiteralPath $statusPath) { Get-Content -LiteralPath $statusPath -Raw }
        if ($state -and $state.Trim() -eq 'RECORDING') { break }
        if ($recorderProcess.HasExited -or $start.Elapsed.TotalSeconds -ge 10) {
            throw "Recorder did not start. $state"
        }
        Start-Sleep -Milliseconds 100
    } while ($true)

    Remove-Item Env:VGPU_D3D11_SHARED_ORDER, Env:VN_VGPU_TEST_D3D12_FENCE_IMPORT,
        Env:VN_VGPU_TEST_D3D12_FENCE_EXPORT, Env:VGPU_TEARCHECK_COUNTS_ONLY, Env:VGPU_TEARCHECK_FLUSHES,
        Env:VGPU_TEARCHECK_IDLE_SHARED, Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES,
        Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
    $env:VGPU_TEARCHECK_BUFFER_SIZE = '960x540'
    $env:VGPU_TEARCHECK_NO_CAPTURE = '1'
    $env:VGPU_D3D11_SHARED_BINDINGS = '1'
    $env:VGPU_D3D11_SEPARATE_WAIT_CONTEXT = '0'
    Report 'Drag another visible window during both samples. The DWM policy stays off.'
    $modes = if ($Handoffs) { 'flip','blt' } else { 'off','on' }
    if ($Handoffs) { $env:VGPU_D3D11_FENCE_TRACE = '1' }
    foreach ($mode in $modes) {
        $env:VGPU_D3D11_EXPLICIT_FENCE = if ($mode -eq 'on') { '1' } else { '0' }
        $presentArgs = if ($mode -eq 'blt') { '9 1 1 1 1 0' } else { '9 1 1 3 0 0' }
        $out = Join-Path $folder "app-$mode.out.txt"
        $err = Join-Path $folder "app-$mode.err.txt"
        $app = Start-Process -FilePath (Join-Path $PSScriptRoot 'x64\tearcheck.exe') -ArgumentList $presentArgs -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
        Report "AppMode=$mode ProcessId=$($app.Id) StartQpc=$([Diagnostics.Stopwatch]::GetTimestamp())"
        $null = $app.Handle
        if (!$app.WaitForExit(12000) -or $app.ExitCode -ne 0) { throw "The $mode app sample did not finish." }
        $relay = Select-String -LiteralPath $err -Pattern 'Triton explicit fence: inner completion published' -SimpleMatch -Quiet
        Report "AppMode=$mode Relay=$relay EndQpc=$([Diagnostics.Stopwatch]::GetTimestamp())"
        Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
        if ($relay -ne ($mode -eq 'on')) { throw "The $mode app sample did not use the expected policy." }
        $app.Dispose()
        $app = $null
    }
    if (!$recorderProcess.WaitForExit(35000)) { throw 'Recorder did not finish saving its output.' }
    $state = (Get-Content -LiteralPath $statusPath -Raw).Trim()
    Report "RecorderStatus=$state"
    if ($state -ne 'SAVED') { throw $state }
    if ($Handoffs) {
        & (Join-Path $PSScriptRoot 'Run-KeyedBoundary.ps1') -TraceOnly -HandoffDirectory $folder
    }
    Write-Host "Copy the entire $folder folder to /shared."
} catch {
    Report "FAIL: $($_.Exception.Message)"
    Write-Host "Copy the entire $folder folder to /shared."
    exit 1
} finally {
    if ($app) {
        if (!$app.HasExited) { $app.Kill() }
        $app.Dispose()
    }
    if ($recorderProcess) { $recorderProcess.Dispose() }
}
