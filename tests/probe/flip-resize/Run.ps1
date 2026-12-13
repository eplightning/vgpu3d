$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run from your regular desktop. Only the recorder needs elevation.'
}
$ready = Join-Path $env:TEMP ('vgpu-resize-' + [guid]::NewGuid().ToString('N') + '.ready')
$rec = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$line = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds 40 -PresentRoute -FlipCheck -ReadyFile "{1}"' -f $rec,$ready
function Run-Probe([string]$Name,[string]$Exe,[string]$Options,[int]$Timeout) {
    $log = Join-Path $folder "$Name.txt"
    $arguments = @{
        FilePath = Join-Path $PSScriptRoot $Exe
        WorkingDirectory = $PSScriptRoot
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = $log
        RedirectStandardError = Join-Path $folder "$Name.stderr.txt"
    }
    if ($Options) { $arguments.ArgumentList = $Options }
    $p = Start-Process @arguments
    try {
        $null = $p.Handle
        if (!$p.WaitForExit($Timeout * 1000)) {
            $p.Kill()
            $p.WaitForExit()
            $status = 'timeout'
        } else { $status = $p.ExitCode }
        $result = "$Name PID=$($p.Id) exit=$status"
        Write-Host $result
        Add-Content -LiteralPath (Join-Path $folder 'checks.txt') -Value $result
        Get-Content -LiteralPath $log -Tail 2 | Out-Host
        if ($status -ne 0) { $script:ok = $false }
    } finally { $p.Dispose() }
}
$ok = $true
Write-Host 'After the recorder starts, drag the first window by its bottom-right corner for 5-10 seconds, then release.'
Write-Host 'Keep both windows fully visible. The second window runs automatically.'
$worker = Start-Process "$PSHOME\powershell.exe" -ArgumentList $line -Verb RunAs -WindowStyle Hidden -PassThru
try {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $clock.Elapsed.TotalSeconds -lt 25) {
        Start-Sleep -Milliseconds 150
    }
    if (!(Test-Path -LiteralPath $ready)) { throw 'Recorder failed to start. Check the driver version.' }
    $folder = (Get-Content -LiteralPath $ready -Raw).Trim()
    Write-Host "Results in $folder"
    Run-Probe 'resize' 'Check-FlipResize.exe' '' 25
    Run-Probe 'fp16-flip' 'Check-FlipResize.exe' '--fp16' 12
    if (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'Check-VenusModifiers.exe')) {
        $env:VN_PERF = 'sync_win32_mem_import,no_async_mem_alloc,no_async_image_create'
        Remove-Item Env:VN_DEBUG,Env:VN_VGPU_NO_LINEAR -ErrorAction SilentlyContinue
        Run-Probe 'fp16-caps' 'Check-VenusModifiers.exe' '--fp16' 15
        if (Select-String -LiteralPath (Join-Path $folder 'fp16-caps.txt') -Pattern 'USABLE FP16 .*0x0300000000606014' -Quiet) {
            Run-Probe 'fp16-share' 'Check-Share.exe' '--fp16' 35
        } else {
            'Skipped FP16 sharing because layout 14 did not pass the query.' | Tee-Object -FilePath (Join-Path $folder 'fp16-share.txt')
        }
    }
    Write-Host 'Waiting for the recorder to finish.'
    if (!$worker.WaitForExit(120000) -or $worker.ExitCode -ne 0 -or !(Test-Path (Join-Path $folder 'blt-import.xml'))) {
        throw "Recorder incomplete. Copy $folder including recorder.txt."
    }
    Write-Host "Copy this entire folder to the share even if a test failed: $folder"
} finally {
    Remove-Item -LiteralPath $ready -ErrorAction SilentlyContinue
    $worker.Dispose()
}
if (!$ok) { exit 1 }
