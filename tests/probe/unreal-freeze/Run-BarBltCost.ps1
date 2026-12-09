$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run the launcher from your regular desktop. It will prompt to elevate the recorder.'
}

$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -in '1.0.26335.2507','1.0.26335.2508','1.0.26335.2509','1.0.26335.2511','1.0.26335.2512','1.0.26335.2513' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on a .2507 through .2513 build.' }

$reuseCheck = $adapter.DriverVersion -eq '1.0.26335.2513'
$apis = if ($reuseCheck) { '9on12' } else { '11','9on12' }
$modes = if ($reuseCheck) { 'staging','bar','reuse' } else { 'staging','bar' }

$ready = Join-Path $env:TEMP ('vgpu-bar-cost-' + [Guid]::NewGuid().ToString('N') + '.ready')
$recorder = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$argsLine = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds 110 -PresentRoute -ReadyFile "{1}" -ImageName Check-BarBltCost-x64' -f $recorder,$ready
$worker = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -Verb RunAs -WindowStyle Hidden -ArgumentList $argsLine -PassThru

try {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $watch.Elapsed.TotalSeconds -lt 20) {
        Start-Sleep -Milliseconds 100
    }
    if (!(Test-Path -LiteralPath $ready)) { throw 'The elevated recorder did not arm.' }
    $folder = (Get-Content -LiteralPath $ready -Raw).Trim()
    $log = Join-Path $folder 'bar-blt-cost.txt'
    function Report([string]$line) {
        Add-Content -LiteralPath $log -Value $line -Encoding UTF8
        Write-Host $line
    }

    function Launch([string]$exe, [string]$arguments, [string]$name) {
        $options = @{
            FilePath = Join-Path $PSScriptRoot $exe
            ArgumentList = $arguments
            WorkingDirectory = $folder
            NoNewWindow = $true
            PassThru = $true
            RedirectStandardOutput = Join-Path $folder "$name.stdout.txt"
            RedirectStandardError = Join-Path $folder "$name.stderr.txt"
        }
        Start-Process @options
    }

    Remove-Item Env:VGPU_BLT_BAR,Env:VGPU_BLT_BAR_REUSE -ErrorAction SilentlyContinue
    $out = Join-Path $folder 'bar-abandon.stdout.txt'
    $proc = Launch 'Check-BltReadbackExport-x64.exe' '--present-abandon' 'bar-abandon'
    try {
        $watch.Restart()
        while (!$proc.HasExited -and $watch.Elapsed.TotalSeconds -lt 8) {
            $status = [string](Get-Content -LiteralPath $out -Raw -ErrorAction SilentlyContinue)
            if ($status -match 'Abandon test submitted four presents') {
                $proc.Kill()
                $cleanExit = $proc.WaitForExit(4000)
                Report "Terminated abandon fixture PID=$($proc.Id) Exited=$cleanExit"
                break
            }
            Start-Sleep -Milliseconds 50
        }
        if (!$proc.HasExited) {
            $proc.Kill()
            $null = $proc.WaitForExit(4000)
            Report 'Abandon fixture did not reach its four-present marker in time.'
        }
        Report ([string](Get-Content -LiteralPath $out -Raw))
    } finally {
        $proc.Dispose()
    }

    foreach ($arch in 'x64','x86') {
        foreach ($api in $apis) {
            foreach ($size in '1080p','4k') {
                foreach ($mode in $modes) {
                    $name = "$arch-$api-$size-$mode"
                    $env:VGPU_BLT_BAR = if ($mode -eq 'staging') { '0' } else { '1' }
                    $env:VGPU_BLT_BAR_REUSE = if ($mode -eq 'reuse') { '1' } else { '0' }
                    $out = Join-Path $folder "$name.stdout.txt"
                    Report "Running $name. Keep the windows visible."
                    $proc = Launch "Check-BarBltCost-$arch.exe" "$api $size" $name
                    try {
                        $null = $proc.Handle
                        if (!$proc.WaitForExit(12000)) {
                            Report "$name timed out, PID=$($proc.Id)"
                            $proc.Kill()
                            $null = $proc.WaitForExit(4000)
                            throw "Timing batch stopped after $name timed out."
                        }
                        Report "$name PID=$($proc.Id) ExitCode=$($proc.ExitCode)"
                        Get-Content -LiteralPath $out | ForEach-Object { Report $_ }
                        if ($api -eq '9on12' -and $mode -ne 'staging') {
                            Select-String -LiteralPath (Join-Path $folder "$name.stderr.txt") -Pattern 'BAR readback (memory type|has no)' |
                                ForEach-Object { Report $_.Line }
                        }
                    } finally {
                        $proc.Dispose()
                    }
                }
            }
        }
    }
} finally {
    Remove-Item -LiteralPath $ready -ErrorAction SilentlyContinue
    $null = $worker.WaitForExit(120000)
    $worker.Dispose()
    if ($folder) { Write-Host "Copy this complete folder to /shared: $folder" }
}
