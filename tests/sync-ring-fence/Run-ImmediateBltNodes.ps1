$ErrorActionPreference = 'Stop'
$version = '1.0.26335.2457'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $version -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase3-immediate-nodes-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'

function Report([string]$message) {
    Write-Host $message
    Add-Content -LiteralPath $summary -Value $message -Encoding UTF8
}

function Start-Check([string]$file, [string[]]$argsList, [string]$directory, [string]$name) {
    $launch = @{
        FilePath = Join-Path $PSScriptRoot $file
        WorkingDirectory = $directory
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = Join-Path $directory "$name.out.txt"
        RedirectStandardError = Join-Path $directory "$name.err.txt"
    }
    if ($argsList.Count) { $launch.ArgumentList = $argsList }
    $process = Start-Process @launch
    $null = $process.Handle
    $process
}

function Finish-Check([Diagnostics.Process]$process, [int]$timeout) {
    if (!$process.WaitForExit($timeout)) { throw "Timed out waiting for process $($process.Id)." }
    $process.ExitCode
}

function Read-Timing([string]$option, [string]$file) {
    & (Join-Path $PSScriptRoot 'read-sync-timing.exe') $option | Set-Content -LiteralPath $file -Encoding UTF8
    if ($LASTEXITCODE) { throw "$option failed with exit code $LASTEXITCODE." }
    Import-Csv -LiteralPath $file
}

