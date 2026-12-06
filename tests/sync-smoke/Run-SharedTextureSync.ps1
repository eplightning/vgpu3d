param([switch]$TokenProbe, [switch]$FlushProbe)

$ErrorActionPreference = 'Stop'
$version = if ($FlushProbe) { '1.0.26335.2460' }
           elseif ($TokenProbe) { '1.0.26335.2459' }
           else { '1.0.26335.2458' }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $version -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$desktop = [Environment]::GetFolderPath('Desktop')
$prefix = if ($FlushProbe) { 'vgpu-phase4-shared-flush' }
          elseif ($TokenProbe) { 'vgpu-phase4-shared-token' }
          else { 'vgpu-phase4-shared-texture-sync' }
$folder = Join-Path $desktop ("$prefix-{0:yyyyMMdd-HHmmss-fff}" -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
Write-Host "DriverVersion=$($adapter.DriverVersion)"
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES','DXVK_CONFIG_FILE','DXVK_CONFIG',
                  'VGPU_D3D11_SHARED_TOKEN_PROBE','VGPU_D3D11_SHARED_FLUSH_PROBE') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
$env:DXVK_LOG_LEVEL = 'info'

function Run-Case([string]$provider, [string]$mode, [string]$producer, [string]$consumer, [string]$variant = '') {
    $name = "$provider-$mode-$producer-to-$consumer"
    if ($FlushProbe) {
        $name += "-flush$variant"
        $env:VGPU_D3D11_SHARED_FLUSH_PROBE = $variant
    } elseif ($variant) {
        $name += "-token$variant"
        $env:VGPU_D3D11_SHARED_TOKEN_PROBE = $variant
    } else {
        Remove-Item Env:VGPU_D3D11_SHARED_TOKEN_PROBE -ErrorAction SilentlyContinue
    }
    $directory = Join-Path $folder $name
    $null = New-Item -ItemType Directory -Path $directory
    $env:DXVK_LOG_PATH = $directory
    $producerDll = '-'
    $consumerDll = '-'
    if ($provider -eq 'dxvk') {
        $null = New-Item -ItemType Directory -Path (Join-Path $directory 'consumer')
        $producerDll = Join-Path $PSScriptRoot "$producer\dxvk_d3d11.dll"
        $consumerDll = Join-Path $PSScriptRoot "$consumer\dxvk_d3d11.dll"
    }
    $exe = Join-Path $PSScriptRoot "$producer\Check-SharedTextureSync.exe"
    $peer = Join-Path $PSScriptRoot "$consumer\Check-SharedTextureSync.exe"
    $out = Join-Path $directory 'probe.out.txt'
    $err = Join-Path $directory 'probe.err.txt'
    $argsLine = '{0} "{1}" "{2}" "{3}"' -f $mode, $producerDll, $peer, $consumerDll
    $process = Start-Process -FilePath $exe -ArgumentList $argsLine -PassThru -NoNewWindow `
        -WorkingDirectory $directory -RedirectStandardOutput $out -RedirectStandardError $err
    try {
        $null = $process.Handle
        if ($process.WaitForExit(25000)) {
            $exit = $process.ExitCode
        } else {
            & taskkill.exe /PID $process.Id /T /F 2>&1 | Out-File (Join-Path $directory 'timeout.txt')
            $null = $process.WaitForExit(2000)
            $exit = -1
        }
    } finally {
        $process.Dispose()
    }
    $line = "$name ExitCode=$exit"
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
    Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
    return $exit
}

$controls = $true
$providers = if ($TokenProbe -or $FlushProbe) { 'system' } else { 'system','dxvk' }
foreach ($provider in $providers) {
    foreach ($producer in 'x64','x86') {
        $consumer = if ($producer -eq 'x64') { 'x86' } else { 'x64' }
        $controlMode = if ($FlushProbe) { '0' } else { '' }
        $controlExit = Run-Case $provider 'control' $producer $consumer $controlMode
        if ($controlExit -ne 0) { $controls = $false }
        if ($FlushProbe) {
            $null = Run-Case $provider 'keyed' $producer $consumer '0'
            $null = Run-Case $provider 'keyed' $producer $consumer '1'
            $null = Run-Case $provider 'keyed-drain' $producer $consumer '0'
        } elseif ($TokenProbe) {
            $null = Run-Case $provider 'keyed-drain' $producer $consumer '0'
            foreach ($token in '0','1','2','3') {
                $null = Run-Case $provider 'keyed' $producer $consumer $token
            }
        } else {
            $null = Run-Case $provider 'keyed' $producer $consumer
        }
    }
}
"AllNonKeyedControlsPassed=$controls" | Add-Content -LiteralPath $summary -Encoding UTF8
Write-Host "AllNonKeyedControlsPassed=$controls"
Write-Host "Copy the entire $folder folder to /shared, including the per-case logs."
exit ([int]!$controls)
