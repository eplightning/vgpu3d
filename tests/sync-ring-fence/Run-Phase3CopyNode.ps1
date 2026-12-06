$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2453' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2453.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase3-surface-lookup-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
$sessionId = (Get-Process -Id $PID).SessionId
$dwm = Get-Process dwm | Where-Object SessionId -eq $sessionId | Select-Object -First 1
"DriverVersion=$($adapter.DriverVersion) DwmPid=$($dwm.Id) QpcFrequency=$([Diagnostics.Stopwatch]::Frequency)" |
    Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$message) {
    Write-Host $message
    $line = '{0:o} qpc={1} {2}' -f [DateTime]::UtcNow, [Diagnostics.Stopwatch]::GetTimestamp(), $message
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Start-Workload([string]$directory, [string]$name, [string]$file, [string]$arguments) {
    $process = Start-Process -FilePath (Join-Path $PSScriptRoot $file) -ArgumentList $arguments -NoNewWindow -PassThru `
        -WorkingDirectory $directory -RedirectStandardOutput (Join-Path $directory "$name.out.txt") `
        -RedirectStandardError (Join-Path $directory "$name.err.txt")
    $null = $process.Handle
    Report "$name pid=$($process.Id)"
    $process
}

function Finish-Workload([Diagnostics.Process]$process, [string]$directory, [string]$name) {
    if (!$process.WaitForExit(16000)) {
        $process.Kill()
        $null = $process.WaitForExit(2000)
        Report "$name timed out"
        $code = -1
    } else {
        $code = $process.ExitCode
    }
    Report "$name exit=$code"
    foreach ($file in "$name.out.txt","$name.err.txt") {
        Get-Content -LiteralPath (Join-Path $directory $file) | Add-Content -LiteralPath $summary -Encoding UTF8
    }
    $code
}

function Stop-Workload([Diagnostics.Process]$process) {
    if (!$process) { return }
    if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
    $process.Dispose()
}

function Report-ObservedSurfaces([string]$name, [array]$rows) {
    $matched = @($rows | Where-Object { [uint32]$_.observed_frame -ne 0 })
    $sameFrame = @($matched | Where-Object {
        [uint32]$_.reader_at_defer -ne 0 -and $_.observed_frame -eq $_.reader_at_defer
    }).Count
    $destinations = @($matched | Select-Object -ExpandProperty dst_resource_id -Unique)
    $pathMasks = @($matched | Group-Object observed_paths | ForEach-Object { "$($_.Name)=$($_.Count)" }) -join ','
    Report "$name SurfaceReadsObserved=$($matched.Count)/$($rows.Count) DeferredFrameMatches=$sameFrame MatchedDestinations=$($destinations.Count) ReadPathMasks=$pathMasks"
}

function Report-DwmStatistics([string]$phase) {
    $line = & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --dwm-observe-stats
    Report "$phase observer exit=$LASTEXITCODE $line"
}

function Run-Case([string]$arch) {
    $name = "$arch-copy-node"
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $caseStart = [Diagnostics.Stopwatch]::GetTimestamp()
    Report "Starting $name"
    $peer = $writer = $null
    try {
        $env:VGPU_TEARCHECK_WINDOW_SIDE = 'L'
        $env:VGPU_D3D11_BLT_COPY_NODE = '0'
        $peer = Start-Workload $directory "$name-peer" 'x64\tearcheck12.exe' '10 80 0 3 0 120'
        Start-Sleep -Milliseconds 450
        $env:VGPU_TEARCHECK_WINDOW_SIDE = 'R'
        $env:VGPU_D3D11_BLT_COPY_NODE = '1'
        $writer = Start-Workload $directory "$name-blt" "$arch\tearcheck.exe" '6 80 0 1 1 0 120'
        $writerExit = Finish-Workload $writer $directory "$name-blt"
        $csv = Join-Path $directory 'blt-samples.csv'
        & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --blt-samples | Set-Content -LiteralPath $csv -Encoding UTF8
        $sampleExit = $LASTEXITCODE
        $caseEnd = [Diagnostics.Stopwatch]::GetTimestamp()
        $rows = @(Import-Csv -LiteralPath $csv | Where-Object {
            [long]$_.build_qpc -ge $caseStart -and [long]$_.complete_qpc -le $caseEnd
        })
        $nodes = @($rows | Group-Object node | ForEach-Object { "$($_.Name)=$($_.Count)" }) -join ','
        $errorText = Get-Content -LiteralPath (Join-Path $directory "$name-blt.err.txt") -Raw
        $expected = if ($errorText -match 'Triton BLT copy node=([1-9]\d*) context=(?:0x)?0*[1-9a-f][0-9a-f]* creation=0x00000000') {
            $Matches[1]
        }
        $expectedRows = @($rows | Where-Object node -eq $expected)
        $parked = @($expectedRows | Where-Object parked -eq '1')
        $routed = [bool]($expected -and $expectedRows.Count)
        $maxHold = 0.0
        if ($parked.Count) {
            $maxHold = ($parked | ForEach-Object {
                ([long]$_.copy_start_qpc - [long]$_.defer_qpc) * 1000.0 / [Diagnostics.Stopwatch]::Frequency
            } | Measure-Object -Maximum).Maximum
        }
        Report ("{0} sample_exit={1} samples={2} nodes={3} parked={4} max_hold_ms={5:F3}" -f
                $name, $sampleExit, $rows.Count, $nodes, $parked.Count, $maxHold)
        Report "$name Routed=$routed ExpectedNode=$expected"
        $idle = @($parked | Where-Object release_flags -eq '1').Count
        $deadline = @($parked | Where-Object { [int]$_.release_flags -band 6 }).Count
        $readerPending = @($parked | Where-Object {
            ([int]$_.release_flags -band 6) -and $_.reader_at_copy -ne $_.reader_done_at_copy
        }).Count
        $ackDuringWait = @($parked | Where-Object {
            [uint32]$_.reader_ack_frame -ne 0 -and
            [long]$_.reader_ack_qpc -ge [long]$_.defer_qpc -and
            [long]$_.reader_ack_qpc -le [long]$_.copy_start_qpc
        }).Count
        Report "$name ReaderAckDuringHold=$ackDuringWait ReaderIdleWithoutDeadline=$idle DeadlineReached=$deadline ReaderPendingAtDeadline=$readerPending"
        Report-ObservedSurfaces $name $expectedRows
        if ($writerExit -notin 0,2 -or $sampleExit -or !$routed -or !$parked.Count) { $script:failed = $true }
        $peerExit = Finish-Workload $peer $directory "$name-peer"
        if ($peerExit -notin 0,2) { $script:failed = $true }
    } finally {
        Stop-Workload $writer
        Stop-Workload $peer
    }
}

function Run-PixelCheck([string]$arch) {
    $name = "$arch-copy-node-pixels"
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $start = [Diagnostics.Stopwatch]::GetTimestamp()
    $writer = $null
    try {
        $env:VGPU_D3D11_BLT_COPY_NODE = '1'
        $env:VGPU_TEARCHECK_WINDOW_SIDE = 'R'
        $writer = Start-Workload $directory $name "$arch\tearcheck.exe" '4 80 1 1 1 0'
        $exit = Finish-Workload $writer $directory $name
        $output = Get-Content -LiteralPath (Join-Path $directory "$name.out.txt") -Raw
        $errors = Get-Content -LiteralPath (Join-Path $directory "$name.err.txt") -Raw
        $visible = $output -match '(?m)^captures \d+: red [1-9]\d*, blue [1-9]\d*, mixed \d+, mostly-other \d+'
        $copyNode = if ($errors -match 'Triton BLT copy node=([1-9]\d*) context=(?:0x)?0*[1-9a-f][0-9a-f]* creation=0x00000000') {
            $Matches[1]
        }
        $csv = Join-Path $directory 'blt-samples.csv'
        & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --blt-samples | Set-Content -LiteralPath $csv -Encoding UTF8
        $sampleExit = $LASTEXITCODE
        $rows = @((Import-Csv -LiteralPath $csv) | Where-Object {
            $_.node -eq $copyNode -and [long]$_.build_qpc -ge $start
        })
        $routed = [bool]($copyNode -and $rows.Count)
        Report "$name BothColorsVisible=$visible Routed=$routed SampleExit=$sampleExit"
        Report-ObservedSurfaces $name $rows
        if ($exit -notin 0,2 -or !$visible -or !$routed -or $sampleExit) { $script:failed = $true }
    } finally {
        Stop-Workload $writer
    }
}

$failed = $false
try {
    Report 'Keep the test windows visible. The last two runs sample the displayed pixels.'
    Report-DwmStatistics 'Before'
    foreach ($name in 'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY','VGPU_D3D12_ASYNC_PRESENT_COPY',
                      'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
        Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
    }
    foreach ($arch in 'x64','x86') {
        Run-Case $arch
    }
    foreach ($arch in 'x64','x86') {
        Run-PixelCheck $arch
    }
    Report-DwmStatistics 'After'
    $ids = Join-Path $folder 'dwm-observed-ids.csv'
    & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --dwm-observe-ids | Set-Content -LiteralPath $ids -Encoding UTF8
    $idsExit = $LASTEXITCODE
    Report "ReadIdTableExit=$idsExit"
    if ($idsExit) { $failed = $true }
} catch {
    Report "Capture failed: $_"
    $failed = $true
}
Report "CopyNodeCaptureExitCode=$([int]$failed)"
Write-Host "Copy the entire $folder folder to /shared, including summary.txt and the per-case CSVs."
exit ([int]$failed)
