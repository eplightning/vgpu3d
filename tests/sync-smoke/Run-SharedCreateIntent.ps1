$ErrorActionPreference = 'Stop'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq '1.0.26335.2497' -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw 'Expected a healthy VirtIO GPU adapter on 1.0.26335.2497.' }

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-shared-create-intent-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES',
    'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY','VGPU_D3D12_SHARE_TEXTURE_PROBE') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}

function Report([string]$line) {
    Write-Host $line
    Add-Content -LiteralPath $summary -Value $line -Encoding UTF8
}

function Run-Case([string]$name, [string]$image, [string]$arguments) {
    $stdout = Join-Path $folder "$name.stdout.txt"
    $stderr = Join-Path $folder "$name.stderr.txt"
    Report "Running $name"
    $proc = Start-Process -FilePath (Join-Path $PSScriptRoot $image) -ArgumentList $arguments `
        -WorkingDirectory $folder -PassThru -NoNewWindow -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    try {
        $null = $proc.Handle
        if (!$proc.WaitForExit(30000)) {
            Report "$name timed out. PID $($proc.Id) remains available."
            return
        }
        $err = [string](Get-Content -LiteralPath $stderr -Raw)
        $create = @([regex]::Matches($err, 'Triton share create: [^\r\n]*'))
        $direct = @($create | Where-Object Value -Match '\bshared=1\b').Count
        $companion = @($create | Where-Object Value -Match '\bcompanion=1\b').Count
        $bgra = $err -match 'Triton shared present: .*fmt=87\b'
        $shadow = $err -match 'Triton shared present: path=direct-shadow .*fmt=87\b'
        Report "$name exit=$($proc.ExitCode) TextureCreates=$($create.Count) DirectShared=$direct Companions=$companion BGRAPresent=$bgra BGRAShadow=$shadow"
        Get-Content -LiteralPath $stdout,$stderr |
            Select-String 'PASS|FAIL|Triton share (create|allocate)|Triton shared present:|Producer exited|Unsupported mipped' |
            ForEach-Object { Add-Content -LiteralPath $summary -Value $_.Line -Encoding UTF8 }
    } finally {
        $proc.Dispose()
    }
}

foreach ($arch in 'x86','x64') {
    $nt = "$arch\Check-D3D12TextureOpen.exe"
    $d9 = "$arch\Check-D3D9On12Shared.exe"
    $present = "$arch\d3d9test.exe"
    $other = if ($arch -eq 'x86') { 'x64' } else { 'x86' }
    $peer = Join-Path $PSScriptRoot "$other\Check-D3D12TextureOpen.exe"

    Remove-Item Env:VGPU_D3D12_SHARE_TEXTURE_PROBE -ErrorAction SilentlyContinue
    $env:VGPU_D3D12_SHARE_CREATE_TRACE = '1'
    Run-Case "$arch-private-stock" $nt '--trace-shape private'
    Run-Case "$arch-swapchain-stock" $present '--on12'

    $env:VGPU_D3D12_SHARE_TEXTURE_PROBE = '1'
    Run-Case "$arch-lifetime-from-$other" $nt "--lifetime `"$peer`""
    Run-Case "$arch-mipped-shared" $nt '--trace-shape mipped'
    Run-Case "$arch-bgra-present" $present '--on12 --bgra'

    $env:VGPU_D3D12_SHARE_CREATE_TRACE = '2'
    Run-Case "$arch-private" $nt '--trace-shape private'
    Run-Case "$arch-d3d12-shared" $nt '--trace-shape shared'
    Run-Case "$arch-d3d9-legacy" $d9 '--cross-process'
    Run-Case "$arch-d3d11on12-keyed" $nt '--trace-shape on12'
    Run-Case "$arch-swapchain-experiment" $present '--on12'
}
Write-Host "Copy the entire $folder folder to /shared."
