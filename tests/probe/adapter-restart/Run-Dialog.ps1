$ErrorActionPreference = 'Stop'
$batch = 'vgpu-recovery-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date)
$dir = Join-Path ([Environment]::GetFolderPath('Desktop')) $batch
$null = New-Item -ItemType Directory -Path "$dir\restart" -Force
function Note([string]$line) {
    $s = "$(Get-Date -Format o) $line"
    Write-Host $s
    Add-Content "$dir\summary.txt" $s -Encoding UTF8
}
$watch = Start-Process "$PSScriptRoot\Dialog-Watch.exe" -ArgumentList "$PID" -WorkingDirectory $dir -NoNewWindow -PassThru -RedirectStandardError "$dir\watch.log"
$null = $watch.Handle
try {
    Note "Results in $dir"
    Start-Sleep 2
    if ($watch.HasExited -or !(Test-Path "$dir\dialog.csv") -or !(Get-Item "$dir\dialog.csv").Length) {
        throw 'Could not start shadow capture. No restart requested.'
    }
    Note 'Tracking started. Approve one adapter restart. The capture stays active during the final prompt.'
    $argsLine = '-NoProfile -ExecutionPolicy Bypass -File "{0}\Trace-Restart.ps1" -Batch "{1}" -Light' -f $PSScriptRoot,$batch
    $step = Start-Process "$PSHOME\powershell.exe" -ArgumentList $argsLine -Verb RunAs -WindowStyle Hidden -PassThru
    $null = $step.Handle
    if (!$step.WaitForExit(90000)) { throw 'Restart step still pending. Do not repeat.' }
    Note "Restart step exit=$($step.ExitCode)"
    if ($watch.HasExited) { throw 'Tracker exited early.' }
    Note 'Capture is still running. Reproduce Replace or Skip Files now. Wait 3 seconds before clicking or switching, then Alt+Tab away and back. Leave it visible for another 3 seconds.'
    $answer = Read-Host 'Only when finished, return here and press Enter to stop. Optional notes'
    Note "Visual result $answer"
} catch {
    Note "Stopped. $_"
} finally {
    $null = New-Item "$dir\stop" -ItemType File -Force
    if ($watch.WaitForExit(5000)) {
        Note "Tracker exit=$($watch.ExitCode)"
        $count = (Select-String -LiteralPath "$dir\dialog.csv" -Pattern '^(?:[^,]*,){6}1,' | Measure-Object).Count
        Note "English Replace or Skip title matches=$count. Other dialogs and foreground windows are included."
    } else {
        Note 'Tracker is still finishing.'
    }
    Note "Copy the entire folder $dir"
}
