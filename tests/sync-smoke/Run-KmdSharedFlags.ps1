param(
    [switch]$TraceWorker,
    [string]$ResultDirectory,
    [int]$OwnerPid,
    [string]$SessionName
)

$ErrorActionPreference = 'Stop'
$provider = '{805f7912-523b-420a-b277-8c1893399e14}'
if ($TraceWorker) {
    $traceFile = Join-Path $ResultDirectory 'allocation.etl'
    $log = Join-Path $ResultDirectory 'recorder.txt'
    $start = & logman.exe start $SessionName -p $provider 0x0 0x4 -o $traceFile -ets 2>&1
    $code = $LASTEXITCODE
    $start | Out-File -LiteralPath $log
    if ($code -ne 0) { exit 1 }
    try {
        New-Item -ItemType File -Path (Join-Path $ResultDirectory 'recorder-ready') | Out-Null
        $clock = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path -LiteralPath (Join-Path $ResultDirectory 'recorder-stop')) -and
               (Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue) -and $clock.Elapsed.TotalSeconds -lt 150) {
            Start-Sleep -Milliseconds 200
        }
    } finally {
        & logman.exe stop $SessionName -ets 2>&1 | Out-File -LiteralPath $log -Append
        if (Test-Path -LiteralPath $traceFile) {
            & tracerpt.exe $traceFile -of XML -o (Join-Path $ResultDirectory 'allocation.xml') -y 2>&1 |
                Out-File -LiteralPath $log -Append
        }
    }
    exit
}
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2498' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2498.' }
$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-kmd-shared-flags-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
$session = "KmdSharedFlags-$PID"
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

Remove-Item Env:VGPU_D3D12_SHARE_TEXTURE_PROBE,Env:VK_DRIVER_FILES,Env:VK_ICD_FILENAMES,Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
$env:VGPU_D3D12_SHARE_CREATE_TRACE = '1'
function Run-Probe([string]$name, [string]$exe, [string]$arguments) {
    $options = @{
        FilePath=Join-Path $PSScriptRoot $exe
        ArgumentList=$arguments
        NoNewWindow=$true
        WorkingDirectory=$folder
        PassThru=$true
        RedirectStandardOutput=Join-Path $folder "$name.stdout.txt"
        RedirectStandardError=Join-Path $folder "$name.stderr.txt"
    }
    $proc = Start-Process @options
    try {
        $null = $proc.Handle
        if ($proc.WaitForExit(12000)) { Report "$name pid=$($proc.Id) exit=$($proc.ExitCode)" }
        else { Report "$name pid=$($proc.Id) timed out" }
    } finally {
        $proc.Dispose()
    }
}

$arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -TraceWorker -ResultDirectory "{1}" -OwnerPid {2} -SessionName "{3}"' -f
    $PSCommandPath,$folder,$PID,$session
$worker = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru
try {
    $ready = Join-Path $folder 'recorder-ready'
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $clock.Elapsed.TotalSeconds -lt 12) {
        Start-Sleep -Milliseconds 200
    }
    if (!(Test-Path -LiteralPath $ready)) { throw "Could not start the allocation trace. See $folder." }
    foreach ($arch in 'x64','x86') {
        Run-Probe "$arch-private" "$arch\Check-D3D12TextureOpen.exe" '--trace-shape private'
        Run-Probe "$arch-native-shared" "$arch\Check-D3D12TextureOpen.exe" '--trace-shape shared'
        Run-Probe "$arch-keyed-11on12" "$arch\Check-D3D12TextureOpen.exe" '--trace-shape on12'
        Run-Probe "$arch-legacy-9on12" "$arch\Check-D3D9On12Shared.exe" '--trace-create'
        Run-Probe "$arch-swapchain" "$arch\d3d9test.exe" '--on12'
    }
} finally {
    New-Item -ItemType File -Path (Join-Path $folder 'recorder-stop') -Force | Out-Null
    $null = $worker.WaitForExit(20000)
    $worker.Dispose()
    Write-Host "Copy the entire $folder folder to /shared."
}
