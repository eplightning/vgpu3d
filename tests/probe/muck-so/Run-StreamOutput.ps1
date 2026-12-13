param([switch]$Diagnostic)
$ErrorActionPreference = 'Stop'
$admin = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if ($admin.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run normally. Only the driver installers need elevation.' }
if ($PSScriptRoot -match '^\\') { throw 'Copy the complete folder to the Windows disk first.' }
function Active {
    $d = Get-CimInstance Win32_VideoController | Where-Object PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' | Select-Object -First 1
    if ($d -and $d.ConfigManagerErrorCode -eq 0) { return $d.DriverVersion }
}
function Closed {
    while (Get-Process Muck -ErrorAction SilentlyContinue) {
        $null = Read-Host 'Close Muck normally, then press Enter'
    }
}
$exe = 'C:\Program Files (x86)\Steam\steamapps\common\Muck\Muck.exe'
if (!(Test-Path -LiteralPath $exe)) { $exe = (Read-Host 'Full path to Muck.exe').Trim().Trim('"') }
$game = Get-Item -LiteralPath $exe
if ($game.Name -ne 'Muck.exe') { throw 'Expected Muck.exe.' }
Closed
if (Get-Process Dbgview,Dbgview64,Dbgview64a -ErrorAction SilentlyContinue) { throw 'Close DebugView before this test.' }
if ($Diagnostic) {
    if ((Active) -ne '1.0.26335.2536') { throw 'Start on .2536.' }
    foreach ($version in '1.0.26335.2536','1.0.26335.2539') {
        $base = Join-Path $PSScriptRoot $version
        $inf = Get-Content -LiteralPath "$base\vgpu3d.inf" -Raw
        if (!$inf.Contains(",$version") -or !(Test-Path -LiteralPath "$base\install.ps1")) { throw "Check package $version" }
        if ((Get-FileHash -LiteralPath "$base\viogpu3d.sys").Hash -ne 'cc542fc735c2019df9995bb09b119b6eb5f73df8035471b63c7bba92393e3c78') { throw "Unexpected kernel driver in $version" }
    }
}
$folder = Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) ('vgpu-muck-so-' + (Get-Date -Format yyyyMMdd-HHmmss-fff))
$null = New-Item -ItemType Directory -Path $folder
function Note($s) {
    Write-Host $s
    Add-Content -LiteralPath "$folder\summary.txt" -Value $s -Encoding UTF8
}
$reboot = $false
function Install([ValidateSet('1.0.26335.2536','1.0.26335.2539')][string]$version) {
    Closed
    Note "Approve installation of $version"
    $file = Join-Path $PSScriptRoot "$version\install.ps1"
    $p = Start-Process "$PSHOME\powershell.exe" -Verb RunAs -PassThru -Wait -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$file`""
    Note "Installer exit=$($p.ExitCode)"
    if ($p.ExitCode -in 3,3010) { $script:reboot = $true }
    if ($p.ExitCode -ne 0) { throw "Installation of $version incomplete." }
    for ($i=0;$i -lt 15;$i++) {
        Start-Sleep 2
        if ((Active) -eq $version) { return }
    }
    throw "Expected $version."
}
function Capture {
    $v = Active
    if (!$v) { throw 'Adapter unavailable.' }
    $dir = New-Item -ItemType Directory -Path "$folder\$v"
    $env:DXVK_LOG_PATH = $dir.FullName
    $env:DXVK_LOG_LEVEL = 'info'
    Note "Launching Muck on $v. Close normally after 10 seconds at the menu."
    $line = '"{0}" -force-d3d11-bitblt-model "{1}\unity.log"' -f $game.FullName,$dir.FullName
    $p = Start-Process "$PSScriptRoot\Trace-Muck.exe" -ArgumentList $line -WorkingDirectory $game.DirectoryName -NoNewWindow -PassThru -Wait -RedirectStandardOutput "$dir\triton.log" -RedirectStandardError "$dir\stderr.txt"
    Closed
    $log = [string](Get-Content -LiteralPath "$dir\triton.log" -Raw)
    $fail = [regex]::Matches($log,'SO-only GS: D3D11 create from VS bytecode failed 0x80070057').Count
    $miss = [regex]::Matches($log,'no output-signature match').Count
    $detail = [regex]::Matches($log,'SOProbe ').Count
    $bad = [regex]::Matches($log,'SOProbe draw .*ready=0').Count
    Note "Driver=$v helper=$($p.ExitCode) VSFailures=$fail unmatchedEntries=$miss details=$detail sampledMissingDraws=$bad"
    if ($log -notmatch 'debugStrings=1' -or $log -notmatch 'Triton:') { throw 'Missing debug output.' }
    if ($v -eq '1.0.26335.2539' -and !$detail) { throw 'No stream-output details captured.' }
}
Note "Results in $folder"
try {
    if ($Diagnostic) { Install '1.0.26335.2539' }
    Capture
} catch {
    Note "Error at line $($_.InvocationInfo.ScriptLineNumber) $_"
    throw
} finally {
    if ($Diagnostic -and !$reboot -and (Active) -ne '1.0.26335.2536') { Install '1.0.26335.2536' }
    Note "Final driver=$(Active) restart requested=$reboot"
    Note "Copy the complete results folder $folder to the share."
}
