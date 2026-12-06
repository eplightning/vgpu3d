param(
    [string]$DriverVersion = '1.0.26335.2419',
    [switch]$RequireMsaa
)

$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
        $_.ConfigManagerErrorCode -eq 0 -and $_.DriverVersion -eq $DriverVersion
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter with driver $DriverVersion." }

Remove-Item Env:VN_PERF, Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES -ErrorAction SilentlyContinue
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-shared-import-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
$status = 0
foreach ($arch in 'x64','x86') {
    $stdout = Join-Path $folder "$arch.out.txt"
    $stderr = Join-Path $folder "$arch.err.txt"
    $options = @{
        FilePath = Join-Path (Join-Path $PSScriptRoot $arch) 'Check-SharedTextures.exe'
        WorkingDirectory = $folder
        PassThru = $true
        RedirectStandardOutput = $stdout
        RedirectStandardError = $stderr
    }
    $process = Start-Process @options
    $null = $process.Handle
    if (!$process.WaitForExit(15000)) {
        if (!$process.HasExited) { $process.Kill() }
        $null = $process.WaitForExit(1000)
        "$arch FAIL timed out" | Tee-Object -FilePath $summary -Append
        $status = 1
        continue
    }

    $out = [string](Get-Content -LiteralPath $stdout -Raw)
    $passed = $process.ExitCode -eq 0 -and
        $out -match '(?m)^PASS BGRA\s+legacy' -and $out -match '(?m)^PASS BGRA\s+NT' -and
        $out -match '(?m)^PASS A8\s+legacy' -and $out -match '(?m)^PASS A8\s+NT'
    if ($RequireMsaa) {
        $passed = $passed -and $out -match '(?m)^PASS A8\s+NT\s+Resolve private MSAA'
    }
    "$arch shared textures pass=$passed exit=$($process.ExitCode)" | Tee-Object -FilePath $summary -Append
    Get-Content -LiteralPath $stdout,$stderr | Tee-Object -FilePath $summary -Append
    if (!$passed) { $status = 1 }
}
"Summary: $summary" | Write-Host
exit $status
