$ErrorActionPreference = 'Stop'

$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2489' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2489.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-d3d9on12-relay-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "Saving results to $folder"

foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES',
         'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY','VGPU_D3D12_ASYNC_PRESENT_COPY') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'
$script:checksPassed = $true

function Report([string]$message) {
    Write-Host $message
    Add-Content -LiteralPath $summary -Value $message -Encoding UTF8
}

function Run-Check([string]$name, [string]$image, [string]$arguments, [string]$passPattern) {
    Report "Running $name"
    $out = Join-Path $folder "$name.stdout.txt"
    $err = Join-Path $folder "$name.stderr.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot $image
        ArgumentList = $arguments
        WorkingDirectory = $folder
        PassThru = $true
        NoNewWindow = $true
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    $process = Start-Process @options
    try {
        $null = $process.Handle
        if ($process.WaitForExit(18000)) {
            $exitCode = $process.ExitCode
            $stdout = [string](Get-Content -LiteralPath $out -Raw)
            $ok = $exitCode -eq 0 -and $stdout -match $passPattern
            Report "$name pass=$ok exit=$exitCode"
            if (!$ok) { $script:checksPassed = $false }
        } else {
            $script:checksPassed = $false
            Report "$name timed out PID=$($process.Id). Requesting termination."
            try { $process.Kill() } catch { Report "TerminateProcess error: $_" }
            $exited = $process.WaitForExit(2500)
            Report "$name exited after terminate=$exited"
            if (!$exited) {
                throw "PID $($process.Id) is still present. Stopping the suite before opening more GPU contexts."
            }
        }

        Get-Content -LiteralPath $out,$err | Select-String -Pattern 'PASS|FAIL|Triton scheduler|returned|readback' |
            ForEach-Object { Report $_.Line }
    } finally {
        $process.Dispose()
    }
}

try {
    foreach ($arch in 'x86','x64') {
        Run-Check "$arch-blt" "$arch\d3d9test.exe" '--on12' '(?m)^\[PASS\] presented '
        $bltLog = [string](Get-Content -LiteralPath (Join-Path $folder "$arch-blt.stderr.txt") -Raw)
        if ($bltLog -notmatch '(?m)^Triton scheduler wait: first direct GPU fence queued') {
            Report "$arch-blt did not exercise direct GPU fence publication."
            $script:checksPassed = $false
        }
        Run-Check "$arch-d3d12-final-fence" "$arch\tearcheck12.exe" '3 80 0 3 0' '(?m)^\[PASS\] final D3D12 fence:'
        $nativeLog = [string](Get-Content -LiteralPath (Join-Path $folder "$arch-d3d12-final-fence.stderr.txt") -Raw)
        if ($nativeLog -notmatch '(?m)^Triton scheduler wait: first inner drain fence relayed') {
            Report "$arch-d3d12-final-fence did not exercise the native D3D12 relay."
            $script:checksPassed = $false
        }
        $probe = "$arch\Check-D3D9On12Shared.exe"
        Run-Check "$arch-d3d11-to-d3d9" $probe '--d3d11' '(?m)^PASS D3D11 to D3D9On12'
        Run-Check "$arch-d3d9-cross-process" $probe '--cross-process' '(?m)^PASS cross-process D3D9On12'
        Run-Check "$arch-return-wait" $probe '--return-wait' '(?m)^PASS D3D9On12 readback waited'
    }
} catch {
    Report "Stopped: $_"
    $script:checksPassed = $false
} finally {
    Report "OverallPass=$script:checksPassed"
    Write-Host "Copy the entire $folder folder to /shared, including stdout and stderr files."
}
if (!$script:checksPassed) { exit 1 }
