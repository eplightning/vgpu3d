$ErrorActionPreference = 'Stop'
$session = (Get-Process -Id $PID).SessionId
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*'
} | Select-Object -First 1
Write-Host "DriverVersion=$($adapter.DriverVersion) AdapterErrorCode=$($adapter.ConfigManagerErrorCode)"

$seen = @{}
$missing = 0
$timer = [Diagnostics.Stopwatch]::StartNew()
while ($timer.Elapsed.TotalSeconds -lt 20) {
    $compositors = @(Get-Process dwm -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $session })
    if (!$compositors.Count) { ++$missing }
    foreach ($dwm in $compositors) {
        if (!$seen.ContainsKey($dwm.Id)) {
            $seen[$dwm.Id] = $true
            Write-Host "DwmPid=$($dwm.Id) elapsed=$([Math]::Round($timer.Elapsed.TotalSeconds, 2))s"
        }
    }
    Start-Sleep -Milliseconds 250
}
$pass = $adapter.DriverVersion -eq '1.0.26335.2508' -and $adapter.ConfigManagerErrorCode -eq 0 -and
    $seen.Count -eq 1 -and $missing -eq 0
Write-Host "DwmStable=$pass UniquePids=$($seen.Count) MissingSamples=$missing"
if (!$pass) { exit 1 }
