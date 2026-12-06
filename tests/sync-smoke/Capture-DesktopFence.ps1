param(
    [Parameter(Mandatory = $true)][ValidateSet('off','on')][string]$Mode,
    [string]$DriverVersion = '1.0.26335.2475',
    [switch]$ResolveHistory,
    [switch]$CleanDefaults,
    [string]$ResultDirectory,
    [ValidateRange(8,120)][int]$Seconds = 8,
    [ValidateRange(0,60)][int]$SoakMinutes = 0
)

$ErrorActionPreference = 'Stop'
$version = $DriverVersion
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $version -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
$key = $null
try {
    $key = $registry.OpenSubKey('SOFTWARE\vgpu')
    $fallback = if ($CleanDefaults) { 'absent' } else { 0 }
    $value = if ($key) { $key.GetValue('D3D11ExplicitFence', $fallback) } else { $fallback }
    $history = if ($key) { $key.GetValue('D3D11ResolveHistory', $fallback) } else { $fallback }
    if ($CleanDefaults) {
        $shared = if ($key) { $key.GetValue('D3D11SharedOrder', 'absent') } else { 'absent' }
        if ($Mode -ne 'on' -or $value -ne 'absent' -or $history -ne 'absent' -or $shared -ne 'absent') {
            throw 'The clean-default desktop capture requires all three D3D11 registry overrides absent.'
        }
    } else {
        if ($ResolveHistory -and (($history -ne 0) -ne ($Mode -eq 'on'))) {
            throw "D3D11ResolveHistory does not match the requested policy. Set it and sign out and back in."
        }
        if (($value -ne 0) -ne ($Mode -eq 'on')) {
            throw "Registry policy does not match mode '$Mode'. Set the policy, then sign out and back in."
        }
    }
} finally {
    if ($key) { $key.Dispose() }
    $registry.Dispose()
}
$session = (Get-Process -Id $PID).SessionId
$dwm = Get-CimInstance Win32_Process -Filter "Name='dwm.exe' AND SessionId=$session" |
    Select-Object -First 1
if (!$dwm) { throw 'Could not find DWM for this desktop session.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$root = Join-Path $desktop ('vgpu-desktop-fence-' + ($version.Split('.')[-1]))
$null = New-Item -ItemType Directory -Path $root -Force
$other = if ($Mode -eq 'on') { 'off' } else { 'on' }
$previous = Get-ChildItem -LiteralPath $root -Directory -Filter "$other-*" |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($previous) {
    $previousSummary = Join-Path $previous.FullName 'summary.txt'
    if ((Test-Path -LiteralPath $previousSummary) -and
        (Select-String -LiteralPath $previousSummary -Quiet -Pattern "DwmProcessId=$($dwm.ProcessId) ")) {
        throw 'DWM is still running from the other policy. Sign out and back in before capturing.'
    }
}
$prefix = if ($SoakMinutes) { "soak-$Mode" } else { $Mode }
$folder = if ($ResultDirectory) { $ResultDirectory } else {
    Join-Path $root ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $prefix, (Get-Date))
}
$null = New-Item -ItemType Directory -Path $folder -Force
$summary = Join-Path $folder 'summary.txt'
$csv = Join-Path $folder 'presents.csv'
function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}

Report "DriverVersion=$version Mode=$Mode Registry=$value ResolveHistory=$history RefreshRate=$($adapter.CurrentRefreshRate) DwmProcessId=$($dwm.ProcessId) DwmStart=$($dwm.CreationDate)"
Write-Host "Results in $folder"
if ($SoakMinutes) {
    $sessionName = "VgpuDesktopSoak-$PID-$([Guid]::NewGuid().ToString('N'))"
    $duration = 60 * $SoakMinutes
    $arguments = '--process_name dwm.exe --timed {0} --terminate_after_timed --v1_metrics --no_console_stats --session_name "{1}" --output_file "{2}"' -f $duration,$sessionName,$csv
    $recorder = $null
    $changed = $false
    $current = $dwm
    try {
        Report "SoakMinutes=$SoakMinutes. Approve the capture prompt and use the desktop normally."
        $recorder = Start-Process -FilePath (Join-Path $PSScriptRoot 'PresentMon.exe') -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
        $null = $recorder.Handle
        $clock = [Diagnostics.Stopwatch]::StartNew()
        while (!$recorder.WaitForExit(10000)) {
            if ($clock.Elapsed.TotalSeconds -gt ($duration + 30)) {
                throw 'PresentMon did not finish within its allotted time.'
            }
            $active = Get-CimInstance Win32_Process -Filter "Name='dwm.exe' AND SessionId=$session" |
                Select-Object -First 1
            if ($active.ProcessId -ne $current.ProcessId -or $active.CreationDate -ne $current.CreationDate) {
                Report "DwmChanged elapsed=$($clock.Elapsed.TotalSeconds) pid=$($active.ProcessId) started=$($active.CreationDate)"
                $changed = $true
                $current = $active
            }
        }
        $active = Get-CimInstance Win32_Process -Filter "Name='dwm.exe' AND SessionId=$session" |
            Select-Object -First 1
        if ($active.ProcessId -ne $dwm.ProcessId -or $active.CreationDate -ne $dwm.CreationDate) {
            $changed = $true
        }
        $elapsed = $clock.Elapsed.TotalSeconds
        Report "RecorderExit=$($recorder.ExitCode) ElapsedSeconds=$elapsed DwmChanged=$changed EndDwmProcessId=$($active.ProcessId)"
        if ($recorder.ExitCode -ne 0 -or $elapsed -lt ($duration - 5) -or !(Test-Path -LiteralPath $csv)) {
            throw 'PresentMon ended before completing the soak.'
        }
        if ($changed) { throw 'DWM changed during the soak.' }
        Report 'SoakCaptureComplete=True'
    } catch {
        Report "FAIL $($_.Exception.Message)"
        exit 1
    } finally {
        if ($recorder) {
            if (!$recorder.HasExited) {
                try { $recorder.Kill() } catch { Report "Could not stop PresentMon PID $($recorder.Id)" }
            }
            $recorder.Dispose()
        }
        Write-Host "Copy the entire $folder folder to /shared."
    }
    exit 0
}
Write-Host 'When the test window opens, drag another window for the duration of the capture. Use the same motion in both runs.'

