param([switch]$NoTrace)

$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2463' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2463.' }

$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-cdd-route-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
"QpcFrequency=$([Diagnostics.Stopwatch]::Frequency)" | Add-Content -LiteralPath $summary -Encoding UTF8
"Display=$($adapter.CurrentHorizontalResolution)x$($adapter.CurrentVerticalResolution)" |
    Add-Content -LiteralPath $summary -Encoding UTF8
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_D3D11_BLT_COPY_NODE') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}

function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Snapshot([string]$name) {
    $csv = Join-Path $folder "$name.csv"
    & (Join-Path $PSScriptRoot 'read-sync-timing.exe') --cdd-routes | Set-Content -LiteralPath $csv -Encoding UTF8
    if ($LASTEXITCODE -ne 0) { throw "CDD route read failed with exit $LASTEXITCODE." }
    Import-Csv -LiteralPath $csv
}

function Run-Case([string]$name,[string]$exe,[string]$argsLine,[int]$timeout) {
    Report "Running $name"
    $out = Join-Path $folder "$name.out.txt"
    $err = Join-Path $folder "$name.err.txt"
    $start = [Diagnostics.Stopwatch]::GetTimestamp()
    $arguments = @{
        FilePath = Join-Path $PSScriptRoot $exe
        ArgumentList = $argsLine
        WorkingDirectory = $folder
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    $process = Start-Process @arguments
    $pidOfTest = $process.Id
    $rowsById = @{}
    $clock = [Diagnostics.Stopwatch]::StartNew()
    try {
        $null = $process.Handle
        do {
            $exited = $process.WaitForExit(500)
            foreach ($row in Snapshot 'snapshot') {
                if ([long]$row.qpc -ge $start) {
                    $rowsById["$($row.kind),$($row.qpc),$($row.pid),$($row.fence)"] = $row
                }
            }
        } until ($exited -or $clock.ElapsedMilliseconds -ge $timeout)
        if ($exited) {
            $exit = $process.ExitCode
        } else {
            $process.Kill()
            $null = $process.WaitForExit(2000)
            $exit = -1
        }
    } finally {
        $process.Dispose()
    }
    $rows = @($rowsById.Values | Sort-Object { [long]$_.qpc })
    $rows | Export-Csv -LiteralPath (Join-Path $folder "$name.csv") -NoTypeInformation -Encoding UTF8
    $requests = @($rows | Where-Object kind -eq '1')
    $owned = @($rows | Where-Object { $_.kind -eq '2' -and $_.owner_pid -eq $pidOfTest })
    $destinations = @($owned | Where-Object has_destination -eq '1')
    $texture = @($destinations | Where-Object { $_.standard_type -eq '4' -and $_.surface_type -eq '1' }).Count
    $nonstandard = @($destinations | Where-Object standard_type -eq '0').Count
    $staging = @($destinations | Where-Object {
        $_.standard_type -eq '3' -or ($_.standard_type -eq '4' -and $_.surface_type -in '2','3','5')
    }).Count
    $other = $destinations.Count - $texture - $staging - $nonstandard
    $complete = @($rows | Where-Object { $_.kind -eq '3' -and $_.owner_pid -eq $pidOfTest }).Count
    $types = ($requests | Group-Object surface_type,status | ForEach-Object { "$($_.Name)=$($_.Count)" }) -join ' '
    Report "$name ExitCode=$exit Pid=$pidOfTest CddRequests=$($requests.Count) Types=$types"
    Report "$name PresentCalls=$($owned.Count) BltDmaCompletions=$complete GdiTextureDestinations=$texture StandardStagingDestinations=$staging NonStandardDestinations=$nonstandard OtherDestinations=$other"
    Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
}

$null = @(Snapshot 'startup')
$trace = $null
$recordStatus = Join-Path $folder 'record-status.txt'
try {
    if (!$NoTrace) {
        $script = Join-Path $PSScriptRoot 'Record-CddRoute.ps1'
        $arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Directory "{1}" -OwnerPid {2}' -f $script,$folder,$PID
        try {
            $trace = Start-Process powershell.exe -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
            $clock = [Diagnostics.Stopwatch]::StartNew()
            while (!(Test-Path -LiteralPath $recordStatus) -and !$trace.HasExited -and $clock.Elapsed.TotalSeconds -lt 15) {
                Start-Sleep -Milliseconds 100
            }
        } catch {
            Report "RecorderLaunchError=$_"
        }
    }
    Run-Case 'd3d11-blt' 'tearcheck.exe' '5 80 1 1 1 0' 14000
    Run-Case 'd3d9on12' 'd3d9test.exe' '--on12' 14000
    $clip = Join-Path $PSScriptRoot 'sync-10s.wmv'
    Run-Case 'stock-evr' 'Check-Evr-Startup.exe' ('--evr-start-video "{0}"' -f $clip) 18000
} finally {
    if ($trace) {
        New-Item -ItemType File -Path (Join-Path $folder 'record-stop') -Force | Out-Null
        $null = $trace.WaitForExit(10000)
        $trace.Dispose()
    }
    if (Test-Path -LiteralPath $recordStatus) {
        Report "DwmTraceStatus=$(Get-Content -LiteralPath $recordStatus -Raw)"
    }
    Write-Host "Copy the entire $folder folder to /shared, including the per-case CSVs and dwm-frame.etl."
}
