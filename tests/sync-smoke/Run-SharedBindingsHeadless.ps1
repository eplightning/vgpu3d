$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2476' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2476.' }
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-bindings-headless-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES,
    Env:VN_VGPU_TEST_D3D12_FENCE_IMPORT, Env:VN_VGPU_TEST_D3D12_FENCE_EXPORT -ErrorAction SilentlyContinue
$env:VGPU_D3D11_EXPLICIT_FENCE = '1'
$env:VGPU_D3D11_SHARED_ORDER = '1'
$env:VGPU_D3D11_FENCE_TRACE = '1'
$env:DXVK_LOG_PATH = $folder

$overall = $true
foreach ($arch in 'x64','x86') {
    $exe = Join-Path $PSScriptRoot "$arch\Check-SharedTextureSync-$arch.exe"
    foreach ($mode in 'bound','device') {
        $env:VGPU_D3D11_SHARED_BINDINGS = if ($mode -eq 'bound') { '1' } else { '0' }
        $name = "$arch-$mode"
        $out = Join-Path $folder "$name.out.txt"
        $err = Join-Path $folder "$name.err.txt"
        $args = @{
            FilePath = $exe
            ArgumentList = '--idle-shared-draw'
            WorkingDirectory = $folder
            RedirectStandardOutput = $out
            RedirectStandardError = $err
            NoNewWindow = $true
            PassThru = $true
        }
        $probe = Start-Process @args
        try {
            $null = $probe.Handle
            if ($probe.WaitForExit(12000)) {
                $exitCode = $probe.ExitCode
            } else {
                $probe.Kill()
                $null = $probe.WaitForExit(2000)
                $exitCode = -1
            }
        } finally {
            $probe.Dispose()
        }
        $stderr = [System.IO.File]::ReadAllText($err)
        $boundary = [regex]::Match($stderr, '(?s)Private draw begin(.*?)Private draw end')
        $drawImport = $boundary.Groups[1].Value -match 'Triton explicit fence: private Venus import initialized'
        $passed = $exitCode -eq 0 -and $boundary.Success -and ($drawImport -eq ($mode -eq 'device'))
        $line = "$name Pass=$passed ExitCode=$exitCode DrawImport=$drawImport"
        Write-Host $line
        Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
        Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
        $overall = $overall -and $passed
    }
}
Write-Host "Copy the entire $folder folder to /shared."
if (!$overall) { exit 1 }
