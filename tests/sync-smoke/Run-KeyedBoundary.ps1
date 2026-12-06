param([string]$CdbPath, [switch]$TraceOnly)

$ErrorActionPreference = 'Stop'
$versions = '1.0.26335.2461','1.0.26335.2463'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -in $versions -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $($versions -join ' or ')." }

$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-keyed-boundary-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}

function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Run-Bounded([string]$exe, [string]$argsLine, [string]$directory, [string]$name, [int]$timeout) {
    $out = Join-Path $directory "$name.out.txt"
    $err = Join-Path $directory "$name.err.txt"
    $launch = @{
        FilePath = $exe
        WorkingDirectory = $directory
        NoNewWindow = $true
        PassThru = $true
        RedirectStandardOutput = $out
        RedirectStandardError = $err
    }
    if ($argsLine) { $launch.ArgumentList = $argsLine }
    $process = Start-Process @launch
    try {
        $null = $process.Handle
        if ($process.WaitForExit($timeout)) {
            $exit = $process.ExitCode
        } else {
            & taskkill.exe /PID $process.Id /T /F 2>&1 | Out-File (Join-Path $directory "$name.timeout.txt")
            $null = $process.WaitForExit(2000)
            $exit = -1
        }
    } finally {
        $process.Dispose()
    }
    Report "$name ExitCode=$exit"
    if ($name -notlike '*-debugger') {
        Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
    }
}

$exe = Join-Path $PSScriptRoot 'x64\Check-SharedTextureSync.exe'
if (!$TraceOnly) {
    foreach ($producer in 'x64','x86') {
        $consumer = if ($producer -eq 'x64') { 'x86' } else { 'x64' }
        $producerExe = Join-Path $PSScriptRoot "$producer\Check-SharedTextureSync.exe"
        $peer = Join-Path $PSScriptRoot "$consumer\Check-SharedTextureSync.exe"
        Run-Bounded $producerExe ('fence - "{0}" -' -f $peer) $folder "shared-fence-$producer-to-$consumer" 25000
    }
    $peer = Join-Path $PSScriptRoot 'x86\Check-SharedTextureSync.exe'
    foreach ($control in 'fence-cpu-wait','fence-drain','fence-drain-cpu-wait') {
        Run-Bounded $exe ('{0} - "{1}" -' -f $control,$peer) $folder "$control-x64-to-x86" 25000
    }
}

if (!$CdbPath) {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Debuggers\x64\cdb.exe'
    if (Test-Path -LiteralPath $kits) {
        $CdbPath = $kits
    } else {
        $command = Get-Command cdb.exe -ErrorAction SilentlyContinue
        if ($command) { $CdbPath = $command.Source }
    }
}
if ($CdbPath -and (Test-Path -LiteralPath $CdbPath)) {
    $trace = Join-Path $folder 'trace'
    $null = New-Item -ItemType Directory -Path $trace
    Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.dbg' | Copy-Item -Destination $trace
    Report "CdbPath=$CdbPath"
    foreach ($mode in 'keyed','fence') {
        $arguments = '-o -G -y . -logo {0}-cdb.log -cf keyed-start.dbg "{1}" {0} - "{1}" -' -f $mode,$exe
        Run-Bounded $CdbPath $arguments $trace "$mode-debugger" 35000
        $log = Join-Path $trace "$mode-cdb.log"
        if (Test-Path -LiteralPath $log) {
            $markers = @(Select-String -LiteralPath $log -Pattern '^VGPU_TRACE_ARMED|^VGPU_IMAGE_MISMATCH')
            foreach ($marker in $markers) { Report $marker.Line }
            $phases = @(Select-String -LiteralPath $log -SimpleMatch 'VGPU_PHASE')
            $sync = @(Select-String -LiteralPath $log -Pattern 'KMT_(ACQUIRE|RELEASE|SIGNAL2|SYNC) pid=')
            Report "$mode TraceBytes=$((Get-Item -LiteralPath $log).Length) PhaseLines=$($phases.Count) SyncLines=$($sync.Count)"
        }
    }
} else {
    Report 'Debugger missing. Install the x64 Debugging Tools for Windows or pass -CdbPath to this runner.'
}

$readback = Join-Path $PSScriptRoot 'Check-BltReadbackExport.exe'
if (!$TraceOnly -and (Test-Path -LiteralPath $readback)) {
    Run-Bounded $readback '' $folder 'blt-readback-export-x64' 20000
}

Write-Host "Copy the entire $folder folder to /shared, including the trace directory."
