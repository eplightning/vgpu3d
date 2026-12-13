param([switch]$Apps, [switch]$Gate, [switch]$Regression, [ValidateRange(20,600)][int]$Seconds = 60)
$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Start from a normal desktop terminal. Only the recorder elevates.'
}
$driver = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -in '1.0.26335.2528','1.0.26335.2531','1.0.26335.2532','1.0.26335.2533','1.0.26335.2540' -and $_.ConfigManagerErrorCode -eq 0
}
if (!$driver -or ($Gate -and $driver.DriverVersion -eq '1.0.26335.2528')) { throw 'Expected healthy VirtIO GPU driver .2528 or .2531 through .2533 or .2540 (gate requires .2531 or later).' }
if ($Regression) {
    if ($Gate -or $Apps) { throw 'Run -Regression alone.' }
    if ($driver.DriverVersion -ne '1.0.26335.2533') { throw 'Regression checks require .2533.' }
    $Seconds = 125
    Write-Host 'Have GravityMark Vulkan windowed (1600x900) ready to launch after the automated checks.'
} elseif ($Gate) { $Apps = $false; $Seconds = [Math]::Max(120, $Seconds) } elseif (!$Apps) { $Seconds = 58 }
$ready = Join-Path $env:TEMP ('vgpu-flip-' + [guid]::NewGuid().ToString('N') + '.ready')
$rec = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds {1} -PresentRoute -FlipCheck -ReadyFile "{2}"' -f $rec,$Seconds,$ready
$tests = @(
    @('flip11','tearcheck-x64.exe','4 80 0 3 0 0'),
    @('flip11-x86','tearcheck-x86.exe','4 80 1 3 0 0'),
    @('vk-immediate','tearcheckvk.exe','4 10 0'),
    @('vk-fifo','tearcheckvk.exe','4 10 2'),
    @('vk-fifo-sync','tearcheckvk.exe','4 10 2'),
    @('zink','Check-Zink.exe',''),
    @('flip12','tearcheck12.exe','4 80 0 3 0 0 8'),
    @('flip12-rgb10','tearcheck12.exe','4 80 0 3 0 0 10'),
    @('legacy11','Check-BarBltQual-x64.exe','11 1080p'),
    @('legacy9','Check-BarBltQual-x86.exe','9on12 1080p')
)
if ($Gate) { $tests = $tests[0..2] }
if ($Regression) {
    $tests = @(
        @('flip11','tearcheck-x64.exe','4 80 0 3 0 0'),
        @('vk-immediate','tearcheckvk.exe','4 10 0'),
        @('flip11-x86','tearcheck-x86.exe','4 80 1 3 0 0'),
        @('vk-immediate-x86','tearcheckvk-x86.exe','4 10 0'),
        @('vk-immediate-2','tearcheckvk.exe','4 10 0'),
        @('flip11-2','tearcheck-x64.exe','4 80 0 3 0 0'),
        @('vk-fifo','tearcheckvk.exe','4 10 2'),
        @('vk-fifo-x86','tearcheckvk-x86.exe','4 10 2'),
        @('legacy11','Check-BarBltQual-x64.exe','11 1080p'),
        @('legacy11-x86','Check-BarBltQual-x86.exe','11 1080p'),
        @('flip11-3','tearcheck-x64.exe','4 80 0 3 0 0'),
        @('vk-immediate-3','tearcheckvk.exe','4 10 0')
    )
    foreach ($test in $tests) {
        if (!(Test-Path -LiteralPath (Join-Path $PSScriptRoot $test[1]))) { throw "Missing $($test[1])" }
    }
}
function Log-Line([string]$Text) {
    Write-Host $Text
    Add-Content -LiteralPath (Join-Path $folder 'flip-check.txt') -Value $Text -Encoding UTF8
}
$worker = Start-Process "$PSHOME\powershell.exe" -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
$ok = $true
try {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $timer.Elapsed.TotalSeconds -lt 20) {
        Start-Sleep -Milliseconds 100
    }
    if (!(Test-Path -LiteralPath $ready)) { throw 'The elevated recorder did not start.' }
    $folder = (Get-Content -LiteralPath $ready -Raw).Trim()
    Log-Line "Results in $folder"
    if ($Apps) {
        Log-Line "Capture is live for $Seconds seconds. Run the application normally now."
    } else {
        Log-Line 'Keep the test windows visible. The colors alternate rapidly.'
        Remove-Item Env:VGPU_BLT_FORCE_STAGING,Env:VGPU_TEARCHECK_COUNTS_ONLY,Env:VGPU_TEARCHECK_BLT_PRESSURE -ErrorAction SilentlyContinue
        foreach ($case in $tests) {
            $name,$file,$params = $case
            $output = Join-Path $folder "$name.stdout.txt"
            $options = @{
                FilePath = Join-Path $PSScriptRoot $file
                WorkingDirectory = $folder
                NoNewWindow = $true
                PassThru = $true
                RedirectStandardOutput = $output
                RedirectStandardError = Join-Path $folder "$name.stderr.txt"
            }
            if ($params) { $options.ArgumentList = $params }
            if ($name -eq 'vk-fifo-sync') {
                $env:VGPU_FLIP_SYNC = '1'
            } else {
                Remove-Item Env:VGPU_FLIP_SYNC -ErrorAction SilentlyContinue
            }
            $proc = Start-Process @options
            try {
                $null = $proc.Handle
                Log-Line "$name PID=$($proc.Id)"
                if (!$proc.WaitForExit(12000)) {
                    $proc.Kill()
                    $ok = $false
                    Log-Line "$name timed out"
                    continue
                }
                $text = [string](Get-Content -LiteralPath $output -Raw)
                if ($name -like 'legacy*') {
                    $visible = $text -match 'VisibleRed=1 VisibleBlue=1'
                } elseif ($name -like 'flip12*' -or $name -eq 'zink') {
                    $visible = $text -match 'Visible colors: red=[1-9]\d* blue=[1-9]\d*'
                } else {
                    $visible = $text -match 'captures (\d+): red (\d+), blue (\d+), mixed (\d+), mostly-other (\d+)'
                    if ($visible) {
                        $visible = ([int]$Matches[2] -gt 0 -and [int]$Matches[3] -gt 0 -and
                                    [int]$Matches[4] -eq 0 -and [int]$Matches[5] -lt [int]$Matches[1] / 2)
                    }
                }
                Log-Line "$name exit=$($proc.ExitCode) colors=$visible"
                if ($proc.ExitCode -ne 0 -or !$visible) { $ok = $false }
            } finally { $proc.Dispose() }
        }
        Log-Line "PixelChecksPassed=$ok"
        if ($Regression) {
            $left = [int]($Seconds - $timer.Elapsed.TotalSeconds)
            Log-Line "Launch GravityMark Vulkan windowed 1600x900 NOW. Let it render for 35 seconds, then close it normally. About $left seconds left in capture."
        } elseif ($Gate) {
            $left = [int]($Seconds - $timer.Elapsed.TotalSeconds)
            Log-Line "Capture live for about $left more seconds. Run Muck normally. Confirm the menu renders, then close it. If time permits, run GravityMark Vulkan windowed and close it."
        }
    }
    if (!$worker.WaitForExit(($Seconds + 120) * 1000) -or $worker.ExitCode -ne 0 -or
        !(Test-Path (Join-Path $folder 'blt-import.xml')) -or !(Test-Path (Join-Path $folder 'presents.csv'))) {
        throw "Capture incomplete. Copy $folder including the recorder logs."
    }
    Log-Line "Results saved in $folder."
} finally {
    Remove-Item -LiteralPath $ready -ErrorAction SilentlyContinue
    $worker.Dispose()
}
if (!$ok) { exit 1 }
