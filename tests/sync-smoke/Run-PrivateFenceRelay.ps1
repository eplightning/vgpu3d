param([string]$ResultDirectory)

$ErrorActionPreference = 'Stop'

$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2493' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2493.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = if ($ResultDirectory) { $ResultDirectory } else {
    Join-Path $desktop ('vgpu-private-fence-relay-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
}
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

function Run-Check([string]$name, [string]$image, [string]$arguments, [string]$passPattern, [string]$fenceLog) {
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
            $stderr = [string](Get-Content -LiteralPath $err -Raw)
            $ok = $exitCode -eq 0 -and $stdout -match $passPattern -and $stderr -match $fenceLog -and
                $stderr -notmatch '(?m)^Triton scheduler relay: .*failed=[1-9]'
            Report "$name pass=$ok exit=$exitCode"
            if (!$ok) { $script:checksPassed = $false }
        } else {
            $script:checksPassed = $false
            throw "$name timed out with PID $($process.Id) still running. Capture a full live kernel dump before ending it."
        }

        Get-Content -LiteralPath $out,$err | Select-String -Pattern 'PASS|FAIL|Triton scheduler|returned|readback' |
            ForEach-Object { Report $_.Line }
    } finally {
        $process.Dispose()
    }
}

try {
    $direct = '(?m)^Triton scheduler wait: first direct GPU fence queued\s*$'
    $native = '(?m)^Triton scheduler wait: first inner drain fence relayed\s*$'
    $private = '(?m)^Triton scheduler wait: first inner drain fence relayed from private device\s*$'
    $presented = '(?m)^\[PASS\] presented '
    $finalFence = '(?m)^\[PASS\] final D3D12 fence:'

    foreach ($arch in 'x86','x64') {
        $d3d9 = "$arch\d3d9test.exe"
        $d3d12 = "$arch\tearcheck12.exe"
        $handoffs = "$arch\Check-D3D9On12Shared.exe"
        Remove-Item Env:VGPU_D3D12_DRAIN_FENCE_RELAY -ErrorAction SilentlyContinue
        Run-Check "$arch-native-d3d12" $d3d12 '3 80 0 3 0' $finalFence $private
        for ($i = 1; $i -le 2; $i++) {
            $case = "$arch-blt-default-$i"
            Run-Check $case $d3d9 '--on12' $presented $private
            $caseLog = [string](Get-Content -LiteralPath (Join-Path $folder "$case.stderr.txt") -Raw)
            if ($caseLog -notmatch $private) {
                Report "Skipping further $arch BLT repetitions because the private signal was not observed."
                break
            }
        }
        Run-Check "$arch-default-return-wait" $handoffs '--return-wait' '(?m)^PASS D3D9On12 readback waited' $private

        $env:VGPU_D3D12_DRAIN_FENCE_RELAY = '0'
        Run-Check "$arch-blt-direct-rollback" $d3d9 '--on12' $presented $direct
        $env:VGPU_D3D12_DRAIN_FENCE_RELAY = '1'
        Run-Check "$arch-native-d3d12-app-device-rollback" $d3d12 '3 80 0 3 0' $finalFence $native
    }
} catch {
    Report "Stopped: $_"
    $script:checksPassed = $false
} finally {
    Report "OverallPass=$script:checksPassed"
    Write-Host "Copy the entire $folder folder to /shared, including stdout and stderr files."
}
if (!$script:checksPassed) { exit 1 }
