param(
    [ValidateRange(12,90)][int]$Seconds = 20,
    [ValidateRange(1,2)][int]$Pairs = 2,
    [switch]$GamesOnly,
    [switch]$D3D12Only,
    [ValidateSet('off','on')][string[]]$ProbeModes,
    [string]$ExpectedVersion = '1.0.26335.2497',
    [switch]$CaptureWorker,
    [string]$Results,
    [int]$OwnerPid,
    [string]$SessionName,
    [string]$ProcessFilter
)

$ErrorActionPreference = 'Stop'
$presentMon = Join-Path $PSScriptRoot 'PresentMon.exe'
if ($CaptureWorker) {
    $arguments = '--qpc_time --v2_metrics --no_console_stats --timed 1800 --terminate_after_timed --session_name "{0}" --output_file "{1}"' -f
        $SessionName,(Join-Path $Results 'presents.csv')
    if ($ProcessFilter) {
        foreach ($image in $ProcessFilter.Split('|')) {
            $arguments += ' --process_name "{0}"' -f $image
        }
    }
    $trace = Start-Process -FilePath $presentMon -ArgumentList $arguments -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $Results 'presentmon.stdout.txt') `
        -RedirectStandardError (Join-Path $Results 'presentmon.stderr.txt')
    try {
        Start-Sleep -Milliseconds 600
        if ($trace.HasExited) { throw "PresentMon failed to start. Exit $($trace.ExitCode)." }
        New-Item -ItemType File -Path (Join-Path $Results 'recorder-ready') | Out-Null
        while (!$trace.WaitForExit(200) -and (Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue) -and
               !(Test-Path -LiteralPath (Join-Path $Results 'recorder-stop'))) {}
    } catch {
        $_ | Out-File -LiteralPath (Join-Path $Results 'recorder-error.txt')
    } finally {
        if (!$trace.HasExited) {
            $stop = Start-Process -FilePath $presentMon -ArgumentList "--terminate_existing_session --session_name `"$SessionName`"" -PassThru -NoNewWindow
            try { $null = $stop.WaitForExit(8000) } finally { $stop.Dispose() }
            $null = $trace.WaitForExit(10000)
        }
        if (!$trace.HasExited) {
            'PresentMon did not stop cleanly.' | Out-File -LiteralPath (Join-Path $Results 'recorder-error.txt')
        } else {
            Set-Content -LiteralPath (Join-Path $Results 'recorder-exit.txt') -Value $trace.ExitCode
        }
        $trace.Dispose()
    }
    exit
}

$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $ExpectedVersion -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $ExpectedVersion." }
$desktop = [Environment]::GetFolderPath('Desktop')
$Results = Join-Path $desktop ('vgpu-shared-texture-cost-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $Results
$summary = Join-Path $Results 'summary.txt'
$samples = Join-Path $Results 'samples.csv'
$windows = [Collections.Generic.List[object]]::new()
$SessionName = "VgpuShareCost-$PID-$([Guid]::NewGuid().ToString('N'))"

function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Get-Game([string]$name) {
    while ($true) {
        $path = (Read-Host "Enter the $name .exe, .bat, or .cmd path. Leave blank to skip").Trim().Trim('"')
        if (!$path) { return }
        $image = Get-Item -LiteralPath $path -ErrorAction SilentlyContinue
        if ($image -is [IO.FileInfo] -and $image.Extension -in '.exe','.bat','.cmd') { break }
        Write-Host 'That path does not name a launcher file. Try again or leave it blank to skip.'
    }

    $batch = $image.Extension -in '.bat','.cmd'
    $arguments = Read-Host "Enter the $name launch arguments, or leave blank"
    $prompt = if ($batch) { 'Enter the rendering EXE name, or leave blank to detect it when the window is active' }
              else { "Enter the rendering EXE name, or leave blank for $($image.Name)" }
    $process = (Read-Host $prompt).Trim().Trim('"')
    if (!$process -and !$batch) { $process = $image.Name }
    if ($process -and !$process.EndsWith('.exe', [StringComparison]::OrdinalIgnoreCase)) { $process += '.exe' }
    return [pscustomobject]@{ Name=$name; Image=$image; Arguments=$arguments; Renderer=$process; Batch=$batch }
}

function Set-Mode([string]$mode) {
    Remove-Item Env:VGPU_D3D12_SHARE_TEXTURE_PROBE -ErrorAction SilentlyContinue
    if ($mode -eq 'on') { $env:VGPU_D3D12_SHARE_TEXTURE_PROBE = '1' }
}

Add-Type -Namespace Vgpu -Name CostWindow -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern IntPtr GetForegroundWindow();
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint processId);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern bool SetWindowPos(IntPtr hwnd, IntPtr after, int x, int y, int w, int h, uint flags);

