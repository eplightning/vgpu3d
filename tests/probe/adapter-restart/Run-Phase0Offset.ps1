#Requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'
$key = 'HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D\Parameters'
$gpu = @(Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' })
if ($gpu.Count -ne 1 -or $gpu[0].DriverVersion -ne '1.0.26335.2548' -or $gpu[0].ConfigManagerErrorCode -or $gpu[0].CurrentRefreshRate -ne 120 -or (Get-ItemPropertyValue $key RefreshRateHz) -ne 120) {
    throw 'Expected one healthy .2548 adapter with a 120 Hz mode and override. No changes made.'
}
$id = $gpu[0].PNPDeviceID
function Restart-Display([int]$hz) {
    & pnputil.exe /restart-device $id
    if ($LASTEXITCODE) { throw "Adapter restart returned $LASTEXITCODE." }
    for ($i=0; $i -lt 20; $i++) {
        Start-Sleep 1
        $active = Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -eq $id }
        if ($active -and !$active.ConfigManagerErrorCode -and $active.CurrentRefreshRate -eq $hz) {
            Write-Host "Confirmed $hz Hz."
            return
        }
    }
    throw "Could not confirm $hz Hz. The driver may still be loaded at its previous rate."
}
Write-Host 'This restarts the display adapter twice. Keep SPICE GL visible on a fixed 120 Hz host.'
try {
    Set-ItemProperty $key RefreshRateHz 119
    try {
        Restart-Display 119
    } finally {
        # DriverEntry latches the mode. Restore the next boot setting before capture.
        Set-ItemProperty $key RefreshRateHz 120
    }
    & "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\Run-Phase0.ps1"
    if ($LASTEXITCODE) { throw 'Phase 0 capture failed.' }
} finally {
    Set-ItemProperty $key RefreshRateHz 120
    Restart-Display 120
}
