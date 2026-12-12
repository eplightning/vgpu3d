param([switch]$ResizeOnly, [switch]$DefaultOnly, [switch]$AsyncCheck, [switch]$CurrentFrame, [switch]$Rgb10, [switch]$Rgb10Default, [switch]$Growth)
$ErrorActionPreference = 'Stop'
$isAdmin = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if ($isAdmin) { throw 'Run from the regular desktop. Only the recorder needs elevation.' }

if ($Rgb10Default) { $Rgb10 = $true }
if ($AsyncCheck -or $CurrentFrame -or $Rgb10 -or $Growth) { $DefaultOnly = $true }
$expectedVersion = if ($Growth) { '1.0.26335.2526' } elseif ($Rgb10Default) { '1.0.26335.2522' } elseif ($Rgb10) { '1.0.26335.2520' } elseif ($CurrentFrame) { '1.0.26335.2519' } elseif ($AsyncCheck) { '1.0.26335.2518' } elseif ($DefaultOnly) { '1.0.26335.2517' } else { '1.0.26335.2516' }
if ($DefaultOnly) {
    Remove-Item Env:VGPU_BLT_BAR,Env:VGPU_BLT_BAR_REUSE,Env:VGPU_BLT_BAR_FAIL_ALLOC,Env:VGPU_BLT_BAR_PROBE -ErrorAction SilentlyContinue
}

function Get-Adapter {
    Get-CimInstance Win32_VideoController | Where-Object {
        $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $expectedVersion -and
        $_.ConfigManagerErrorCode -eq 0
    } | Select-Object -First 1
}
if (!(Get-Adapter)) { throw "Expected a healthy VirtIO GPU adapter on $expectedVersion." }

$ready = Join-Path $env:TEMP ('vgpu-bar-qual-' + [Guid]::NewGuid().ToString('N') + '.ready')
$recorder = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$argsLine = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds 125 -PresentRoute -RestartBarAdapter -ReadyFile "{1}" -ImageName Check-BarBltQual-x64' -f $recorder,$ready
if ($Growth) {
    $argsLine = $argsLine.Replace(' -RestartBarAdapter', '')
} elseif ($Rgb10) {
    $argsLine = $argsLine.Replace(' -RestartBarAdapter', '')
    if ($Rgb10Default) { $argsLine = $argsLine.Replace('-Seconds 125', '-Seconds 55') }
} elseif ($DefaultOnly -and !$AsyncCheck) {
    $argsLine = $argsLine.Replace('-Seconds 125', '-Seconds 75').Replace(' -RestartBarAdapter', '')
} elseif ($ResizeOnly) {
    $argsLine = $argsLine.Replace('-Seconds 125', '-Seconds 60').Replace(' -RestartBarAdapter', '')
}
$worker = Start-Process (Join-Path $PSHOME 'powershell.exe') -Verb RunAs -WindowStyle Hidden -ArgumentList $argsLine -PassThru
$savedStaging = $env:VGPU_BLT_FORCE_STAGING
$savedRgb10 = $env:VGPU_BLT_RGB10
$active = @()
$pass = $true
function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $log -Value $Line -Encoding UTF8
}
function Start-Probe([string]$Arch, [string]$Name, [string]$ArgsText, [bool]$Bar, [bool]$FailAlloc) {
    if (!$DefaultOnly) {
        $env:VGPU_BLT_BAR = if ($Bar) { '1' } else { '0' }
        $env:VGPU_BLT_BAR_REUSE = $env:VGPU_BLT_BAR
        $env:VGPU_BLT_BAR_FAIL_ALLOC = if ($FailAlloc) { '1' } else { '0' }
    }
    $options = @{
        FilePath = Join-Path $PSScriptRoot "Check-BarBltQual-$Arch.exe"
        ArgumentList = $ArgsText
        WorkingDirectory = $folder
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = Join-Path $folder "$Name.stdout.txt"
        RedirectStandardError = Join-Path $folder "$Name.stderr.txt"
    }
    $process = Start-Process @options
    $null = $process.Handle
    Report "$Name PID=$($process.Id)"
    $process
}
function Complete-Probe([Diagnostics.Process]$Process, [string]$Name, [int]$Expected, [int]$Timeout) {
    if (!$Process.WaitForExit($Timeout)) {
        $Process.Kill()
        $null = $Process.WaitForExit(4000)
        Report "$Name timed out"
        return $false
    }
    if ($Growth -and $Name -like '*-11-bgrx-srgb' -and $Process.ExitCode -eq 77) {
        $routes.Remove([string]$Process.Id)
        Get-Content -LiteralPath (Join-Path $folder "$Name.stdout.txt") | ForEach-Object { Report $_ }
        Report "$Name skipped (no display support)"
        return $true
    }
    Report "$Name ExitCode=$($Process.ExitCode) expected=$Expected"
    Get-Content -LiteralPath (Join-Path $folder "$Name.stdout.txt") | ForEach-Object { Report $_ }
    if ($Rgb10 -and $Name -like '*-9on12-*-rgb10-*' -and $Process.ExitCode -eq 77) {
        $script:skip9 = $true
        return $true
    }
    $Process.ExitCode -eq $Expected
}
function Run-Probe([string]$Arch, [string]$Name, [string]$ArgsText, [bool]$Bar, [bool]$FailAlloc) {
    $process = Start-Probe $Arch $Name $ArgsText $Bar $FailAlloc
    try { Complete-Probe $process $Name 0 10000 } finally { $process.Dispose() }
}

