$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -in '1.0.26335.2446','1.0.26335.2447' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2446 or 1.0.26335.2447.' }
$relayDefault = $adapter.DriverVersion -eq '1.0.26335.2447'
Get-ChildItem Env: | Where-Object {
    $_.Name -like 'VN_VGPU_TEST_*' -or $_.Name -like 'VGPU_PHASE2_HOL_*' -or
    $_.Name -in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_D3D12_SCHEDULER_WAIT',
                'VGPU_PHASE1_CPU_PUBLISH','VGPU_D3D12_ASYNC_PRESENT_COPY',
                'VGPU_PHASE1_TEST_DRAIN_RELAY','VGPU_D3D12_DRAIN_FENCE_RELAY'
} | ForEach-Object { Remove-Item -LiteralPath "Env:$($_.Name)" }
$env:VGPU_D3D12_SCHEDULER_TIMING = '1'

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-phase1-drain-fence-relay-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$message) {
    Write-Host $message
    Add-Content -LiteralPath $summary -Value $message -Encoding UTF8
}

$failed = $false
$modes = if ($relayDefault) { 'default','rollback' } else { 'packet','relay' }
foreach ($arch in 'x64','x86') {
    foreach ($test in 'held-marker','forward-progress','present') {
        foreach ($mode in $modes) {
            $usingRelay = $mode -in 'default','relay'
            Remove-Item -LiteralPath 'Env:VGPU_PHASE1_TEST_DRAIN_RELAY','Env:VGPU_D3D12_DRAIN_FENCE_RELAY' -ErrorAction SilentlyContinue
            if (!$usingRelay) { $env:VGPU_D3D12_DRAIN_FENCE_RELAY = '0' }
            if ($mode -eq 'relay') {
                if ($test -eq 'held-marker') { $env:VGPU_PHASE1_TEST_DRAIN_RELAY = '1' }
                else { $env:VGPU_D3D12_DRAIN_FENCE_RELAY = '1' }
            }
            $case = "$arch-$test-$mode"
            $directory = Join-Path $folder $case
            $null = New-Item -ItemType Directory -Path $directory
            $program = Join-Path $PSScriptRoot "Check-RingFence-$arch.exe"
            $arguments = switch ($test) {
                'held-marker' { '--marker-process' }
                'forward-progress' { '--d3d12-forward-progress' }
                'present' { '5 80 0 3 0' }
            }
            if ($test -eq 'present') { $program = Join-Path $PSScriptRoot "$arch\tearcheck12.exe" }
            $out = Join-Path $directory 'probe.out.txt'
            $err = Join-Path $directory 'probe.err.txt'
            $options = @{
                FilePath = $program
                ArgumentList = $arguments
                WorkingDirectory = $directory
                NoNewWindow = $true
                PassThru = $true
                RedirectStandardOutput = $out
                RedirectStandardError = $err
            }
            $process = Start-Process @options
            try {
                $null = $process.Handle
                $exitCode = if ($process.WaitForExit(25000)) { $process.ExitCode } else { -1 }
            } finally {
                if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(2000) }
                $process.Dispose()
            }

            $evidence = $err
            $valid = $exitCode -eq 0
            if ($test -eq 'held-marker') {
                $evidence = Join-Path $directory 'child.err.txt'
                $observation = Join-Path $directory 'child.out.txt'
                $phase1 = if ($usingRelay) { 'completed' } else { 'pending' }
                $pattern = "host=completed WDDM=pending D3D12=$phase1"
                $valid = $valid -and (Test-Path -LiteralPath $observation) -and
                    (Select-String -LiteralPath $observation -Pattern $pattern -Quiet)
            }
            $activation = if ($usingRelay) { 'first inner drain fence relayed' } else { 'first direct GPU fence queued' }
            $valid = $valid -and (Test-Path -LiteralPath $evidence) -and
                (Select-String -LiteralPath $evidence -Pattern $activation -Quiet)
            if ($usingRelay) {
                $valid = $valid -and (Select-String -LiteralPath $evidence -Pattern 'Triton scheduler relay: queued=[1-9]\d* published=[1-9]\d* busy=\d+ failed=0\s*$' -Quiet)
            }
            if ($test -eq 'present') {
                $valid = $valid -and (Select-String -LiteralPath $out -Pattern '\[PASS\] final D3D12 fence' -Quiet) -and
                    (Select-String -LiteralPath $out -Pattern '\[PASS\] mixed-frame captures: 0 of [1-9]\d*' -Quiet)
            }
            Report "$case exit=$exitCode pass=$valid"
            foreach ($name in 'probe.out.txt','probe.err.txt','child.out.txt','child.err.txt') {
                $file = Join-Path $directory $name
                if (Test-Path -LiteralPath $file) {
                    Add-Content -LiteralPath $summary -Value "[$case/$name]" -Encoding UTF8
                    Get-Content -LiteralPath $file | Add-Content -LiteralPath $summary -Encoding UTF8
                }
            }
            if (!$valid) { $failed = $true }
        }
    }
}
Write-Host "Copy $summary to /shared."
if ($failed) { exit 1 }
