param([switch]$ShadersOnly, [switch]$CheckDefault)

$ErrorActionPreference = 'Stop'
$version = if ($CheckDefault) { '1.0.26335.2465' } else { '1.0.26335.2464' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $version -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-keyed-ordering-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
if ($CheckDefault) {
    $registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
    try {
        $settings = $registry.OpenSubKey('SOFTWARE\vgpu')
        $policy = if ($settings) { $settings.GetValue('D3D11SharedOrder', 'absent') } else { 'absent' }
        "D3D11SharedOrderRegistry=$policy" | Add-Content -LiteralPath $summary -Encoding UTF8
    } finally {
        if ($settings) { $settings.Dispose() }
        $registry.Dispose()
    }
}
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}

function Run-Case([string]$Producer, [string]$Consumer, [string]$Mode, [string]$Policy) {
    if ($Policy -eq 'default') {
        Remove-Item Env:VGPU_D3D11_SHARED_ORDER -ErrorAction SilentlyContinue
    } else {
        $env:VGPU_D3D11_SHARED_ORDER = $Policy
    }
    $label = "$Producer-to-$Consumer-$Mode-order-$Policy"
    $exe = Join-Path $PSScriptRoot "$Producer\Check-SharedTextureSync.exe"
    $peer = Join-Path $PSScriptRoot "$Consumer\Check-SharedTextureSync.exe"
    $out = Join-Path $folder "$label.out.txt"
    $err = Join-Path $folder "$label.err.txt"
    $process = Start-Process -FilePath $exe -ArgumentList ('{0} - "{1}" -' -f $Mode,$peer) -NoNewWindow -PassThru `
        -WorkingDirectory $folder -RedirectStandardOutput $out -RedirectStandardError $err
    try {
        $null = $process.Handle
        if ($process.WaitForExit(20000)) {
            $exitCode = $process.ExitCode
        } else {
            & taskkill.exe /PID $process.Id /T /F 2>&1 | Out-File (Join-Path $folder "$label.timeout.txt")
            $null = $process.WaitForExit(2000)
            $exitCode = -1
        }
    } finally {
        $process.Dispose()
    }
    $relay = @(Select-String -LiteralPath $err -SimpleMatch 'inner marker relayed').Count
    $outer = @(Select-String -LiteralPath $err -SimpleMatch 'outer wait passed').Count
    $drain = @(Select-String -LiteralPath $err -SimpleMatch 'using bounded inner GPU drain').Count
    $ordered = if ($Policy -eq '0') {
        $outer -eq 0 -and $relay -eq 0 -and $drain -eq 0
    } else {
        $outer -eq 2 -and ($relay + $drain) -ge 2
    }
    $pass = $exitCode -eq 0 -and $ordered
    $line = "$label Pass=$pass ExitCode=$exitCode Outer=$outer Relay=$relay Drain=$drain"
    Write-Host $line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $line
    Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
    return $pass
}

$overall = $true
$modes = if ($ShadersOnly -or $CheckDefault) { 'keyed-draw','keyed-dispatch' } else { 'keyed','keyed-copy' }
$activePolicy = if ($CheckDefault) { 'default' } else { '1' }
foreach ($producer in 'x64','x86') {
    $consumer = if ($producer -eq 'x64') { 'x86' } else { 'x64' }
    if (!$ShadersOnly -or $CheckDefault) {
        $pass = Run-Case $producer $consumer 'keyed-drain' '0'
        $overall = $overall -and $pass
    }
    foreach ($mode in $modes) {
        $pass = Run-Case $producer $consumer $mode $activePolicy
        $overall = $overall -and $pass
    }
}
Write-Host "Copy the entire $folder folder to /shared."
if (!$overall) { exit 1 }
