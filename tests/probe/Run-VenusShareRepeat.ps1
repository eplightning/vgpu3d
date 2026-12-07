$ErrorActionPreference = 'Stop'
$exe = Join-Path $PSScriptRoot 'Check-VenusOptimalShare.exe'
$icd = Join-Path $PSScriptRoot 'venus-optimal-test.dll'
if (!(Test-Path -LiteralPath $exe) -or !(Test-Path -LiteralPath $icd)) {
    throw 'Copy the entire test folder to Windows before running.'
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$results = Join-Path $desktop "vgpu-venus-share-repeat-$stamp"
New-Item -ItemType Directory -Path $results | Out-Null
$summary = Join-Path $results 'summary.txt'

function Write-Result([string]$Message) {
    Add-Content -LiteralPath $summary -Value $Message -Encoding UTF8
    Write-Host $Message
}

Write-Result "Results in $results"
$drivers = Get-CimInstance Win32_PnPSignedDriver -Filter "DeviceClass='DISPLAY'"
foreach ($driver in $drivers) {
    Write-Result "Display driver $($driver.DeviceName) $($driver.DriverVersion)"
}

$env:VN_DEBUG = 'init,result'
Remove-Item Env:VN_VGPU_NO_LINEAR -ErrorAction SilentlyContinue
$run = 0
$overall = 0
foreach ($mode in @('linear', 'optimal', 'optimal', 'linear')) {
    $run += 1
    $env:VN_TEST_EXTERNAL_OPTIMAL = if ($mode -eq 'optimal') { '1' } else { '0' }
    $prefix = Join-Path $results ('{0:D2}-{1}' -f $run, $mode)
    $stdout = "$prefix.txt"
    $stderr = "$prefix.stderr.txt"
    Write-Result "Starting run $run ($mode)"
    $child = Start-Process -FilePath $exe -ArgumentList $mode -WorkingDirectory $results `
        -NoNewWindow -PassThru -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    try {
        $null = $child.Handle
        if (!$child.WaitForExit(15000)) {
            try { $child.Kill() } catch [InvalidOperationException] {}
            [void]$child.WaitForExit(2000)
            Write-Result "Run $run ($mode) timed out. Ending the batch."
            $overall = 1
            break
        }
        $exitCode = $child.ExitCode
        $matches = @(Select-String -LiteralPath $stdout -Pattern '^PASS two Venus contexts').Count
        Write-Result "Run $run ($mode) exit=$exitCode pixelChecks=$matches/4"
        foreach ($line in (Select-String -LiteralPath $stdout -Pattern '^(Warming up|PASS both|PASS two|FAIL|UNSUPPORTED)')) {
            Write-Result "  $($line.Line)"
        }
        if ($exitCode -ne 0 -or $matches -ne 4) { $overall = 1 }
    } finally {
        $child.Dispose()
    }
}
Write-Result "ProbeExitCode=$overall"
exit $overall
