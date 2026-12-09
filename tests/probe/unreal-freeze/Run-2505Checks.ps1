param([switch]$RestartAdapter, [switch]$BarOnly, [switch]$RecoveryOnly)

$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Start this launcher from a regular desktop session. It will prompt to elevate the recorder.'
}

if ($RecoveryOnly) {
    $RestartAdapter = $true
    $BarOnly = $true
}

$workerScript = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$ready = Join-Path $env:TEMP ('vgpu-2505-' + [Guid]::NewGuid().ToString('N') + '.ready')
$ps = Join-Path $PSHOME 'powershell.exe'
$recorderArgs = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds 45 -PresentRoute -ReadyFile "{1}"' -f $workerScript,$ready
if ($RestartAdapter) { $recorderArgs += ' -RestartBarAdapter' }
$worker = Start-Process -FilePath $ps -ArgumentList $recorderArgs -Verb RunAs -WindowStyle Hidden -PassThru

try {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $clock.Elapsed.TotalSeconds -lt 20) {
        Start-Sleep -Milliseconds 100
    }
    if (!(Test-Path -LiteralPath $ready)) { throw 'The elevated recorder did not arm.' }
    $folder = (Get-Content -LiteralPath $ready -Raw).Trim()
    $log = Join-Path $folder 'driver-checks.txt'
    function Report([string]$line) {
        Add-Content -LiteralPath $log -Value $line -Encoding UTF8
        Write-Host $line
    }
    $checks = @(
        @{name='DXGI BGRA8 window control'; exe='Check-BltReadbackExport-x64.exe'; args='--present-control'},
        @{name='BAR x64 visible'; exe='Check-BltReadbackExport-x64.exe'; args='--present'},
        @{name='BAR x86 visible'; exe='Check-BltReadbackExport-x86.exe'; args='--present'},
        @{name='BAR x64 close'; exe='Check-BltReadbackExport-x64.exe'; args='--present-close'},
        @{name='BAR x86 close'; exe='Check-BltReadbackExport-x86.exe'; args='--present-close'},
        @{name='RGBA8 composed flip'; exe='tearcheck12.exe'; args='3 1 0 3 0 0 8'; colors=$true},
        @{name='RGB10A2 composed flip'; exe='tearcheck12.exe'; args='3 1 0 3 0 0 10'; colors=$true}
    )
    function Invoke-WindowCheck($check) {
        Report ""
        Report "$($check.name). Keep the window visible."
        $exe = Join-Path $PSScriptRoot $check.exe
        $stdout = Join-Path $folder "$($check.name).stdout.txt"
        $stderr = Join-Path $folder "$($check.name).stderr.txt"
        $proc = Start-Process -FilePath $exe -ArgumentList $check.args -WorkingDirectory $folder -NoNewWindow -PassThru `
            -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        try {
            $null = $proc.Handle
            if (!$proc.WaitForExit(10000)) {
                Report "Timed out, PID=$($proc.Id)"
                return $false
            }
            $out = [string](Get-Content -LiteralPath $stdout -Raw)
            Report $out
            $passed = $proc.ExitCode -eq 0
            if ($check.colors) {
                $passed = $passed -and $out -match 'Visible colors: red=[1-9][0-9]* blue=[1-9][0-9]*'
            }
            Report "ExitCode=$($proc.ExitCode) CasePass=$passed"
            return $passed
        } finally {
            $proc.Dispose()
        }
    }

    $visiblePassed = 0
    $controlPassed = $false
    if (!$RecoveryOnly) {
        foreach ($check in $checks) {
            $passed = Invoke-WindowCheck $check
            if ($check.args -eq '--present' -and $passed) { ++$visiblePassed }
            if ($check.args -eq '--present-control') { $controlPassed = $passed }
        }
    }

    if ($RestartAdapter -and ($RecoveryOnly -or ($controlPassed -and $visiblePassed -eq 2))) {
        Report 'Starting the active BAR test. The recorder will restart the adapter after the window shows the expected color.'
        $stopOut = Join-Path $folder 'bar-stop.stdout.txt'
        $stopErr = Join-Path $folder 'bar-stop.stderr.txt'
        $stop = Start-Process -FilePath (Join-Path $PSScriptRoot 'Check-BltReadbackExport-x64.exe') `
            -ArgumentList '--present-restart' -WorkingDirectory $folder -PassThru -NoNewWindow `
            -RedirectStandardOutput $stopOut -RedirectStandardError $stopErr
        try {
            $null = $stop.Handle
            if ($stop.WaitForExit(20000)) { Report "BarStopProcessExit=$($stop.ExitCode)" }
            else { Report "BAR stop probe timed out, PID=$($stop.Id)" }
        } finally {
            $stop.Dispose()
        }

        if ($RecoveryOnly) {
            $restart = Join-Path $folder 'bar-restart.txt'
            $timer = [Diagnostics.Stopwatch]::StartNew()
            $restartText = ''
            while ($timer.Elapsed.TotalSeconds -lt 25) {
                if (Test-Path -LiteralPath $restart) {
                    $restartText = [string](Get-Content -LiteralPath $restart -Raw -ErrorAction SilentlyContinue)
                    if ($restartText -match '(?m)^ExitCode=\d+\s*$') { break }
                }
                Start-Sleep -Milliseconds 200
            }
            if ($restartText -match '(?m)^ExitCode=0\s*$') {
                foreach ($case in ($checks | Where-Object { $_.args -eq '--present' })) {
                    $case.name += ' after restart'
                    $null = Invoke-WindowCheck $case
                }
            } else {
                Report 'The recorder did not confirm a successful restart. Fresh probes were skipped.'
            }
        }
    } elseif ($RestartAdapter) {
        Report 'Skipped the adapter restart because the BGRA8 control and both visible BAR cases must pass first.'
    }

    if (!$BarOnly) {
        $wpf = Join-Path $PSScriptRoot 'Run-SharedTextureApps.ps1'
        & $ps -NoProfile -ExecutionPolicy Bypass -File $wpf -DefaultLateShare |
            ForEach-Object { Report $_ }
        Report "WpfExitCode=$LASTEXITCODE"

        $matrix = Join-Path $PSScriptRoot 'Run-SharedTextureAliases.ps1'
        & $ps -NoProfile -ExecutionPolicy Bypass -File $matrix -Producer11Only -ExpectedVersion '1.0.26335.2505' |
            ForEach-Object { Report $_ }
        Report "Producer11ExitCode=$LASTEXITCODE"

    }

    $null = $worker.WaitForExit(50000)
    Write-Host "Copy this complete folder to /shared: $folder"
} finally {
    Remove-Item -LiteralPath $ready -ErrorAction SilentlyContinue
    $worker.Dispose()
}
