param([switch]$ResizeOnly, [switch]$DefaultOnly, [switch]$AsyncCheck, [switch]$CurrentFrame)
$ErrorActionPreference = 'Stop'
$isAdmin = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if ($isAdmin) { throw 'Run from the regular desktop. Only the recorder needs elevation.' }

if ($AsyncCheck -or $CurrentFrame) { $DefaultOnly = $true }
$expectedVersion = if ($CurrentFrame) { '1.0.26335.2519' } elseif ($AsyncCheck) { '1.0.26335.2518' } elseif ($DefaultOnly) { '1.0.26335.2517' } else { '1.0.26335.2516' }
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
if ($DefaultOnly -and !$AsyncCheck) {
    $argsLine = $argsLine.Replace('-Seconds 125', '-Seconds 75').Replace(' -RestartBarAdapter', '')
} elseif ($ResizeOnly) {
    $argsLine = $argsLine.Replace('-Seconds 125', '-Seconds 60').Replace(' -RestartBarAdapter', '')
}
$worker = Start-Process (Join-Path $PSHOME 'powershell.exe') -Verb RunAs -WindowStyle Hidden -ArgumentList $argsLine -PassThru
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
    Report "$Name ExitCode=$($Process.ExitCode) expected=$Expected"
    Get-Content -LiteralPath (Join-Path $folder "$Name.stdout.txt") | ForEach-Object { Report $_ }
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

    if ($DefaultOnly) {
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
    } else {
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
    if ($log) { Report "ProbeExitChecksPassed=$pass" }
    $null = $worker.WaitForExit(135000)
    $worker.Dispose()
    if ($folder) { Write-Host "Copy this complete folder to /shared: $folder" }
}
if (!$pass) { exit 1 }
