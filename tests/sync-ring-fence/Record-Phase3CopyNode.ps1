#Requires -RunAsAdministrator
param([Parameter(Mandatory)][string]$Directory, [Parameter(Mandatory)][int]$OwnerPid)

$ErrorActionPreference = 'Stop'
$status = Join-Path $Directory 'record-status.txt'
$log = Join-Path $Directory 'recording.txt'
$gpuTrace = Join-Path $Directory 'copy-node.etl'
$dwmTrace = Join-Path $Directory 'dwm-reader.etl'
$instance = "VgpuCopyNode$OwnerPid"
$session = "${instance}Dwm"
$triton = '{44174f85-a3cd-4358-983a-9331fb786c7e}'

function Invoke-Recorder([string]$Program, [string[]]$Arguments) {
    $ErrorActionPreference = 'Continue'
    & $Program @Arguments 2>&1 | Out-File -LiteralPath $log -Encoding UTF8 -Append
    $LASTEXITCODE
}

$gpuStarted = $dwmStarted = $ready = $false
try {
    $wpr = (Get-Command wpr.exe -ErrorAction Stop).Source
    $logman = (Get-Command logman.exe -ErrorAction Stop).Source
    if ((Invoke-Recorder $wpr @('-start','GPU','-filemode','-instancename',$instance)) -ne 0) {
        throw 'WPR could not start the GPU profile. See recording.txt.'
    }
    $gpuStarted = $true
    $dwmStarted = (Invoke-Recorder $logman @('start',$session,'-p',$triton,'0x0','0x4',
                                           '-o',$dwmTrace,'-ct','perf','-ets')) -eq 0
    "DwmTraceStarted=$dwmStarted" | Add-Content -LiteralPath $log -Encoding UTF8
    'RECORDING' | Set-Content -LiteralPath $status -Encoding ASCII
    $ready = $true
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $stop = Join-Path $Directory 'record-stop'
    while (!(Test-Path -LiteralPath $stop) -and $clock.Elapsed.TotalSeconds -lt 90 -and
           (Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue)) {
        Start-Sleep -Milliseconds 200
    }
} catch {
    "FAILED: $_" | Set-Content -LiteralPath $status -Encoding ASCII
    exit 1
} finally {
    $dwmSaved = $gpuSaved = $false
    if ($dwmStarted) {
        $dwmSaved = (Invoke-Recorder $logman @('stop',$session,'-ets')) -eq 0 -and
                    (Test-Path -LiteralPath $dwmTrace)
    }
    if ($gpuStarted) {
        $gpuSaved = (Invoke-Recorder $wpr @('-stop',$gpuTrace,'vgpu Phase 3 copy-node comparison','-instancename',$instance)) -eq 0 -and
                    (Test-Path -LiteralPath $gpuTrace)
        if (!$gpuSaved) {
            $null = Invoke-Recorder $wpr @('-cancel','-instancename',$instance)
        }
    }
    if ($ready) {
        $result = if (!$gpuSaved) { 'FAILED: WPR could not save the graphics trace. See recording.txt.' }
                  elseif (!$dwmSaved) { 'GPU_ONLY' }
                  else { 'SAVED' }
        $result | Set-Content -LiteralPath $status -Encoding ASCII
    }
}