Remove-Item Env:VGPU_D3D11_EXPLICIT_FENCE, Env:VGPU_D3D11_SHARED_ORDER, Env:VGPU_D3D11_RESOLVE_HISTORY, Env:VGPU_D3D11_RESOLVE_ORDER,
    Env:VN_VGPU_TEST_D3D12_FENCE_IMPORT, Env:VN_VGPU_TEST_D3D12_FENCE_EXPORT,
    Env:VGPU_TEARCHECK_FLUSHES, Env:VGPU_TEARCHECK_COUNTS_ONLY,
    Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
$env:VGPU_TEARCHECK_NO_CAPTURE = '1'
$env:VGPU_TEARCHECK_BUFFER_SIZE = '960x540'
$recorder = $null
$app = $null
try {
    $sessionName = "VgpuDesktopFence-$PID-$([Guid]::NewGuid().ToString('N'))"
    $arguments = '--process_name dwm.exe --process_name tearcheck.exe --delay 2 --timed {2} --terminate_after_timed --v1_metrics --no_console_stats --session_name "{0}" --output_file "{1}"' -f $sessionName,$csv,$Seconds
    $recorder = Start-Process -FilePath (Join-Path $PSScriptRoot 'PresentMon.exe') -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
    $null = $recorder.Handle
    $app = Start-Process -FilePath (Join-Path $PSScriptRoot 'x64\tearcheck.exe') -ArgumentList ('{0} 1 1 3 0 0' -f ($Seconds + 4)) -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $folder 'app.out.txt') -RedirectStandardError (Join-Path $folder 'app.err.txt')
    $null = $app.Handle
    if (!$recorder.WaitForExit(1000 * ($Seconds + 12)) -or $recorder.ExitCode -ne 0 -or !(Test-Path -LiteralPath $csv)) {
        throw 'PresentMon did not complete or did not produce a CSV.'
    }
    if (!$app.WaitForExit(8000) -or $app.ExitCode -ne 0) { throw 'The D3D11 app did not finish.' }
    $appRelay = Select-String -LiteralPath (Join-Path $folder 'app.err.txt') -SimpleMatch -Quiet -Pattern 'Triton explicit fence: inner completion published'
    if ($appRelay -ne ($Mode -eq 'on')) { throw 'The app did not use the expected relay policy.' }

    $rows = Import-Csv -LiteralPath $csv
    function Summarize([object[]]$Frames, [string]$Metric) {
        $values = @(
            foreach ($frame in $Frames) {
                $sample = 0.0
                if ([double]::TryParse($frame.$Metric, [Globalization.NumberStyles]::Float,
                        [Globalization.CultureInfo]::InvariantCulture, [ref]$sample) -and
                    ($Metric -ne 'MsUntilDisplayed' -or $frame.Dropped -ne '1') -and ![double]::IsNaN($sample) -and $sample -ge 0) {
                    $sample
                }
            }
        ) | Sort-Object
        $values = @($values)
        if (!$values.Count) { return "$Metric unavailable" }
        $p50 = $values[[int][Math]::Ceiling(.50 * $values.Count) - 1]
        $p95 = $values[[int][Math]::Ceiling(.95 * $values.Count) - 1]
        $p99 = $values[[int][Math]::Ceiling(.99 * $values.Count) - 1]
        return "$Metric samples=$($values.Count) p50=$p50 p95=$p95 p99=$p99 ms"
    }
    $comparable = $true
    foreach ($targetProcessId in $dwm.ProcessId,$app.Id) {
        $label = if ($targetProcessId -eq $dwm.ProcessId) { 'dwm.exe' } else { 'tearcheck.exe' }
        $chain = $rows | Where-Object { $_.ProcessID -eq $targetProcessId } |
            Group-Object SwapChainAddress | Sort-Object Count -Descending | Select-Object -First 1
        if (!$chain) {
            Report "$label produced no captured frames"
            $comparable = $false
            continue
        }
        $drops = @($chain.Group | Where-Object { $_.Dropped -eq '1' }).Count
        Report "$label swapchain=$($chain.Name) presents=$($chain.Count) dropped=$drops"
        foreach ($metric in 'MsBetweenPresents','MsUntilDisplayed','MsInPresentAPI','MsRenderPresentLatency') {
            $column = if ($metric -eq 'MsRenderPresentLatency' -and
                $chain.Group[0].PSObject.Properties['msUntilRenderComplete']) { 'msUntilRenderComplete' } else { $metric }
            $stats = Summarize $chain.Group $column
            if ($metric -in 'MsBetweenPresents','MsUntilDisplayed' -and $stats -match ' unavailable$') {
                $comparable = $false
            }
            Report $stats
        }
    }
    Report "Comparable=$comparable"
} catch {
    Report "FAIL $($_.Exception.Message)"
    exit 1
} finally {
    foreach ($process in $app,$recorder) {
        if ($process) {
            if ($process.Id -ne $PID -and !$process.HasExited) {
                try { $process.Kill() } catch { Report "Could not stop process $($process.Id)" }
            }
            $process.Dispose()
        }
    }
}
if (!$ResultDirectory) { Write-Host "Copy the entire $root folder to /shared." }
if (!$comparable) { exit 1 }
