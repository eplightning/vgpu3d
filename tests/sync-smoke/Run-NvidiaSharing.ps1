$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ([Security.Principal.WindowsPrincipal]::new($identity).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run from your regular desktop.'
}
$version = '1.0.26335.2545'
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-nvshare-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
Write-Host "Results in $folder"
Write-Host 'Leave the WPF windows visible. The final shared-off case on each architecture is a negative control.'
$env:VGPU_D3D12_SHARE_CREATE_TRACE = '1'
& "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'Run-SharedTextureApps.ps1') -DefaultLateShare -ExpectedVersion $version -ResultsRoot $folder
$wpf = $LASTEXITCODE
Write-Host 'Running the shared texture matrix. Leave the test windows visible.'
& "$PSHOME\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'Run-SharedTextureAliases.ps1') -ExpectedVersion $version -ResultsRoot $folder
$matrix = $LASTEXITCODE
Remove-Item Env:VGPU_D3D12_SHARE_TEXTURE_PROBE,Env:VGPU_D3D12_LATE_SHARE,Env:VGPU_D3D11_SHARED_ORDER,Env:VK_DRIVER_FILES,Env:VK_ICD_FILENAMES -ErrorAction SilentlyContinue
$extra = 0
$checks = Join-Path $folder 'd3d11'
$null = New-Item -ItemType Directory -Path $checks
foreach ($arch in 'x64','x86') {
    $other = if ($arch -eq 'x86') { 'x64' } else { 'x86' }
    $peer = Join-Path $PSScriptRoot "$other\Check-SharedTextureSync.exe"
    foreach ($mode in 'alpha','keyed','keyed-copy','keyed-draw','keyed-dispatch','keyed-mixed','keyed-bgra','keyed-typeless','fence') {
        $name = "$arch-$mode"
        $stdout = Join-Path $checks "$name.stdout.txt"
        $stderr = Join-Path $checks "$name.stderr.txt"
        $image = if ($mode -eq 'alpha') { 'Check-SharedTextures.exe' } else { 'Check-SharedTextureSync.exe' }
        $opts = @{
            FilePath = Join-Path $PSScriptRoot "$arch\$image"
            WorkingDirectory = $checks
            PassThru = $true
            NoNewWindow = $true
            RedirectStandardOutput = $stdout
            RedirectStandardError = $stderr
        }
        if ($mode -ne 'alpha') { $opts.ArgumentList = '{0} - "{1}" -' -f $mode,$peer }
        $proc = Start-Process @opts
        try {
            $null = $proc.Handle
            if (!$proc.WaitForExit(20000)) { throw "$name timed out. Copy $folder" }
            $output = [string](Get-Content -LiteralPath $stdout -Raw)
            if ($mode -eq 'keyed-bgra' -and $proc.ExitCode -eq 77 -and $output -match 'SKIP: BGRA8 typed UAV unavailable') {
                "$name skipped=True reason=BGRA8-UAV-unavailable" | Tee-Object -FilePath (Join-Path $checks 'summary.txt') -Append
                continue
            }
            $passed = $proc.ExitCode -eq 0 -and $output -match 'PASS' -and $output -notmatch 'FAIL'
            if ($mode -eq 'alpha') { $passed = $passed -and $output -match 'Resolve private MSAA to shared A8' }
            $route = 'control'
            if ($mode -in 'keyed-dispatch','keyed-mixed','keyed-bgra','keyed-typeless') {
                $trace = [string](Get-Content -LiteralPath $stderr -Raw)
                $format = if ($mode -eq 'keyed-typeless') { 27 } elseif ($mode -eq 'keyed-bgra') { 87 } else { 28 }
                $expected = if ($mode -eq 'keyed-typeless') { 'companion' } else { 'nv14' }
                $route = 'missing'
                if ($trace -match "shared create 32x32 fmt=$format nv14=1 hr=0x00000000 bind=0xa8" -and
                    $trace -notmatch "shared shadow 32x32 fmt=$format ") {
                    $route = 'nv14'
                } elseif ($trace -match "shared shadow 32x32 fmt=$format ") {
                    $route = 'companion'
                }
                $passed = $passed -and $route -eq $expected -and $trace -notmatch 'unsupported NV14'
            }
            "$name pass=$passed exit=$($proc.ExitCode) route=$route" | Tee-Object -FilePath (Join-Path $checks 'summary.txt') -Append
            if (!$passed) { $extra++ }
        } finally { $proc.Dispose() }
    }
}
"WPF exit=$wpf matrix exit=$matrix extra failures=$extra" | Tee-Object -FilePath (Join-Path $folder 'results.txt')
Write-Host "Copy this entire folder to the share: $folder"
if ($wpf -ne 0 -or $matrix -ne 0 -or $extra -ne 0) { exit 1 }