[System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential,
    CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
private struct ModuleEntry {
    public uint Size, Id, ProcessId, GlobalUsage, ProcessUsage;
    public IntPtr Base;
    public uint BaseSize;
    public IntPtr Handle;
    [System.Runtime.InteropServices.MarshalAs(System.Runtime.InteropServices.UnmanagedType.ByValTStr, SizeConst = 256)]
    public string Name;
    [System.Runtime.InteropServices.MarshalAs(System.Runtime.InteropServices.UnmanagedType.ByValTStr, SizeConst = 260)]
    public string Path;
}
[System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError = true)]
private static extern IntPtr CreateToolhelp32Snapshot(uint flags, uint pid);
[System.Runtime.InteropServices.DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
private static extern bool Module32FirstW(IntPtr snapshot, ref ModuleEntry entry);
[System.Runtime.InteropServices.DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
private static extern bool Module32NextW(IntPtr snapshot, ref ModuleEntry entry);
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
private static extern bool CloseHandle(IntPtr handle);

public static string[] GetGraphicsModules(uint pid) {
    IntPtr snapshot = new IntPtr(-1);
    for (int attempt = 0; attempt < 8; ++attempt) {
        snapshot = CreateToolhelp32Snapshot(0x18, pid);
        if (snapshot != new IntPtr(-1)) break;
        int error = System.Runtime.InteropServices.Marshal.GetLastWin32Error();
        if (error != 24 || attempt == 7) throw new System.ComponentModel.Win32Exception(error);
        System.Threading.Thread.Sleep(10);
    }
    try {
        ModuleEntry entry = new ModuleEntry {
            Size = (uint)System.Runtime.InteropServices.Marshal.SizeOf(typeof(ModuleEntry))
        };
        if (!Module32FirstW(snapshot, ref entry))
            throw new System.ComponentModel.Win32Exception(System.Runtime.InteropServices.Marshal.GetLastWin32Error());
        var paths = new System.Collections.Generic.List<string>();
        do {
            string name = entry.Name.ToLowerInvariant();
            if (name == "d3d9.dll" || name == "d3d9on12.dll" || name == "d3d12.dll" ||
                name == "vgpu_d3d11.dll" || name == "vgpu_d3d11_32.dll")
                paths.Add(entry.Path);
        } while (Module32NextW(snapshot, ref entry));
        return paths.ToArray();
    } finally {
        CloseHandle(snapshot);
    }
}
'@

$dwmSession = (Get-Process -Id $PID).SessionId
$dwm = Get-Process dwm | Where-Object SessionId -eq $dwmSession | Select-Object -First 1
if (!$dwm) { throw 'Could not identify DWM in this desktop session.' }
Report "DriverVersion=$($adapter.DriverVersion) RefreshRate=$($adapter.CurrentRefreshRate) Width=$($adapter.CurrentHorizontalResolution) Height=$($adapter.CurrentVerticalResolution) DwmPid=$($dwm.Id) QpcFrequency=$([Diagnostics.Stopwatch]::Frequency)"
Write-Host "Results in $Results"

function Add-Sample([string]$name, [string]$mode, [int]$run, [int]$processId, [string]$image,
                    [long]$begin, [long]$end, [string]$validation) {
    $windows.Add([pscustomobject]@{
        Workload=$name; Mode=$mode; Run=$run; ProcessID=$processId; Image=$image;
        StartQpc=$begin; EndQpc=$end; Validation=$validation
    })
    $windows | Export-Csv -LiteralPath $samples -NoTypeInformation -Encoding UTF8
}

function Save-CrashEvent([string]$label, [string]$image, [datetime]$started) {
    if (!$image) { return }
    $events = @(Get-WinEvent -FilterHashtable @{
        LogName='Application'; Id=1000,1001; StartTime=$started
    } -ErrorAction SilentlyContinue | Where-Object Message -Match ([regex]::Escape($image)))
    if (!$events.Count) { return }
    Report "$label recorded $($events.Count) matching Application Error or WER events."
    $events | Select-Object TimeCreated,Id,ProviderName,Message |
        Format-List | Out-File -LiteralPath (Join-Path $Results "$label.crash.txt") -Encoding UTF8
}

function Capture-Game($game, [string]$mode, [int]$run) {
    $renderName = [IO.Path]::GetFileNameWithoutExtension($game.Renderer)
    while ($renderName -and (Get-Process -Name $renderName -ErrorAction SilentlyContinue |
                                  Where-Object SessionId -eq $dwmSession)) {
        $answer = Read-Host "Close $($game.Renderer) and press Enter, or type skip"
        if ($answer -eq 'skip') {
            Report "Skipped $($game.Name) $mode run $run"
            return
        }
    }
    Set-Mode $mode
    $label = "$($game.Name)-$run-$mode"
    $stdout = Join-Path $Results "$label.stdout.txt"
    $stderr = Join-Path $Results "$label.stderr.txt"
    $options = @{
        FilePath=$game.Image.FullName; WorkingDirectory=$game.Image.DirectoryName; PassThru=$true;
        RedirectStandardOutput=$stdout; RedirectStandardError=$stderr
    }
    if ($game.Batch) {
        $options.FilePath = $env:ComSpec
        $options.NoNewWindow = $true
        $options.ArgumentList = '/d /s /c ""{0}" {1}"' -f $game.Image.FullName,$game.Arguments
    } elseif ($game.Arguments) {
        $options.ArgumentList = $game.Arguments
    }
    $started = Get-Date
    $launcher = Start-Process @options
    try {
        $answer = Read-Host "$label running. Reach the same scene, press Enter, then switch back to the game within 4 seconds. Type skip to skip"
        if ($answer -eq 'skip') { Report "Skipped $label"; return }
        Start-Sleep -Seconds 4
        [uint32]$foreground = 0
        $null = [Vgpu.CostWindow]::GetWindowThreadProcessId([Vgpu.CostWindow]::GetForegroundWindow(), [ref]$foreground)
        $target = Get-Process -Id $foreground -ErrorAction SilentlyContinue
        if (!$target -or $target.SessionId -ne $dwmSession -or ($renderName -and $target.ProcessName -ne $renderName)) {
            Report "Skipped $label. Foreground process was $($target.ProcessName), expected a renderer in this session ($renderName)."
            return
        }
        $paths = [Vgpu.CostWindow]::GetGraphicsModules([uint32]$target.Id)
        $modules = @($paths | ForEach-Object { [IO.Path]::GetFileName($_) })
        $d3d9 = $paths | Where-Object { [IO.Path]::GetFileName($_) -eq 'd3d9.dll' } | Select-Object -First 1
        $systemD3D9 = $d3d9 -eq "$env:WINDIR\System32\d3d9.dll" -or $d3d9 -eq "$env:WINDIR\SysWOW64\d3d9.dll"
        Report "$label graphics modules=$($modules -join ',') stockD3D9=$systemD3D9"
        $driverLoaded = $modules -contains 'vgpu_d3d11.dll' -or $modules -contains 'vgpu_d3d11_32.dll'
        $on12 = $modules -contains 'd3d9on12.dll'
        if (!$driverLoaded -or (($game.Name -eq 'D3D9On12') -ne $on12) -or
            (!$on12 -and $modules -notcontains 'd3d12.dll')) {
            Report "Skipped $label. Expected rendering modules were missing or the wrong API was active."
            return
        }
        $chain = @{}
        foreach ($entry in Get-CimInstance Win32_Process -Filter "SessionId=$dwmSession") {
            $chain[[int]$entry.ProcessId] = [int]$entry.ParentProcessId
        }
        $ancestor = $target.Id
        for ($hop=0; $hop -lt 8 -and $ancestor -ne $launcher.Id -and $chain.ContainsKey($ancestor); ++$hop) {
            $ancestor = $chain[$ancestor]
        }
        if ($ancestor -ne $launcher.Id) {
            Report "Skipped $label. The renderer was outside the launcher process tree."
            return
        }
        if (!$game.Renderer) {
            $game.Renderer = "$($target.ProcessName).exe"
            Report "Detected $($game.Renderer) as the renderer for $($game.Name)."
        }
        Report "Recording $label for $Seconds seconds."
        $begin = [Diagnostics.Stopwatch]::GetTimestamp()
        $earlyExit = $target.WaitForExit($Seconds * 1000)
        $end = [Diagnostics.Stopwatch]::GetTimestamp()
        $marker = Select-String -LiteralPath $stderr -SimpleMatch -Quiet -Pattern 'Triton shared present:'
        $validation = if ($earlyExit) { 'ExitedEarly' } elseif ($mode -eq 'on' -and $marker) { 'DirectPresent' }
                      elseif ($mode -eq 'off' -and $marker) { 'WrongMode' } else { 'VerifiedProcessTree' }
        Add-Sample $game.Name $mode $run $target.Id $game.Renderer $begin $end $validation
        if (!$earlyExit) { Report "Captured $label. Close the game normally before the next run." }
    } finally {
        Save-CrashEvent $label $game.Renderer $started
        $launcher.Dispose()
    }
}

function Capture-Desktop([string]$mode, [int]$run) {
    Set-Mode $mode
    $env:VGPU_TEARCHECK_NO_CAPTURE = '1'
    $env:VGPU_TEARCHECK_BUFFER_SIZE = '960x540'
    $label = "Desktop-$run-$mode"
    $stdout = Join-Path $Results "$label.stdout.txt"
    $stderr = Join-Path $Results "$label.stderr.txt"
    $app = Start-Process -FilePath (Join-Path $PSScriptRoot 'tearcheck12.exe') `
        -ArgumentList ('{0} 80 1 3 0 0' -f ($Seconds + 6)) -PassThru `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    try {
        $null = $app.Handle
        $deadline = [Diagnostics.Stopwatch]::StartNew()
        while ($app.MainWindowHandle -eq 0 -and !$app.HasExited -and $deadline.Elapsed.TotalSeconds -lt 8) {
            Start-Sleep -Milliseconds 100
            $app.Refresh()
        }
        if ($app.HasExited -or $app.MainWindowHandle -eq 0) {
            Report "Skipped $label. Desktop test window did not open."
            return
        }
        Start-Sleep -Seconds 2
        Report "Recording $label. Leave the test window visible."
        $begin = [Diagnostics.Stopwatch]::GetTimestamp()
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $offset = 0
        while (!$app.HasExited -and ($end - $begin) / [Diagnostics.Stopwatch]::Frequency -lt ($Seconds - 0.1)) {
            $x = 80 + ($offset % 18) * 4
            $null = [Vgpu.CostWindow]::SetWindowPos($app.MainWindowHandle, [IntPtr]::Zero, $x, 100, 0, 0, 0x15)
            ++$offset
            Start-Sleep -Milliseconds 100
        }
        $end = [Diagnostics.Stopwatch]::GetTimestamp()
        $null = $app.WaitForExit(12000)
        $marker = Select-String -LiteralPath $stderr -SimpleMatch -Quiet -Pattern 'Triton shared present:'
        $validation = if (!$app.HasExited -or $app.ExitCode -ne 0 -or ($end - $begin) / [Diagnostics.Stopwatch]::Frequency -lt ($Seconds - 0.1)) { 'Incomplete' }
                      elseif ($mode -eq 'on' -and $marker) { 'DirectPresent' }
                      elseif ($mode -eq 'off' -and $marker) { 'WrongMode' } else { 'VerifiedProcessTree' }
        Add-Sample 'Desktop' $mode $run $app.Id 'tearcheck12.exe' $begin $end $validation
    } finally {
        $app.Dispose()
    }
}

function Check-OptimalSharing {
    $probe = Join-Path $PSScriptRoot 'Check-VenusOptimalShare.exe'
    if (!(Test-Path -LiteralPath $probe)) { return }
    Remove-Item Env:VN_VGPU_NO_LINEAR,Env:VN_TEST_EXTERNAL_OPTIMAL -ErrorAction SilentlyContinue
    try {
        foreach ($tiling in 'linear','optimal') {
            if ($tiling -eq 'optimal') { $env:VN_TEST_EXTERNAL_OPTIMAL = '1' }
            $stdout = Join-Path $Results "venus-$tiling.stdout.txt"
            $stderr = Join-Path $Results "venus-$tiling.stderr.txt"
            $proc = Start-Process -FilePath $probe -ArgumentList $tiling -PassThru -NoNewWindow `
                -RedirectStandardOutput $stdout -RedirectStandardError $stderr
            try {
                $null = $proc.Handle
                if (!$proc.WaitForExit(25000)) {
                    Report "Venus $tiling timed out. PID $($proc.Id) remains available for capture."
                    return
                }
                Report "Venus $tiling exit=$($proc.ExitCode)"
                Get-Content -LiteralPath $stdout | ForEach-Object { Report $_ }
            } finally {
                $proc.Dispose()
            }
        }
    } finally {
        Remove-Item Env:VN_TEST_EXTERNAL_OPTIMAL -ErrorAction SilentlyContinue
    }
}

$games = @(Get-Game 'D3D12'; if (!$D3D12Only) { Get-Game 'D3D9On12' })
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','VGPU_D3D12_SHARE_CREATE_TRACE',
                  'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
$names = @('dwm.exe','tearcheck12.exe') + @($games | ForEach-Object Renderer)
$discoverRenderer = @($games | Where-Object { !$_.Renderer }).Count -gt 0
$filter = if ($discoverRenderer) { '' } else { ($names | Sort-Object -Unique) -join '|' }
$argumentLine = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -CaptureWorker -Results "{1}" -OwnerPid {2} -SessionName "{3}" -ProcessFilter "{4}"' -f
    $PSCommandPath,$Results,$PID,$SessionName,$filter
if (!$GamesOnly) { Check-OptimalSharing }
$previousProbe = [Environment]::GetEnvironmentVariable('VGPU_D3D12_SHARE_TEXTURE_PROBE')
$recorderProcess = Start-Process -FilePath "$PSHOME\powershell.exe" -ArgumentList $argumentLine -Verb RunAs -WindowStyle Hidden -PassThru
try {
    $ready = Join-Path $Results 'recorder-ready'
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$recorderProcess.HasExited -and $clock.Elapsed.TotalSeconds -lt 12) {
        Start-Sleep -Milliseconds 200
    }
    if (!(Test-Path -LiteralPath $ready)) { throw "Could not start PresentMon. Check $Results." }
    $stopGameProbe = $false
    foreach ($game in $games) {
        $run = 0
        $modes = if ($ProbeModes) { $ProbeModes } elseif ($Pairs -eq 1) { 'off','on' } else { 'off','on','on','off' }
        foreach ($mode in $modes) {
            ++$run
            if ($mode -eq 'on' -and $stopGameProbe) {
                Report "Skipped $($game.Name) on run $run after a recorded failure in the probe-on games."
                continue
            }
            try { Capture-Game $game $mode $run }
            catch { Report "Skipped $($game.Name) $mode run ${run}: $_" }
            $failure = Join-Path $Results "$($game.Name)-$run-$mode.crash.txt"
            if ($mode -eq 'on' -and (Test-Path -LiteralPath $failure)) {
                $stopGameProbe = $true
                Report 'Stopping further probe-on game runs after a matching crash or hang report.'
            }
        }
    }
    if (!$GamesOnly) {
        $run = 0
        foreach ($mode in 'on','off','off','on') {
            ++$run
            try { Capture-Desktop $mode $run }
            catch { Report "Skipped desktop $mode run ${run}: $_" }
        }
    }
} finally {
    [Environment]::SetEnvironmentVariable('VGPU_D3D12_SHARE_TEXTURE_PROBE', $previousProbe)
    New-Item -ItemType File -Path (Join-Path $Results 'recorder-stop') -Force | Out-Null
    try {
        if (!$recorderProcess.WaitForExit(22000)) { throw 'PresentMon did not finish writing its capture.' }
        if ($discoverRenderer) {
            $csv = Join-Path $Results 'presents.csv'
            if (Test-Path -LiteralPath $csv) {
                $selected = @{}
                $selected[[string]$dwm.Id] = $true
                foreach ($sample in $windows) { $selected[[string]$sample.ProcessID] = $true }
                $filtered = Join-Path $Results 'presents-filtered.csv'
                Import-Csv -LiteralPath $csv |
                    Where-Object { $selected.ContainsKey($_.ProcessID) } |
                    Export-Csv -LiteralPath $filtered -NoTypeInformation -Encoding UTF8
                [IO.File]::Replace($filtered, $csv, [NullString]::Value)
            }
        }
    } finally {
        $recorderProcess.Dispose()
        Write-Host "Copy the entire $Results folder to /shared."
    }
}
