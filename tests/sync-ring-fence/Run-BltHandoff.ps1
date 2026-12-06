$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2454' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2454.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase3-blt-handoff-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
$status = Join-Path $folder 'record-status.txt'
$sessionId = (Get-Process -Id $PID).SessionId
$dwm = Get-Process dwm | Where-Object SessionId -eq $sessionId | Select-Object -First 1
"DriverVersion=$($adapter.DriverVersion) DwmPid=$($dwm.Id) QpcFrequency=$([Diagnostics.Stopwatch]::Frequency)" |
    Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$message) {
    Write-Host $message
    $line = '{0:o} qpc={1} {2}' -f [DateTime]::UtcNow, [Diagnostics.Stopwatch]::GetTimestamp(), $message
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Save-Diagnostics([string]$option, [string]$file) {
    $tool = Join-Path $PSScriptRoot 'read-sync-timing.exe'
    & $tool $option | Set-Content -LiteralPath (Join-Path $folder $file) -Encoding UTF8
    $code = $LASTEXITCODE
    Report "$file exit=$code"
    if ($code) { $script:failed = $true }
}

$recorder = $writer = $null
$failed = $false
try {
    Report 'Approve the WPR elevation prompt and keep the BLT window visible.'
    $worker = Join-Path $PSScriptRoot 'Record-SyncProfile.ps1'
    $arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -OutputDirectory "{1}" -OwnerPid {2}' -f $worker, $folder, $PID
    try {
        $recorder = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $arguments `
            -Verb RunAs -WindowStyle Hidden -PassThru
        $clock = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path -LiteralPath $status) -and !$recorder.HasExited -and $clock.Elapsed.TotalSeconds -lt 20) {
            Start-Sleep -Milliseconds 200
        }
        if (!(Test-Path -LiteralPath $status) -or (Get-Content -LiteralPath $status -Raw).Trim() -ne 'RECORDING') {
            Report 'WPR did not start. Continuing with the allocation and BLT CSVs.'
            $failed = $true
        }
    } catch {
        Report "WPR launch failed: $_"
        $failed = $true
    }
    foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
        Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
    }
    $env:VGPU_D3D11_BLT_COPY_NODE = '1'
    $env:VGPU_TEARCHECK_WINDOW_SIDE = 'R'
    $out = Join-Path $folder 'blt.out.txt'
    $err = Join-Path $folder 'blt.err.txt'
    Report 'Starting copy-node D3D11 BLT window.'
    $writer = Start-Process -FilePath (Join-Path $PSScriptRoot 'tearcheck.exe') -ArgumentList '8 80 0 1 1 0' `
        -NoNewWindow -PassThru -WorkingDirectory $folder -RedirectStandardOutput $out -RedirectStandardError $err
    $null = $writer.Handle
    Report "WriterPid=$($writer.Id)"
    if ($writer.WaitForExit(18000)) {
        Report "WriterExit=$($writer.ExitCode)"
        if ($writer.ExitCode -notin 0,2) { $failed = $true }
    } else {
        Report 'BLT workload timed out.'
        $writer.Kill()
        $null = $writer.WaitForExit(2000)
        $failed = $true
    }
    foreach ($file in $out,$err) {
        Get-Content -LiteralPath $file | Add-Content -LiteralPath $summary -Encoding UTF8
    }
    if ($recorder) {
        $null = New-Item -ItemType File -Path (Join-Path $folder 'record-stop') -Force
    }
    Save-Diagnostics '--blt-samples' 'blt-samples.csv'
    Save-Diagnostics '--blt-provenance' 'allocation-provenance.csv'
    Save-Diagnostics '--dwm-observe-ids' 'dwm-observed-ids.csv'
    $blts = @(Import-Csv -LiteralPath (Join-Path $folder 'blt-samples.csv') | Where-Object node -eq '3')
    $ids = @($blts | Select-Object -ExpandProperty dst_resource_id -Unique) -join ','
    Report "CopyNodeSamples=$($blts.Count) Destinations=$ids"
    if (!$blts.Count) { $failed = $true }
} catch {
    Report "Capture failed: $_"
    $failed = $true
} finally {
    if ($writer) {
        if (!$writer.HasExited) { $writer.Kill(); $null = $writer.WaitForExit(2000) }
        $writer.Dispose()
    }
    if ($recorder) {
        $null = New-Item -ItemType File -Path (Join-Path $folder 'record-stop') -Force
        $recordState = if ($recorder.WaitForExit(60000) -and (Test-Path -LiteralPath $status)) {
            (Get-Content -LiteralPath $status -Raw).Trim()
        } else { 'Recorder still saving' }
        Report "TraceStatus=$recordState"
        if ($recordState -ne 'SAVED') { $failed = $true }
        $recorder.Dispose()
    }
}
Report "BltHandoffExitCode=$([int]$failed)"
Write-Host "Copy the entire $folder folder to /shared, including sync-profile.etl and the CSVs."
exit ([int]$failed)
