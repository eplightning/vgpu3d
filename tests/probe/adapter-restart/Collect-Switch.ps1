#Requires -RunAsAdministrator
$ErrorActionPreference = 'Continue'
$dir = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-switch-{0:yyyyMMdd-HHmmss}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $dir -ErrorAction Stop
$os = Get-CimInstance Win32_OperatingSystem
$since = (Get-Date).AddDays(-1)
if ($os.LastBootUpTime.AddHours(-2) -lt $since) { $since = $os.LastBootUpTime.AddHours(-2) }
$summary = Join-Path $dir 'summary.txt'
function Note([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}
Note "Results in $dir"
Note "Local time $(Get-Date -Format o) Boot $($os.LastBootUpTime.ToString('o')) Since $($since.ToString('o'))"
Get-CimInstance Win32_VideoController | Select-Object Name,DriverVersion,ConfigManagerErrorCode,CurrentRefreshRate | Format-List | Out-File $summary -Append -Encoding UTF8
$source = @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class ShellGeometry {
    [StructLayout(LayoutKind.Sequential)]
    public struct Rect {
        public int left, top, right, bottom;
        public override string ToString() {
            return String.Format("{0},{1} to {2},{3} ({4}x{5})",left,top,right,bottom,right-left,bottom-top);
        }
    }
    [StructLayout(LayoutKind.Sequential)]
    struct MonitorInfo { public int size; public Rect screen,work; public uint flags; }
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr value);
    [DllImport("user32.dll")] static extern uint GetDpiForWindow(IntPtr window);
    [DllImport("user32.dll")] static extern uint GetDpiForSystem();
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr window, out Rect rect);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] static extern IntPtr MonitorFromWindow(IntPtr window, uint flags);
    [DllImport("user32.dll")] static extern bool GetMonitorInfo(IntPtr monitor, ref MonitorInfo info);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr FindWindow(string name,string title);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassName(IntPtr window,StringBuilder name,int capacity);
    delegate bool Callback(IntPtr window,IntPtr param);
    [DllImport("user32.dll")] static extern bool EnumChildWindows(IntPtr parent, Callback callback, IntPtr param);
    [DllImport("shcore.dll")] static extern int GetDpiForMonitor(IntPtr monitor,int type,out uint x,out uint y);
    public static string Read() {
        IntPtr old = SetThreadDpiAwarenessContext(new IntPtr(-4));
        try {
            StringBuilder output = new StringBuilder();
            IntPtr bar = FindWindow("Shell_TrayWnd",null);
            if (bar == IntPtr.Zero) return "No Shell_TrayWnd found";
            IntPtr monitor = MonitorFromWindow(bar,2);
            MonitorInfo info = new MonitorInfo();
            info.size = Marshal.SizeOf(info);
            GetMonitorInfo(monitor,ref info);
            uint x,y;
            GetDpiForMonitor(monitor,0,out x,out y);
            output.AppendFormat("screen={0} work={1} monitorDpi={2}x{3} systemDpi={4}\r\n",info.screen,info.work,x,y,GetDpiForSystem());
            Callback log = delegate(IntPtr h,IntPtr unused) {
                StringBuilder name = new StringBuilder(128);
                GetClassName(h,name,128);
                Rect r;
                GetWindowRect(h,out r);
                output.AppendFormat("{0} visible={1} dpi={2} rect={3}\r\n",name,IsWindowVisible(h),GetDpiForWindow(h),r);
                return true;
            };
            log(bar,IntPtr.Zero);
            EnumChildWindows(bar,log,IntPtr.Zero);
            return output.ToString();
        } finally { if (old != IntPtr.Zero) SetThreadDpiAwarenessContext(old); }
    }
}
'@
try {
    Add-Type -TypeDefinition $source -ErrorAction Stop
    Note ([ShellGeometry]::Read())
} catch { Note "Geometry failed $_" }
Get-CimInstance Win32_VideoController | Select-Object Name,CurrentHorizontalResolution,CurrentVerticalResolution,CurrentRefreshRate | Format-List | Out-File $summary -Append -Encoding UTF8
Get-Process explorer,dwm -ErrorAction SilentlyContinue | Select-Object Name,Id,StartTime | Format-Table | Out-File $summary -Append -Encoding UTF8
Get-ChildItem 'HKCU:\Control Panel\Desktop\PerMonitorSettings' -ErrorAction SilentlyContinue | ForEach-Object { Note "Per-monitor scale step $($_.GetValue('DpiValue'))" }
$key = 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\dwm.exe'
$cfg = Get-ItemProperty $key -ErrorAction SilentlyContinue
Note "DWM WER DumpType=$($cfg.DumpType) DumpFolder=$($cfg.DumpFolder)"
$service = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D' -ErrorAction SilentlyContinue
Note "Current boot guard=$($service.VgpuBootGuard)"
$folders = @("$env:ProgramData\VgpuDwmDumps","$env:LOCALAPPDATA\CrashDumps","$env:windir\LiveKernelReports","$env:windir\Minidump")
if ($cfg.DumpFolder) { $folders += [Environment]::ExpandEnvironmentVariables($cfg.DumpFolder) }
$dumps = @(foreach ($path in ($folders | Sort-Object -Unique)) {
    Get-ChildItem -LiteralPath $path -Filter '*.dmp' -Recurse -ErrorAction SilentlyContinue |
      Where-Object { $_.LastWriteTime -ge $since -and ($_.Name -match '^(dwm|explorer)\.' -or $_.FullName -match 'LiveKernelReports|Minidump') }
})
foreach ($dump in $dumps) { Note "$($dump.LastWriteTime.ToString('o')) $($dump.FullName) bytes=$($dump.Length)" }
Note "Recent dump count $($dumps.Count)"
foreach ($log in 'Application','System','Microsoft-Windows-Kernel-PnP/Configuration','Microsoft-Windows-Dwm-Core/Operational','Microsoft-Windows-DxgKrnl/Operational','Microsoft-Windows-CodeIntegrity/Operational') {
    $name = $log.Replace('/','-')
    $events = @(Get-WinEvent -FilterHashtable @{ LogName=$log; StartTime=$since } -ErrorAction SilentlyContinue | Where-Object {
        if ($log -eq 'Application') { $_.Id -in 1000,1001,1002,9020,9027 -and $_.Message -match 'dwm|explorer|Desktop Window|vgpu|LiveKernelEvent|VioGpu|dxgkrnl|dxgi' }
        elseif ($log -eq 'System') { $_.ProviderName -match 'Display|DxgKrnl|Dwm|VioGpu|Kernel-PnP|WER-SystemErrorReporting' -or $_.Id -in 41,6005,6006,6008,4101,1074 }
        elseif ($log -match 'PnP|CodeIntegrity') { $_.Message -match 'VEN_1AF4&DEV_1050|vgpu|VioGpu|vulkan_virtio|dxvk' }
        else { $true }
    } | Select-Object -First 500)
    Note "$log events=$($events.Count)"
    $events | Format-List TimeCreated,Id,ProviderName,LevelDisplayName,Message | Out-File "$dir\$name.txt" -Encoding UTF8 -Width 500
}
Get-Content "$env:windir\INF\setupapi.dev.log" -Tail 40000 -ErrorAction SilentlyContinue |
    Select-String 'vgpu3d|viogpu3d|VEN_1AF4&DEV_1050|26335\.2546' -Context 2,4 |
    Out-File "$dir\install.txt" -Encoding UTF8 -Width 500
