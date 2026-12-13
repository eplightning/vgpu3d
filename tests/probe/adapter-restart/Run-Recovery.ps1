$ErrorActionPreference = 'Stop'
$batch = 'vgpu-recovery-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date)
$dir = Join-Path ([Environment]::GetFolderPath('Desktop')) $batch
$null = New-Item -ItemType Directory -Path $dir
function Note([string]$line) {
    Write-Host $line
    Add-Content "$dir\summary.txt" $line -Encoding UTF8
}
try {
    Note "Results in $dir"
    $gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } | Select-Object -First 1
    if (!$gpu -or $gpu.ConfigManagerErrorCode) { throw 'Expected a healthy VirtIO GPU.' }
    $target = [version]'1.0.26335.2550'
    if ([version]$gpu.DriverVersion -gt $target) { throw 'A newer version is already installed.' }
    $stages = if ([version]$gpu.DriverVersion -lt $target) { 'install','restart' } else { 'restart' }
    Note "Starting driver $($gpu.DriverVersion). Stages $stages. Keep both probe windows visible."
    $shadowIssue = $false
    foreach ($stage in $stages) {
        $options = @('-Batch',$batch)
        if ($stage -eq 'install') { $options += '-Install' }
        $watch = $null
        $watchDir = Join-Path $dir "shadow-$stage"
        try {
            if (Test-Path "$PSScriptRoot\Shadow-Watch.exe") {
                $null = New-Item -ItemType Directory -Path $watchDir
                $watch = Start-Process "$PSScriptRoot\Shadow-Watch.exe" -WorkingDirectory $watchDir -NoNewWindow -PassThru -RedirectStandardOutput "$watchDir\shadow.csv"
                $null = $watch.Handle
                Start-Sleep 2
            }
            & "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\Run-Recreate.ps1" @options
            $code = $LASTEXITCODE
        } finally {
            if ($watch) {
                $null = New-Item "$watchDir\stop" -ItemType File -Force
                $null = $watch.WaitForExit(2000)
            }
        }
        Note "$stage exit=$code"
        if ($code) { throw 'Stopping before any further adapter changes.' }
        $answer = Read-Host "Check thumbnails, Peek, Mica, taskbar and shadows after $stage. Type OK if healthy, SHADOW to continue with only missing shadows, or describe a problem to stop"
        Note "$stage visual=$answer"
        if ($answer -eq 'SHADOW') { $shadowIssue = $true }
        if ($answer -notin 'OK','SHADOW') { throw 'Visual check not confirmed. No further adapter changes.' }
    }
    if ($shadowIssue) { Note "Automatic checks passed with shadow issue reported" }
    else { Note "PASS $stages" }
} catch {
    Note "Stopped. $_"
} finally {
    Note "Copy the entire folder $dir"
}
