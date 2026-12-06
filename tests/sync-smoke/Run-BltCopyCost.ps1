param([string]$CdbPath)

$ErrorActionPreference = 'Stop'
if (!$CdbPath) {
    $CdbPath = "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\cdb.exe"
    if (!(Test-Path -LiteralPath $CdbPath)) {
        $CdbPath = (Get-Command cdb.exe -ErrorAction Stop).Source
    }
}
$exe = Join-Path $PSScriptRoot 'tearcheck.exe'
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-blt-copy-cost-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'No healthy VirtIO GPU adapter found.' }
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Value $Line -Encoding UTF8
}

foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_TEARCHECK_COUNTS_ONLY') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
$env:VGPU_STATS_EVERY = '60'
foreach ($size in '1920x1080','3840x2160') {
    Report "Running $size RGBA8 at a target of 60 fps"
    $env:VGPU_TEARCHECK_BUFFER_SIZE = $size
    $log = Join-Path $folder "$size.cdb.log"
    $output = Join-Path $folder "$size.out.txt"
    $errors = Join-Path $folder "$size.err.txt"
    $arguments = '-g -G -logo "{0}" "{1}" 5 4 1 1 1 0 60' -f $log,$exe
    $process = Start-Process -FilePath $CdbPath -ArgumentList $arguments -PassThru -NoNewWindow `
        -WorkingDirectory $folder -RedirectStandardOutput $output -RedirectStandardError $errors
    try {
        if (!$process.WaitForExit(25000)) {
            $process.Kill()
            $null = $process.WaitForExit(3000)
            Report "$size FAILED (debugger timed out)"
            continue
        }
        if (!(Test-Path -LiteralPath $log)) {
            Report "$size FAILED (no debugger log)"
            continue
        }
        $pattern = 'Triton: vgpu: blt stats ' + $size + ' avg us: wait=(\d+) lock=(\d+) copy=(\d+) unlock=(\d+) gap=(\d+)'
        $matchesByBlock = @(Select-String -LiteralPath $log -Pattern $pattern)
        if ($matchesByBlock.Count -lt 2) {
            Report "$size FAILED (insufficient matching BLT statistics)"
            continue
        }
        $index = 0
        $rows = foreach ($match in $matchesByBlock) {
            $group = $match.Matches[0].Groups
            [pscustomobject]@{
                Block = (++$index)
                WaitUs = [int]$group[1].Value
                LockUs = [int]$group[2].Value
                CopyUs = [int]$group[3].Value
                UnlockUs = [int]$group[4].Value
                GapUs = [int]$group[5].Value
            }
        }
        $rows | Export-Csv -LiteralPath (Join-Path $folder "$size.csv") -NoTypeInformation -Encoding UTF8
        $copy = @($rows | Select-Object -Skip 1 | ForEach-Object CopyUs)
        $stats = $copy | Measure-Object -Average -Minimum -Maximum
        Report ('{0} CopyUsPerFrame={1:F1} MinBlock={2} MaxBlock={3} Blocks={4}' -f
            $size,$stats.Average,$stats.Minimum,$stats.Maximum,$copy.Count)
        Get-Content -LiteralPath $output | Select-String 'frames|pace|\[FAIL\]' | ForEach-Object { Report $_.Line }
    } finally {
        $process.Dispose()
    }
}
Write-Host "Copy the entire $folder folder to /shared, including the per-size CDB logs and CSVs."