foreach ($store in 'ReportArchive','ReportQueue') {
    Get-ChildItem "$env:ProgramData\Microsoft\Windows\WER\$store" -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.LastWriteTime -ge $since -and $_.Name -match 'dwm.exe|explorer.exe|LiveKernelEvent|Kernel_' } |
        ForEach-Object {
            $_.Name | Out-File "$dir\wer.txt" -Append -Encoding UTF8
            Get-Content (Join-Path $_.FullName 'Report.wer') -ErrorAction SilentlyContinue |
                Where-Object { $_ -match '^(EventType|EventTime|Sig\[|FriendlyEventName|ReportIdentifier)|^LoadedModule.*(vgpu|VioGpu|dxvk|d3d11|dxgi|vulkan|dwmcore)' } |
                Out-File "$dir\wer.txt" -Append -Encoding UTF8
        }
}
$cdb = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Debuggers\x64\cdb.exe'
if (!(Test-Path $cdb)) { $cdb = (Get-Command cdb.exe -ErrorAction SilentlyContinue).Source }
$last = $dumps | Where-Object Name -like 'dwm*.dmp' | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($last -and $cdb) {
    Note 'Extracting the latest DWM exception and stack locally.'
    & $cdb -z $last.FullName -y "$env:LOCALAPPDATA\VgpuSymbols" -c '.exr -1; .ecxr; kv; lm; q' 2>&1 | Out-File "$dir\dwm-stack.txt" -Encoding UTF8 -Width 500
} elseif ($last) { Note 'DWM dump found. No x64 cdb located.' }
Note "Copy the entire $dir folder. No dump files included."
