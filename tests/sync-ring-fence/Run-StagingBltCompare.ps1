param([ValidateRange(0,600)][int]$TargetHz = 0, [switch]$CompareFlip, [switch]$Phase4Smoke)

$ErrorActionPreference = 'Stop'
if ($Phase4Smoke) {
    $CompareFlip = $true
    $TargetHz = 240
}
$version = if ($Phase4Smoke) { '1.0.26335.2458' }
           elseif ($CompareFlip) { '1.0.26335.2456' }
           else { '1.0.26335.2455' }
if ($CompareFlip -and !$TargetHz) { throw 'The BLT/flip comparison requires a pacing target.' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $version -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$desktop = [Environment]::GetFolderPath('Desktop')
$prefix = if ($Phase4Smoke) { 'vgpu-phase4-present-smoke' }
          elseif ($CompareFlip) { 'vgpu-phase3-blt-vs-flip' }
          elseif ($TargetHz) { 'vgpu-phase3-staging-matched' }
          else { 'vgpu-phase3-staging-compare' }
$folder = Join-Path $desktop ("$prefix-{0:yyyyMMdd-HHmmss-fff}" -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion) TargetHz=$TargetHz" | Set-Content -LiteralPath $summary -Encoding UTF8
$target = if ($Phase4Smoke) { 150 } else { 2000 }
$seconds = if ($Phase4Smoke) { 12 } else { 120 }

function Report([string]$message) {
    Write-Host $message
    Add-Content -LiteralPath $summary -Value $message -Encoding UTF8
}

function Run-Case([string]$arch, [string]$mode) {
    $name = "$arch-$mode"
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $out = Join-Path $directory 'tearcheck.out.txt'
    $err = Join-Path $directory 'tearcheck.err.txt'
    $csv = Join-Path $directory 'blt-samples.csv'
    if ($CompareFlip) {
        Remove-Item -LiteralPath Env:VGPU_D3D11_BLT_STAGING_IMMEDIATE -ErrorAction SilentlyContinue
    } else {
        $env:VGPU_D3D11_BLT_STAGING_IMMEDIATE = if ($mode -eq 'immediate') { '1' } else { '0' }
    }
    $flip = $mode -eq 'flip'
    $swap = if ($flip) { '2 0' } else { '1 1' }

    Report "Running $name"
    $start = [Diagnostics.Stopwatch]::GetTimestamp()
    $proc = Start-Process -FilePath (Join-Path $PSScriptRoot "$arch\tearcheck.exe") `
        -ArgumentList "$seconds 80 0 $swap 0 $TargetHz" -NoNewWindow -PassThru -WorkingDirectory $directory `
        -RedirectStandardOutput $out -RedirectStandardError $err
    $testPid = $proc.Id
    try {
        $null = $proc.Handle
        $exit = if ($proc.WaitForExit(($seconds + 15) * 1000)) { $proc.ExitCode } else { -1 }
    } finally {
        if (!$proc.HasExited) { $proc.Kill(); $null = $proc.WaitForExit(2000) }
        $proc.Dispose()
    }
    $end = [Diagnostics.Stopwatch]::GetTimestamp()
    $output = [string](Get-Content -LiteralPath $out -Raw)
    $errors = [string](Get-Content -LiteralPath $err -Raw)
    Report "$name exit=$exit"
    $output | Add-Content -LiteralPath $summary -Encoding UTF8
    $errors | Add-Content -LiteralPath $summary -Encoding UTF8

    & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --blt-samples | Set-Content -LiteralPath $csv -Encoding UTF8
    $sampleExit = $LASTEXITCODE
    $node = if ($errors -match 'Triton BLT copy node=([1-9]\d*) context=(?:0x)?0*[1-9a-f][0-9a-f]* creation=0x00000000') {
        $Matches[1]
    }
    $samples = @(Import-Csv -LiteralPath $csv | Where-Object {
        [long]$_.build_qpc -ge $start -and [long]$_.complete_qpc -le $end
    })
    $rows = @($samples | Where-Object node -eq $node)
    $destinations = @()
    $owned = @()
    $provenanceExit = 0
    if ($CompareFlip) {
        $provenance = Join-Path $directory 'blt-provenance.csv'
        & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --blt-provenance |
            Set-Content -LiteralPath $provenance -Encoding UTF8
        $provenanceExit = $LASTEXITCODE
        $destinations = @(Import-Csv -LiteralPath $provenance | Where-Object {
            ([int]$_.roles -band 1) -and ($_.create_pid -eq $testPid -or
                $_.first_open_pid -eq $testPid -or $_.last_open_pid -eq $testPid)
        })
        $resourceIds = @($destinations | ForEach-Object { $_.resource_id })
        $owned = @($samples | Where-Object { $_.dst_resource_id -in $resourceIds })
        $rows = @($owned | Where-Object node -eq $node)
        Report "$name pid=$testPid provenance_exit=$provenanceExit owned_blt_destinations=$($destinations.Count) owned_blt_samples=$($owned.Count)"
    }
    $parked = @($rows | Where-Object parked -eq '1').Count
    $immediate = @($rows | Where-Object { ([int]$_.release_flags -band 16) -ne 0 }).Count
    $pathOk = if ($flip) {
        $destinations.Count -eq 0
    } elseif ($mode -in 'immediate','blt') {
        ($Phase4Smoke -or $errors -match 'Triton BLT staging immediate=0x00000000') -and
        $rows.Count -gt 0 -and $immediate -eq $rows.Count -and $parked -eq 0
    } else { $parked -gt 0 -and $immediate -eq 0 }
    Report "$name sample_exit=$sampleExit node=$node samples=$($rows.Count) parked=$parked immediate=$immediate"

    $model = if ($flip) { 'flip' } else { 'blt' }
    $frames = [regex]::Match($output, "(?m)^frames \d+ \(([\d.]+) fps, .*$model model\)")
    if ($TargetHz -and $frames.Success) {
        $frames = [regex]::Match($output, '(?m)^Paced frames: count=\d+ target_hz=\d+ fps=([\d.]+) ')
    }
    $counts = [regex]::Match($output, '(?m)^captures (\d+): red (\d+), blue (\d+), mixed (\d+), mostly-other (\d+)')
    $fps = 0.0
    $usable = $mixed = 0
    $visible = $false
    if ($frames.Success) {
        $fps = [double]::Parse($frames.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture)
    }
    if ($counts.Success) {
        $usable = [int]$counts.Groups[1].Value - [int]$counts.Groups[5].Value
        $mixed = [int]$counts.Groups[4].Value
        $visible = [int]$counts.Groups[2].Value -gt 0 -and [int]$counts.Groups[3].Value -gt 0
    }
    $valid = $exit -in 0,2 -and $sampleExit -eq 0 -and $provenanceExit -eq 0 -and $pathOk -and
             $fps -gt 0 -and $usable -ge $target -and $visible -and (!$Phase4Smoke -or !$flip -or !$mixed)
    Report "$name Valid=$valid Fps=$fps Usable=$usable Mixed=$mixed BothColorsVisible=$visible"
    [pscustomobject]@{ Valid = $valid; Fps = $fps; Usable = $usable; Mixed = $mixed }
}

$failed = $false
try {
    Report "Keep the test window visible. Each case stops at $target usable captures or $seconds seconds."
    foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
        Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
    }
    if ($Phase4Smoke) {
        Remove-Item -LiteralPath Env:VGPU_D3D11_BLT_COPY_NODE -ErrorAction SilentlyContinue
    } else {
        $env:VGPU_D3D11_BLT_COPY_NODE = '1'
    }
    $env:VGPU_TEARCHECK_WINDOW_SIDE = 'R'
    $env:VGPU_TEARCHECK_COUNTS_ONLY = [string]$target
    foreach ($arch in 'x64','x86') {
        $pair = if ($CompareFlip) { 'blt','flip' } else { 'guard','immediate' }
        $order = if ($arch -eq 'x64') { $pair } else { $pair[1],$pair[0] }
        $cases = @{}
        foreach ($mode in $order) {
            $cases[$mode] = Run-Case $arch $mode
        }
        $first = $cases[$pair[0]]
        $second = $cases[$pair[1]]
        $valid = $first.Valid -and $second.Valid
        $matched = $valid -and [Math]::Abs($second.Fps - $first.Fps) -le 0.05 * $first.Fps
        if ($CompareFlip -and $matched) {
            $matched = [Math]::Abs($first.Fps - $TargetHz) -le 0.05 * $TargetHz -and
                       [Math]::Abs($second.Fps - $TargetHz) -le 0.05 * $TargetHz
        }
        Report "$arch ComparisonValid=$valid RatesWithinFivePercent=$matched"
        if ($valid) {
            Report ('{0} {1}MixedPct={2:F3} {3}MixedPct={4:F3}' -f $arch,
                    $pair[0], (100.0 * $first.Mixed / $first.Usable),
                    $pair[1], (100.0 * $second.Mixed / $second.Usable))
        }
        if (!$valid -or ($CompareFlip -and !$matched)) { $failed = $true }
    }
} catch {
    Report "Comparison failed: $_"
    $failed = $true
}
$exitLabel = if ($Phase4Smoke) { 'Phase4PresentSmokeExitCode' }
             elseif ($CompareFlip) { 'BltVsFlipExitCode' }
             else { 'StagingCompareExitCode' }
Report "$exitLabel=$([int]$failed)"
Write-Host "Copy the entire $folder folder to /shared, including summary.txt and the per-case CSVs."
exit ([int]$failed)