function Run-Case([string]$arch, [bool]$copyNode) {
    $mode = if ($copyNode) { 'copy' } else { 'node0' }
    $name = "$arch-$mode"
    Report "Running $name"
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $writer = $peer = $dwm = $null
    try {
        Remove-Item -LiteralPath Env:VGPU_D3D11_BLT_COPY_NODE -ErrorAction SilentlyContinue
        if (!$copyNode) { $env:VGPU_D3D11_BLT_COPY_NODE = '0' }
        $env:VGPU_TEARCHECK_WINDOW_SIDE = 'R'
        $start = [Diagnostics.Stopwatch]::GetTimestamp()
        $writer = Start-Check "$arch\tearcheck.exe" @('14','80','0','1','1','0','480') $directory 'writer'
        Start-Sleep -Milliseconds 1300
        $env:VGPU_TEARCHECK_WINDOW_SIDE = 'L'
        $peer = Start-Check 'x64\tearcheck12.exe' @('9','80','0','3','0','240') $directory 'peer'
        Start-Sleep -Milliseconds 1000
        $dwm = Start-Check 'check-dwm-progress.exe' @() $directory 'dwm'
        $measureStart = [Diagnostics.Stopwatch]::GetTimestamp()
        $liveSamples = @()
        $sampleFile = Join-Path $directory 'blt-snapshot.csv'
        $sampling = [Diagnostics.Stopwatch]::StartNew()
        while (!$dwm.HasExited -and !$writer.HasExited -and !$peer.HasExited -and $sampling.ElapsedMilliseconds -lt 6500) {
            $liveSamples += @(Read-Timing '--blt-samples' $sampleFile)
            Start-Sleep -Milliseconds 170
        }
        $measureEnd = [Diagnostics.Stopwatch]::GetTimestamp()
        $dwmExit = Finish-Check $dwm 8000
        $overlap = !$writer.HasExited -and !$peer.HasExited
        $peerExit = Finish-Check $peer 15000
        $writerExit = Finish-Check $writer 18000
        $end = [Diagnostics.Stopwatch]::GetTimestamp()

        $writerOut = Get-Content -LiteralPath (Join-Path $directory 'writer.out.txt') -Raw
        $writerErr = Get-Content -LiteralPath (Join-Path $directory 'writer.err.txt') -Raw
        $peerOut = Get-Content -LiteralPath (Join-Path $directory 'peer.out.txt') -Raw
        foreach ($line in ($writerOut -split '\r?\n' | Where-Object { $_ -match '^(Paced frames|Active frame time|\[FAIL\])' })) {
            Report "$name writer $line"
        }
        foreach ($line in ($peerOut -split '\r?\n' | Where-Object { $_ -match '^(Paced frames|Active frame time|\[PASS\] final)' })) {
            Report "$name peer $line"
        }

        $destinations = @(Read-Timing '--blt-provenance' (Join-Path $directory 'blt-provenance.csv') | Where-Object {
            ([int]$_.roles -band 1) -and $_.standard_type -eq '3' -and $_.create_pid -eq $writer.Id
        })
        $ids = @($destinations | ForEach-Object { $_.resource_id })
        $rows = @(Read-Timing '--blt-samples' (Join-Path $directory 'blt-samples.csv') | Where-Object {
            $_.dst_resource_id -in $ids -and [long]$_.build_qpc -ge $start -and [long]$_.complete_qpc -le $end
        })
        $liveRows = @($liveSamples | Where-Object {
            $_.dst_resource_id -in $ids -and [long]$_.copy_start_qpc -ge $measureStart -and
            [long]$_.copy_start_qpc -le $measureEnd
        } | Sort-Object { [long]$_.copy_start_qpc } -Unique)
        if ($liveRows.Count) {
            $liveRows | Export-Csv -LiteralPath (Join-Path $directory 'blt-during-overlap.csv') -Encoding UTF8 -NoTypeInformation
        }
        $node = 0
        if ($copyNode) {
            $node = -1
            if ($writerErr -match 'Triton BLT copy node=([1-9]\d*) .*creation=0x00000000') { $node = [int]$Matches[1] }
        }
        $unexpected = @(($rows + $liveRows) | Where-Object {
            [int]$_.node -ne $node -or $_.parked -ne '0' -or !([int]$_.release_flags -band 16) -or
            [long]$_.copy_end_qpc -gt [long]$_.complete_qpc
        }).Count
        $dwmRows = @(Import-Csv -LiteralPath (Join-Path $directory 'dwm.out.txt'))
        $observed = @($dwmRows | Where-Object { [long]$_.complete_qpc -gt 0 } |
            Select-Object -ExpandProperty complete_qpc -Unique)
        $maxGapMs = 0.0
        for ($i = 1; $i -lt $observed.Count; $i++) {
            $gap = ([long]$observed[$i] - [long]$observed[$i - 1]) * 1000.0 / [Diagnostics.Stopwatch]::Frequency
            $maxGapMs = [Math]::Max($maxGapMs, $gap)
        }
        $dwmDelta = 0
        if ($dwmRows.Count -gt 1) { $dwmDelta = [long]$dwmRows[-1].complete_id - [long]$dwmRows[0].complete_id }
        $dwmAckDelta = 0
        $dwmAckSpanMs = 0.0
        if ($liveRows.Count -gt 1) {
            $dwmAckDelta = [long]$liveRows[-1].reader_done_at_copy - [long]$liveRows[0].reader_done_at_copy
            $dwmAckSpanMs = ([long]$liveRows[-1].copy_start_qpc - [long]$liveRows[0].copy_start_qpc) *
                            1000.0 / [Diagnostics.Stopwatch]::Frequency
        }
        $apiProgress = $dwmExit -eq 0 -and $dwmDelta -gt 0 -and $observed.Count -gt 1
        $driverProgress = $dwmAckDelta -gt 0 -and $dwmAckSpanMs -ge 3000
        $routeValid = $writerExit -eq 0 -and $rows.Count -gt 0 -and $liveRows.Count -gt 0 -and $unexpected -eq 0
        $valid = $routeValid -and $peerExit -eq 0 -and $overlap -and ($apiProgress -or $driverProgress) -and
                 $writerOut -match '(?m)^Active frame time:' -and $peerOut -match '(?m)^Active frame time:' -and
                 $peerOut -match '(?m)^\[PASS\] final D3D12 fence:'
        Report ("{0} RouteValid={1} OverlapStagingSamples={2} DwmDriverAckDelta={3} DwmDriverAckSpanMs={4:F1} ApiProgress={5} DriverProgress={6}" -f
            $name, $routeValid, $liveRows.Count, $dwmAckDelta, $dwmAckSpanMs, $apiProgress, $driverProgress)
        Report ("{0} Valid={1} Node={2} StagingSamples={3} UnexpectedSamples={4} DwmFrameIdDelta={5} DwmObservedCompletions={6} DwmMaxObservedGapMs={7:F3} WriterExit={8} PeerExit={9} DwmExit={10} Overlap={11}" -f
            $name, $valid, $node, $rows.Count, $unexpected, $dwmDelta, $observed.Count, $maxGapMs, $writerExit, $peerExit, $dwmExit, $overlap)
        $valid
    } finally {
        foreach ($process in $dwm,$peer,$writer) {
            if (!$process) { continue }
            if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
            $process.Dispose()
        }
    }
}

Report "DriverVersion=$($adapter.DriverVersion). Keep both test windows visible."
foreach ($key in 'VGPU_D3D11_BLT_STAGING_IMMEDIATE','VGPU_TEARCHECK_COUNTS_ONLY','VGPU_D3D12_DRAIN_FENCE_RELAY',
                  'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
    Remove-Item -LiteralPath "Env:$key" -ErrorAction SilentlyContinue
}
$failed = $false
foreach ($arch in 'x64','x86') {
    $order = if ($arch -eq 'x64') { $false,$true } else { $true,$false }
    foreach ($copyNode in $order) {
        try {
            if (!(Run-Case $arch $copyNode)) { $failed = $true }
        } catch {
            Report "$arch copyNode=$copyNode failed: $_"
            $failed = $true
        }
    }
}
Report "ImmediateBltNodesExitCode=$([int]$failed)"
Write-Host "Copy the entire $folder folder to /shared, including summary.txt and the per-case captures."
exit ([int]$failed)
