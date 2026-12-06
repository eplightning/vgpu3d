param(
    [Parameter(Mandatory = $true)][ValidateSet('off','on')][string]$Mode
)

$ErrorActionPreference = 'Stop'
$version = '1.0.26335.2475'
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
    $value = if ($key) { $key.GetValue('D3D11ExplicitFence', 0) } else { 0 }
    if (($value -ne 0) -ne ($Mode -eq 'on')) {
        throw "Registry policy does not match mode '$Mode'. Set the policy, then sign out and back in."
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
$root = Join-Path $desktop 'vgpu-desktop-fence-2475'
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
$folder = Join-Path $root ('{0}-{1:yyyyMMdd-HHmmss-fff}' -f $Mode, (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
$csv = Join-Path $folder 'presents.csv'
function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}

Report "DriverVersion=$version Mode=$Mode Registry=$value RefreshRate=$($adapter.CurrentRefreshRate) DwmProcessId=$($dwm.ProcessId) DwmStart=$($dwm.CreationDate)"
Write-Host "Results in $folder"
Write-Host 'When the test window opens, drag another window for the duration of the capture. Use the same motion in both runs.'

Remove-Item Env:VGPU_D3D11_EXPLICIT_FENCE, Env:VGPU_D3D11_SHARED_ORDER,
    Env:VN_VGPU_TEST_D3D12_FENCE_IMPORT, Env:VN_VGPU_TEST_D3D12_FENCE_EXPORT,
    Env:VGPU_TEARCHECK_FLUSHES, Env:VGPU_TEARCHECK_COUNTS_ONLY,
    Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
$env:VGPU_TEARCHECK_NO_CAPTURE = '1'
$env:VGPU_TEARCHECK_BUFFER_SIZE = '960x540'
$recorder = $null
$app = $null
try {
    $sessionName = "VgpuDesktopFence-$PID-$([Guid]::NewGuid().ToString('N'))"
    $arguments = '--process_name dwm.exe --process_name tearcheck.exe --delay 2 --timed 8 --terminate_after_timed --v1_metrics --no_console_stats --session_name "{0}" --output_file "{1}"' -f $sessionName,$csv
    $recorder = Start-Process -FilePath (Join-Path $PSScriptRoot 'PresentMon.exe') -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
    $null = $recorder.Handle
    $app = Start-Process -FilePath (Join-Path $PSScriptRoot 'x64\tearcheck.exe') -ArgumentList '12 1 1 3 0 0' -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $folder 'app.out.txt') -RedirectStandardError (Join-Path $folder 'app.err.txt')
    $null = $app.Handle
    if (!$recorder.WaitForExit(20000) -or $recorder.ExitCode -ne 0 -or !(Test-Path -LiteralPath $csv)) {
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
            $stats = Summarize $chain.Group $metric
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
Write-Host "Copy the entire $root folder to /shared."
if (!$comparable) { exit 1 }