try {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $watch.Elapsed.TotalSeconds -lt 20) {
        Start-Sleep -Milliseconds 100
    }
    if (!(Test-Path -LiteralPath $ready)) { throw 'The elevated recorder did not arm.' }
    $folder = (Get-Content -LiteralPath $ready -Raw).Trim()
    $log = Join-Path $folder 'bar-qualification.txt'
    Report "DriverVersion=$expectedVersion Results=$folder"

    if ($Growth) {
        Remove-Item Env:VGPU_BLT_RGB10 -ErrorAction SilentlyContinue
        $routes = @{}
        foreach ($arch in 'x64','x86') {
            $modes = if ($arch -eq 'x64') { 'bar','staging','staging','bar' } else { 'staging','bar','bar','staging' }
            $run = 0
            foreach ($mode in $modes) {
                $run++
                $env:VGPU_BLT_FORCE_STAGING = if ($mode -eq 'staging') { '1' } else { '0' }
                $name = "$arch-11-1080p-$run-$mode"
                $proc = Start-Probe $arch $name '11 1080p' $false $false
                try {
                    $routes[[string]$proc.Id] = $mode
                    if (!(Complete-Probe $proc $name 0 10000)) { $pass = $false }
                } finally { $proc.Dispose() }
            }
            Remove-Item Env:VGPU_BLT_FORCE_STAGING -ErrorAction SilentlyContinue
            foreach ($fmt in 'rgba','rgba-srgb','bgra-srgb','bgrx-srgb','rgb10') {
                $name = "$arch-11-$fmt"
                $proc = Start-Probe $arch $name "11 1080p $fmt" $false $false
                try {
                    $routes[[string]$proc.Id] = 'bar'
                    if (!(Complete-Probe $proc $name 0 10000)) { $pass = $false }
                } finally { $proc.Dispose() }
            }
            foreach ($api in '11','9on12') {
                if (!(Run-Probe $arch "$arch-$api-growth" "$api 1080p resize" $false $false)) { $pass = $false }
            }
            foreach ($fmt in 'rgba','rgba-srgb','rgb10') {
                $name = "$arch-interop-$fmt"
                $options = @{
                    FilePath = Join-Path $PSScriptRoot "Check-BltInterop-$arch.exe"
                    WorkingDirectory = $folder
                    NoNewWindow = $true
                    PassThru = $true
                    RedirectStandardOutput = Join-Path $folder "$name.stdout.txt"
                    RedirectStandardError = Join-Path $folder "$name.stderr.txt"
                }
                if ($fmt -ne 'rgb10') { $options.ArgumentList = $fmt }
                $proc = Start-Process @options
                try {
                    $null = $proc.Handle
                    Report "$name PID=$($proc.Id)"
                    if (!(Complete-Probe $proc $name 0 10000)) { $pass = $false }
                } finally { $proc.Dispose() }
            }
        }
    } elseif ($Rgb10Default) {
        foreach ($arch in 'x64','x86') {
            Remove-Item Env:VGPU_BLT_RGB10 -ErrorAction SilentlyContinue
            foreach ($size in '1080p','4k') {
                if (!(Run-Probe $arch "$arch-11-$size-rgb10-default" "11 $size rgb10" $false $false)) { $pass = $false }
            }
            if (!(Run-Probe $arch "$arch-11-resize-rgb10-default" '11 1080p rgb10-resize' $false $false)) { $pass = $false }
            $env:VGPU_BLT_RGB10 = '0'
            if (!(Run-Probe $arch "$arch-11-1080p-rollback" '11 1080p rgb10' $false $false)) { $pass = $false }
            Remove-Item Env:VGPU_BLT_RGB10 -ErrorAction SilentlyContinue
            $name = "$arch-interop"
            $proc = Start-Process -FilePath (Join-Path $PSScriptRoot "Check-Rgb10Interop-$arch.exe") -WorkingDirectory $folder -NoNewWindow -PassThru `
                -RedirectStandardOutput (Join-Path $folder "$name.stdout.txt") -RedirectStandardError (Join-Path $folder "$name.stderr.txt")
            try {
                $null = $proc.Handle
                Report "$name PID=$($proc.Id)"
                if (!(Complete-Probe $proc $name 0 10000)) { $pass = $false }
            } finally { $proc.Dispose() }
        }
    } elseif ($Rgb10) {
        foreach ($arch in 'x64','x86') {
            $script:skip9 = $false
            foreach ($api in '11','9on12') {
                $env:VGPU_BLT_RGB10 = '1'
                if (!(Run-Probe $arch "$arch-$api-1080p-control" "$api 1080p" $false $false)) { $pass = $false }
                foreach ($size in '1080p','4k') {
                    foreach ($mode in 'cpu','gpu') {
                        if ($api -eq '9on12' -and $script:skip9) { break }
                        $env:VGPU_BLT_RGB10 = if ($mode -eq 'gpu') { '1' } else { '0' }
                        if (!(Run-Probe $arch "$arch-$api-$size-rgb10-$mode" "$api $size rgb10" $false $false)) { $pass = $false }
                    }
                }
                if ($api -eq '9on12' -and $script:skip9) { continue }
                $env:VGPU_BLT_RGB10 = '1'
                if (!(Run-Probe $arch "$arch-$api-resize-rgb10-gpu" "$api 1080p rgb10-resize" $false $false)) { $pass = $false }
            }
        }
    }
    if ($Rgb10) {
        $flip = Start-Process -FilePath (Join-Path $PSScriptRoot 'tearcheck12.exe') -WorkingDirectory $folder -NoNewWindow -PassThru `
            -ArgumentList '3 1 0 3 0 0 10' -RedirectStandardOutput (Join-Path $folder 'flip.stdout.txt') `
            -RedirectStandardError (Join-Path $folder 'flip.stderr.txt')
        try {
            $null = $flip.Handle
            Report "flip PID=$($flip.Id)"
            if (!(Complete-Probe $flip 'flip' 0 12000)) { $pass = $false }
            if ([string](Get-Content (Join-Path $folder 'flip.stdout.txt') -Raw) -notmatch 'Visible colors: red=[1-9][0-9]* blue=[1-9][0-9]*') { $pass = $false }
        } finally { $flip.Dispose() }
        Report 'Pixel checks only. Verify the GPU route separately in blt-import.xml.'
    } elseif ($DefaultOnly -and !$Growth) {
        foreach ($arch in 'x64','x86') {
            foreach ($api in '11','9on12') {
                foreach ($size in '1080p','4k') {
                    if (!(Run-Probe $arch "$arch-$api-$size-default" "$api $size" $false $false)) { $pass = $false }
                    if ($CurrentFrame -and $api -eq '11') {
                        if (!(Run-Probe $arch "$arch-$api-$size-coherent" "$api $size rgba" $false $false)) { $pass = $false }
                    }
                }
                if (!(Run-Probe $arch "$arch-$api-resize-default" "$api 1080p resize" $false $false)) { $pass = $false }
            }
        }
    } elseif ($ResizeOnly) {
        foreach ($arch in 'x64','x86') {
            foreach ($api in '11','9on12') {
                if (!(Run-Probe $arch "$arch-$api-resize-staging" "$api 1080p resize" $false $false)) { $pass = $false }
                if (!(Run-Probe $arch "$arch-$api-resize-bar" "$api 1080p resize" $true $false)) { $pass = $false }
            }
        }
    } elseif (!$Growth) {
        foreach ($arch in 'x64','x86') {
            if (!(Run-Probe $arch "$arch-11-staging" '11 1080p' $false $false)) { $pass = $false }
            if (!(Run-Probe $arch "$arch-11-bar" '11 1080p' $true $false)) { $pass = $false }
            foreach ($api in '11','9on12') {
                if (!(Run-Probe $arch "$arch-$api-resize" "$api 1080p resize" $true $false)) { $pass = $false }
                if (!(Run-Probe $arch "$arch-$api-allocation-failure" "$api 1080p" $true $true)) { $pass = $false }
            }
        }
    }

    if (!$DefaultOnly -or $AsyncCheck) {
        foreach ($api in '11','9on12') {
            $name = "x64-$api-active"
            $active += @{ Name = $name; Proc = (Start-Probe 'x64' $name "$api 1080p active" $true $false) }
        }
        $watch.Restart()
        $armed = $false
        while ($watch.Elapsed.TotalSeconds -lt 12) {
            $armed = $true
            foreach ($case in $active) {
                $path = Join-Path $folder "$($case.Name).stdout.txt"
                $contents = [string](Get-Content -LiteralPath $path -Raw -ErrorAction SilentlyContinue)
                if ($case.Proc.HasExited -or $contents -notmatch 'Active BAR workload ready') { $armed = $false }
            }
            if ($armed) { break }
            Start-Sleep -Milliseconds 100
        }
        if (!$armed) { throw 'Both active probes must report readiness before the adapter restart.' }

        Report 'Both active probes are presenting. Requesting one non-reboot adapter restart.'
        'Visible BAR buffer held for adapter restart' | Set-Content -LiteralPath (Join-Path $folder 'bar-stop.stdout.txt')
        foreach ($case in $active) {
            if (!(Complete-Probe $case.Proc $case.Name 3 20000)) { $pass = $false }
        }
        $restartPath = Join-Path $folder 'bar-restart.txt'
        $restart = ''
        $watch.Restart()
        while ($watch.Elapsed.TotalSeconds -lt 20) {
            $restart = [string](Get-Content -LiteralPath $restartPath -Raw -ErrorAction SilentlyContinue)
            if ($restart -match '(?m)^ExitCode=\d+' -and (Get-Adapter)) { break }
            Start-Sleep -Milliseconds 250
        }
        if ($restart -notmatch '(?m)^ExitCode=0\s*$' -or !(Get-Adapter)) {
            throw 'Adapter restart did not complete successfully.'
        }
        Report 'Adapter status=OK PnP restart exit=0'
        foreach ($arch in 'x64','x86') {
            foreach ($api in '11','9on12') {
                if (!(Run-Probe $arch "$arch-$api-fresh" "$api 1080p" $true $false)) { $pass = $false }
            }
        }
    }
} catch {
    $pass = $false
    if ($log) { Report "FAIL: $_" } else { Write-Host "FAIL: $_" }
} finally {
    foreach ($case in $active) {
        if (!$case.Proc.HasExited) { $case.Proc.Kill() }
        $case.Proc.Dispose()
    }
    Remove-Item -LiteralPath $ready -ErrorAction SilentlyContinue
    if ($Growth) { $env:VGPU_BLT_FORCE_STAGING = $savedStaging }
    if ($Rgb10 -or $Growth) { $env:VGPU_BLT_RGB10 = $savedRgb10 }
    if ($log) { Report "ProbeExitChecksPassed=$pass" }
    $null = $worker.WaitForExit(135000)
    $worker.Dispose()
    if ($Rgb10 -and $folder) {
        $xml = Join-Path $folder 'blt-import.xml'
        if (Test-Path -LiteralPath $xml) {
            $count11 = 0
            $count12 = 0
            foreach ($line in [IO.File]::ReadLines($xml)) {
                if ($line.Contains('Blt11 RGB10 GPU')) { $count11++ }
                if ($line.Contains('Blt12 RGB10 GPU')) { $count12++ }
            }
            Report "GPU conversions D3D11=$count11 D3D12=$count12"
            if (!$count11) { Report 'No D3D11 GPU conversion observed.'; $pass = $false }
            if ($Rgb10Default -and $count11 -lt 1320) { Report "Expected 1320 default D3D11 conversions."; $pass = $false }
            if (!$count12) { Report 'D3D12 legacy GPU conversion still unverified.' }
        } else { Report 'Missing route capture.'; $pass = $false }
    }
    if ($Growth -and $folder) {
        $xml = Join-Path $folder 'blt-import.xml'
        if (Test-Path -LiteralPath $xml) {
            $counts = @{}
            $owner = ''
            foreach ($line in [IO.File]::ReadLines($xml)) {
                if ($line -match '<Execution ProcessID="(\d+)"') { $owner = $Matches[1] }
                if (!$routes.ContainsKey($owner)) { continue }
                if ($line.Contains('BAR D3D11 frame allocation=')) { $counts["$owner-bar"]++ }
                if ($line.Contains('Blt11 staging size=')) { $counts["$owner-staging"]++ }
            }
            foreach ($owner in $routes.Keys) {
                $mode = $routes[$owner]
                $barFrames = [int]$counts["$owner-bar"]
                $stagedFrames = [int]$counts["$owner-staging"]
                Report "PID=$owner expected=$mode BAR=$barFrames staging=$stagedFrames"
                if ($counts["$owner-$mode"] -lt 180) { $pass = $false }
            }
        } else { Report 'Missing route capture.'; $pass = $false }
    }
    if ($log -and ($Rgb10 -or $Growth)) { Report "OverallPass=$pass" }
    if ($folder) { Write-Host "Copy this complete folder to /shared: $folder" }
}
if (!$pass) { exit 1 }
