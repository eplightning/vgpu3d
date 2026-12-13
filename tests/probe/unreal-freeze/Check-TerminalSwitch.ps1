$ErrorActionPreference = 'Stop'
$admin = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (!$admin.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Start-Process "$PSHOME\powershell.exe" -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`"" -Wait
    exit
}
$start = Get-Date
$log = Join-Path $PSScriptRoot "terminal-switch-$($start.ToString('yyyyMMdd-HHmmss')).txt"
function Log([string]$s) {
    Write-Host $s
    Add-Content -LiteralPath $log -Encoding UTF8 -Value "$([DateTime]::UtcNow.ToString('o')) $s"
}
function Display {
    Get-CimInstance Win32_VideoController | Where-Object PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' | Select-Object -First 1
}
try {
    $gpu = Display
    Log "Before=$($gpu.DriverVersion) status=$($gpu.ConfigManagerErrorCode)"
    if ($gpu.DriverVersion -ne '1.0.26335.2535' -or $gpu.ConfigManagerErrorCode -ne 0) {
        throw 'Install .2535 first, then open Windows Terminal.'
    }
    $source = Join-Path $PSScriptRoot 'vgpu3d'
    $hash = (Get-FileHash -LiteralPath "$source\vulkan_virtio.dll").Hash
    $watch = @()
    $session = (Get-Process -Id $PID).SessionId
    foreach ($proc in @(Get-Process WindowsTerminal -ErrorAction SilentlyContinue)) {
        if ($proc.SessionId -ne $session) { continue }
        $null = $proc.Handle
        $dlls = @($proc.Modules | Where-Object ModuleName -eq 'vulkan_virtio.dll')
        Log "Terminal=$($proc.Id) window=$($proc.MainWindowHandle) ICDs=$($dlls.Count)"
        foreach ($dll in $dlls) {
            $loaded = (Get-FileHash -LiteralPath $dll.FileName).Hash
            Log "ICD=$($dll.FileName) hash=$loaded"
            if ($loaded -ne $hash) { throw 'Close the old Terminal sessions and reopen Terminal under .2535.' }
        }
        if ($dlls.Count) { $watch += $proc }
    }
    if (!$watch.Count) { throw 'No Terminal process using the .2535 Venus DLL. Open Windows Terminal and leave it visible.' }
    $target = Join-Path $PSScriptRoot "switch-2536-$PID"
    if (Test-Path -LiteralPath $target) { throw "Directory exists: $target" }
    Copy-Item -LiteralPath $source -Destination $target -Recurse
    $inf = Join-Path $target 'vgpu3d.inf'
    $raw = [IO.File]::ReadAllText($inf)
    if (!$raw.Contains('1.0.26335.2535')) { throw 'Unexpected driver package.' }
    [IO.File]::WriteAllText($inf,$raw.Replace('1.0.26335.2535','1.0.26335.2536'),[Text.UTF8Encoding]::new($false))
    Log 'Installing .2536 with identical Venus binaries. Leave Terminal open.'
    & "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$target\install.ps1"
    $rc = $LASTEXITCODE
    Log "InstallExit=$rc"
    Start-Sleep 12
    $gpu = Display
    Log "After=$($gpu.DriverVersion) status=$($gpu.ConfigManagerErrorCode)"
    $ok = $rc -eq 0 -and $gpu.DriverVersion -eq '1.0.26335.2536' -and $gpu.ConfigManagerErrorCode -eq 0
    foreach ($proc in $watch) {
        if ($proc.HasExited) {
            Log "Terminal=$($proc.Id) exited=$($proc.ExitCode)"
            $ok = $false
        } else {
            $proc.Refresh()
            Log "Terminal=$($proc.Id) alive responding=$($proc.Responding) window=$($proc.MainWindowHandle)"
            if (!$proc.Responding) { $ok = $false }
        }
    }
    $events = Get-WinEvent -FilterHashtable @{LogName='Application';Id=1000,1002;StartTime=$start} -ErrorAction SilentlyContinue
    foreach ($e in $events) {
        if ($e.Message -match '(WindowsTerminal|TextInputHost|dwm)\.exe') {
            Log $e.Message
            if ($e.Message -match '(WindowsTerminal|TextInputHost)\.exe') { $ok = $false }
        }
    }
    Log "SwitchPass=$ok"
} catch {
    Log "FAIL $_"
} finally {
    Write-Host "Copy this file to the share: $log"
    Read-Host 'Press Enter to close' | Out-Null
}
