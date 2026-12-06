#Requires -RunAsAdministrator
param([Parameter(Mandatory)][string]$Directory, [Parameter(Mandatory)][int]$OwnerPid)

$ErrorActionPreference = 'Continue'
$session = "VgpuCddRoute$OwnerPid"
$status = Join-Path $Directory 'record-status.txt'
$log = Join-Path $Directory 'recording.txt'
$etl = Join-Path $Directory 'dwm-frame.etl'
$stop = Join-Path $Directory 'record-stop'

& logman.exe start $session -p Microsoft-Windows-Dwm-Core 0xFFFFFFFFFFFFFFFF 0x5 -o $etl -ct perf -ets 2>&1 |
    Out-File -LiteralPath $log -Encoding UTF8
if ($LASTEXITCODE -ne 0) {
    'FAILED_START' | Set-Content -LiteralPath $status -Encoding ASCII
    exit 1
}

try {
    'RECORDING' | Set-Content -LiteralPath $status -Encoding ASCII
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $stop) -and $clock.Elapsed.TotalSeconds -lt 90 -and
           (Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue)) {
        Start-Sleep -Milliseconds 200
    }
} finally {
    & logman.exe stop $session -ets 2>&1 | Out-File -LiteralPath $log -Encoding UTF8 -Append
    $result = if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath $etl)) { 'SAVED' } else { 'FAILED_STOP' }
    $result | Set-Content -LiteralPath $status -Encoding ASCII
}
