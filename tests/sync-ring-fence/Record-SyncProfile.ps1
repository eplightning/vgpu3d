#Requires -RunAsAdministrator
param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [Parameter(Mandatory)][int]$OwnerPid
)

$ErrorActionPreference = 'Stop'
$wpr = (Get-Command wpr.exe -ErrorAction Stop).Source
$log = Join-Path $OutputDirectory 'wpr.txt'
$status = Join-Path $OutputDirectory 'record-status.txt'
$stop = Join-Path $OutputDirectory 'record-stop'
$etl = Join-Path $OutputDirectory 'sync-profile.etl'
$instance = "VgpuSync$OwnerPid"

function Invoke-Wpr([string[]]$Arguments) {
    $ErrorActionPreference = 'Continue'
    & $wpr @Arguments 2>&1 | Out-File -LiteralPath $log -Encoding UTF8 -Append
    $LASTEXITCODE
}

$started = $false
try {
    if ((Invoke-Wpr @('-start','CPU','-start','GPU','-filemode','-instancename',$instance)) -ne 0) {
        throw 'WPR could not start the CPU and GPU profiles. See wpr.txt.'
    }
    $started = $true
    'RECORDING' | Set-Content -LiteralPath $status -Encoding ASCII
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $stop) -and $clock.Elapsed.TotalSeconds -lt 180 -and
           (Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue)) {
        Start-Sleep -Milliseconds 250
    }
} catch {
    "FAILED: $_" | Set-Content -LiteralPath $status -Encoding ASCII
    exit 1
} finally {
    if ($started) {
        if ((Invoke-Wpr @('-stop',$etl,'vgpu sync profiling','-instancename',$instance)) -eq 0) {
            'SAVED' | Set-Content -LiteralPath $status -Encoding ASCII
        } else {
            $null = Invoke-Wpr @('-cancel','-instancename',$instance)
            'FAILED: WPR could not save the trace. See wpr.txt.' | Set-Content -LiteralPath $status -Encoding ASCII
        }
    }
}
