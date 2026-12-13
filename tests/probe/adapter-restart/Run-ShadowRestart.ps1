$ErrorActionPreference='Stop'
$gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
if (!$gpu -or $gpu.DriverVersion -ne '1.0.26335.2549' -or $gpu.ConfigManagerErrorCode) { throw 'Expected a healthy .2549 adapter.' }
$batch = 'vgpu-recovery-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date)
$dir = Join-Path ([Environment]::GetFolderPath('Desktop')) $batch
$null = New-Item -ItemType Directory -Path $dir
Write-Host "Results in $dir"
Write-Host 'Approve one restart. Keep windows still until you hear the beep or see SWITCH NOW.'
$watch = Start-Process "$PSScriptRoot\Shadow-Watch.exe" -WorkingDirectory $dir -NoNewWindow -PassThru -RedirectStandardOutput "$dir\shadow.csv"
$null = $watch.Handle
try {
    Start-Sleep 3
    if ($watch.HasExited) { throw 'Shadow probe failed to start.' }
    & "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\Run-Recreate.ps1" -Batch $batch
    $rc = $LASTEXITCODE
    "RestartExit=$rc" | Set-Content "$dir\summary.txt"
    if ($rc) { throw 'Restart checks failed.' }
    Start-Sleep 3
    "SwitchPrompt=$(Get-Date -Format o)" | Add-Content "$dir\summary.txt"
    Write-Host 'SWITCH NOW. Alt+Tab to another window and back within 12 seconds.'
    [System.Media.SystemSounds]::Exclamation.Play()
    Start-Sleep 12
} finally {
    $null = New-Item "$dir\stop" -ItemType File -Force
    $null = $watch.WaitForExit(2000)
    Write-Host "Copy the entire $dir directory."
}
