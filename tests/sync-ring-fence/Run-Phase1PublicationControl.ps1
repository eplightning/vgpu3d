$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2445' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2445.' }
Get-ChildItem Env: | Where-Object {
    $_.Name -like 'VN_VGPU_TEST_*' -or $_.Name -like 'VGPU_PHASE2_HOL_*' -or
    $_.Name -in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_D3D12_SCHEDULER_WAIT'
} | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase1-publication-control-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

$failed = $false
foreach ($arch in 'x64','x86') {
    foreach ($mode in 'wddm-marker','relay','drain') {
        if ($mode -eq 'wddm-marker') {
            Remove-Item Env:VGPU_PHASE1_CPU_PUBLISH -ErrorAction SilentlyContinue
        } else {
            $env:VGPU_PHASE1_CPU_PUBLISH = $mode
        }
        $case = "$arch-$mode"
        $directory = Join-Path $folder $case
        $null = New-Item -ItemType Directory -Path $directory
        $options = @{
            FilePath = Join-Path $PSScriptRoot "Check-RingFence-$arch.exe"
            ArgumentList = '--marker-process'
            WorkingDirectory = $directory
            NoNewWindow = $true
            PassThru = $true
            RedirectStandardOutput = Join-Path $directory 'probe.out.txt'
            RedirectStandardError = Join-Path $directory 'probe.err.txt'
        }
        $process = Start-Process @options
        try {
            $null = $process.Handle
            $exitCode = if ($process.WaitForExit(25000)) { $process.ExitCode } else { -1 }
        } finally {
            if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
            $process.Dispose()
        }
        "$case exit=$exitCode" | Add-Content -LiteralPath $summary -Encoding UTF8
        Write-Host "$case exit=$exitCode"
        foreach ($name in 'probe.out.txt','probe.err.txt','child.out.txt','child.err.txt') {
            $file = Join-Path $directory $name
            if (Test-Path -LiteralPath $file) {
                "[$case/$name]" | Add-Content -LiteralPath $summary -Encoding UTF8
                Get-Content -LiteralPath $file | Add-Content -LiteralPath $summary -Encoding UTF8
            }
        }
        if ($exitCode -ne 0) { $failed = $true }
    }
}
Write-Host "Copy $summary to /shared."
if ($failed) { exit 1 }
