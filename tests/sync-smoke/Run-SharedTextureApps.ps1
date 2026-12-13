param([switch]$Producer11Only, [switch]$LateShare, [switch]$DefaultLateShare, [string]$ExpectedVersion, [string]$ResultsRoot)

$ErrorActionPreference = 'Stop'
$version = if ($DefaultLateShare) { '1.0.26335.2505' } elseif ($LateShare) { '1.0.26335.2500' } elseif ($Producer11Only) { '1.0.26335.2499' } else { '1.0.26335.2496' }
if ($ExpectedVersion) { $version = $ExpectedVersion }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $version -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$desktop = [Environment]::GetFolderPath('Desktop')
if ($ResultsRoot) { $desktop = $ResultsRoot }
$folder = Join-Path $desktop ('vgpu-wpf-present-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES',
                  'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY','VGPU_D3D12_LATE_SHARE') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
$overall = $true
foreach ($arch in 'x64','x86') {
    $root = if ($arch -eq 'x86') { 'SysWOW64' } elseif ([Environment]::Is64BitProcess) { 'System32' } else { 'Sysnative' }
    $ps = Join-Path $env:WINDIR "$root\WindowsPowerShell\v1.0\powershell.exe"
    $script = Join-Path $PSScriptRoot "$arch\Check-D3DImage.ps1"
    $cases = if ($DefaultLateShare) { 'plain-stock','private','shared','d3d11','shared-off' } elseif ($LateShare) { 'plain-stock','private','shared','d3d11' } elseif ($Producer11Only) { 'd3d11' } elseif ($arch -eq 'x64') { 'plain-stock','plain-shared','software','shared','private' } else { 'shared' }
    foreach ($source in $cases) {
        Remove-Item Env:VGPU_D3D12_SHARE_TEXTURE_PROBE -ErrorAction SilentlyContinue
        Remove-Item Env:VGPU_D3D12_LATE_SHARE -ErrorAction SilentlyContinue
        if ($LateShare -and $source -ne 'plain-stock') {
            $env:VGPU_D3D12_LATE_SHARE = '1'
            $env:VGPU_D3D12_SHARE_CREATE_TRACE = '1'
        }
        if ($DefaultLateShare) {
            $env:VGPU_D3D12_SHARE_CREATE_TRACE = '1'
            $env:VGPU_WPF_SKIP_NATIVE_TRANSFER = '1'
            if ($source -eq 'shared-off') { $env:VGPU_D3D12_LATE_SHARE = '0' }
        } elseif (!$LateShare -and $source -in 'plain-shared','shared','private') {
            $env:VGPU_D3D12_SHARE_TEXTURE_PROBE = '1'
        }
        $mode = if ($source -like 'plain-*') { 'plain' } elseif ($source -eq 'shared-off') { 'shared' } else { $source }
        $stdout = Join-Path $folder "$arch-$source.stdout.txt"
        $stderr = Join-Path $folder "$arch-$source.stderr.txt"
        Report "Starting $arch WPF case $source. Leave the test window visible."
        $proc = Start-Process -FilePath $ps -ArgumentList "-NoProfile -STA -ExecutionPolicy Bypass -File `"$script`" -Mode $mode" `
            -WorkingDirectory (Split-Path -Parent $script) -PassThru -NoNewWindow `
            -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        try {
            $null = $proc.Handle
            if (!$proc.WaitForExit(45000)) {
                Report "$arch $source WPF timed out. PID $($proc.Id) remains available."
                Write-Host "Copy the entire $folder folder to /shared."
                exit 1
            }
            $out = [string](Get-Content -LiteralPath $stdout -Raw)
            $err = [string](Get-Content -LiteralPath $stderr -Raw)
            $passed = $proc.ExitCode -eq 0 -and $out -match 'PASS: (WPF D3DImage displayed all four frames|plain WPF window displayed green)'
            $aliased = $err -match 'Triton D3D12 shared open: aliased resource \d+x\d+ fmt=\d+ pitch=\d+'
            if ($Producer11Only) { $passed = $passed -and $aliased }
            $promoted = $err -match 'Triton D3D12 companion open: promoted'
            $nv14 = $err -match 'Triton D3D12 companion open: promoted [^\r\n]*nv14=1'
            $pixels = $passed
            if (($LateShare -or $DefaultLateShare) -and $source -ne 'plain-stock') { $passed = $passed -and $promoted }
            if ($source -eq 'shared-off') { $passed = !$promoted -and $err -match 'Triton D3D12 shared open: unsupported metadata' }
            if ($ExpectedVersion -in '1.0.26335.2542','1.0.26335.2543' -and $source -in 'private','shared','d3d11') {
                $passed = $passed -and $nv14
            }
            Report "$arch $source WPF nv14=$nv14 pixels=$pixels casePass=$passed D3D12AliasLogged=$aliased CompanionPromoted=$promoted exit=$($proc.ExitCode)"
            Get-Content -LiteralPath $stdout | ForEach-Object { Report $_ }
            Get-Content -LiteralPath $stderr | Select-String 'Triton shared present:|Triton D3D12 (shared|companion) (open:|create |import )' |
                ForEach-Object { Report $_.Line }
            $overall = $overall -and $passed
        } finally {
            $proc.Dispose()
        }
    }
}
Report "WpfOverallPass=$overall"
Write-Host "Copy the entire $folder folder to /shared."
if (!$overall) { exit 1 }
