$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq '1.0.26335.2469' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2469.' }

$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-fence-boundary-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
Remove-Item Env:VK_DRIVER_FILES, Env:VK_ICD_FILENAMES, Env:VK_ADD_DRIVER_FILES -ErrorAction SilentlyContinue
$env:VGPU_D3D11_FENCE_TRACE = '1'
$env:VN_VGPU_TEST_D3D12_FENCE_IMPORT = '1'
$env:DXVK_LOG_PATH = $folder
$env:DXVK_LOG_LEVEL = 'warn'
$env:MESA_LOG_LEVEL = 'error'

$passed = $true
foreach ($arch in 'x64','x86') {
    $exe = Join-Path $PSScriptRoot "$arch\Check-ExplicitFence-$arch.exe"
    foreach ($mode in '0','1') {
        $env:VGPU_D3D11_EXPLICIT_FENCE = $mode
        $name = "$arch-mode$mode"
        $out = Join-Path $folder "$name.out.txt"
        $err = Join-Path $folder "$name.err.txt"
        $args = @{
            FilePath = $exe
            ArgumentList = '--signal-boundary'
            NoNewWindow = $true
            WorkingDirectory = $folder
            RedirectStandardOutput = $out
            RedirectStandardError = $err
            PassThru = $true
        }
        $probe = Start-Process @args
        try {
            $null = $probe.Handle
            if ($probe.WaitForExit(15000)) {
                $exitCode = $probe.ExitCode
            } else {
                $probe.Kill()
                $null = $probe.WaitForExit(2000)
                $exitCode = -1
            }
        } finally {
            $probe.Dispose()
        }

        $ddi = Select-String -LiteralPath $err -Pattern '^Triton fence DDI:'
        $pass = $exitCode -eq 0 -and $ddi
        $line = "$name pass=$pass exit=$exitCode"
        Write-Host $line
        Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
        Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
        $passed = $passed -and $pass
    }
}
Write-Host "Copy the entire $folder folder to /shared."
if (!$passed) { exit 1 }
