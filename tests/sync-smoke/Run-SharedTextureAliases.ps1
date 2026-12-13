param([switch]$Producer11Only, [string]$ExpectedVersion, [string]$ResultsRoot)

$ErrorActionPreference = 'Stop'
$version = if ($Producer11Only) { '1.0.26335.2499' } else { '1.0.26335.2495' }
if ($ExpectedVersion) { $version = $ExpectedVersion }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.DriverVersion -eq $version -and
    $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $version." }

$desktop = [Environment]::GetFolderPath('Desktop')
if ($ResultsRoot) { $desktop = $ResultsRoot }
$folder = Join-Path $desktop ('vgpu-shared-texture-matrix-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES',
    'VGPU_D3D12_SCHEDULER_WAIT','VGPU_D3D12_DRAIN_FENCE_RELAY','VGPU_D3D12_SHARE_TEXTURE_PROBE','VGPU_D3D12_LATE_SHARE') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}

function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Value $Line -Encoding UTF8
}

function Test-Shared([string]$Name, [string]$Image, [string]$ArgLine, [string]$PassPattern, [switch]$RequireAlias) {
    $stdout = Join-Path $folder "$Name.stdout.txt"
    $stderr = Join-Path $folder "$Name.stderr.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot $Image
        ArgumentList = $ArgLine
        WorkingDirectory = $folder
        PassThru = $true
        NoNewWindow = $true
        RedirectStandardOutput = $stdout
        RedirectStandardError = $stderr
    }
    $proc = Start-Process @options
    try {
        $null = $proc.Handle
        if (!$proc.WaitForExit(20000)) { throw "$Name timed out. PID $($proc.Id) remains available for capture." }
        $exitCode = $proc.ExitCode
        $out = [string](Get-Content -LiteralPath $stdout -Raw)
        $err = [string](Get-Content -LiteralPath $stderr -Raw)
        $usedAlias = $err -match 'Triton D3D12 shared open: aliased resource \d+x\d+ fmt=\d+ pitch=\d+'
        $passed = $exitCode -eq 0 -and $out -match $PassPattern -and (!$RequireAlias -or $usedAlias)
        # The D3D9 device also creates a 32x32 BGRX swapchain. Match the
        # RGBA test texture separately even when both appear in one log.
        $route = 'unobserved'
        if ($Image -like '*Check-D3D9On12Shared.exe') {
            $extent = '32x32'
            $format = '28'
        } elseif ($Image -like '*Check-D3D12TextureOpen.exe') {
            $extent = '37x37'
            $format = ($ArgLine -split '\s+')[3]
        } else {
            $extent = $null
            $route = 'control'
        }
        if ($extent) {
            $create = "Triton D3D1[12] shared create $extent fmt=$format nv14="
            $import = "Triton D3D12 shared import $extent layout="
            $tiled = $err -match "${create}1 hr=0x00000000|${import}0x56474e14 pitch=\d+ hr=0x00000000"
            $linear = $err -match "${create}0 hr=0x00000000|${import}0x56474c31 pitch=\d+ hr=0x00000000"
            if ($tiled -and $linear) { $route = 'conflict'; $passed = $false }
            elseif ($tiled) { $route = 'nv14' }
            elseif ($linear) { $route = 'linear' }
        }
        if ($ExpectedVersion -eq '1.0.26335.2543' -and $extent -and $route -ne 'nv14') {
            $script:unconfirmed += 1
        }
        Report "$Name route=$route pass=$passed exit=$exitCode usedAlias=$usedAlias"
        Get-Content -LiteralPath $stdout,$stderr | Select-String 'FAIL|PASS|shared open|shared create|shared import|MapHeap|0x[8c][0-9a-f]{7}' |
            ForEach-Object { Report $_.Line }
        return $passed
    } finally {
        $proc.Dispose()
    }
}

$unconfirmed = 0
$overall = $true
try {
    foreach ($arch in 'x86','x64') {
        Remove-Item Env:VGPU_D3D12_SHARE_TEXTURE_PROBE -ErrorAction SilentlyContinue
        $ok = Test-Shared "$arch-stock-blt" "$arch\d3d9test.exe" '--on12' '(?m)^\[PASS\] presented'
        $overall = $overall -and $ok
        if (!$Producer11Only) { $env:VGPU_D3D12_SHARE_TEXTURE_PROBE = '1' }
        $other = if ($arch -eq 'x86') { 'x64' } else { 'x86' }
        $ntProbe = "$arch\Check-D3D12TextureOpen.exe"
        $legacyProbe = "$arch\Check-D3D9On12Shared.exe"
        $legacyPattern = '(?m)^PASS D3D11 to D3D9On12'
        $crossPattern = '(?m)^PASS cross-process D3D9On12'
        $ntPattern = '(?m)^PASS shared NT'
        $peerNt = Join-Path $PSScriptRoot "$other\Check-D3D12TextureOpen.exe"
        $sameNt = Join-Path $PSScriptRoot $ntProbe
        $peerLegacy = Join-Path $PSScriptRoot "$other\Check-D3D9On12Shared.exe"
        if ($Producer11Only) {
            $ok = Test-Shared "$arch-11-owned-to-9-local" $legacyProbe '--d3d11-owned' $legacyPattern -RequireAlias
            $overall = $overall -and $ok
            foreach ($peer in $arch,$other) {
                $exe = Join-Path $PSScriptRoot "$peer\Check-D3D9On12Shared.exe"
                $ok = Test-Shared "$arch-11-owned-to-9-cross-$peer" $legacyProbe "--d3d11-owned `"$exe`"" $legacyPattern -RequireAlias
                $overall = $overall -and $ok
            }
            foreach ($case in @('11 12 cpu 28','11 12 fence 28','11 11on12 keyed 28',
                                 '11 12 cpu 87','11 12 cpu 88')) {
                $name = $case.Replace(' ', '-')
                $ok = Test-Shared "$arch-$name-local" $ntProbe $case $ntPattern -RequireAlias
                $overall = $overall -and $ok
                $ok = Test-Shared "$arch-$name-cross-$arch" $ntProbe "$case `"$sameNt`"" $ntPattern -RequireAlias
                $overall = $overall -and $ok
                $ok = Test-Shared "$arch-$name-cross-$other" $ntProbe "$case `"$peerNt`"" $ntPattern -RequireAlias
                $overall = $overall -and $ok
            }
            continue
        }
        $ok = Test-Shared "$arch-11-writes-9-owned" $legacyProbe '--d3d11' $legacyPattern
        $overall = $overall -and $ok
        $ok = Test-Shared "$arch-11-owned-to-9" $legacyProbe '--d3d11-owned' $legacyPattern -RequireAlias
        $overall = $overall -and $ok
        $ok = Test-Shared "$arch-9-to-11" $legacyProbe '--to-d3d11' '(?m)^PASS D3D9On12 to D3D11'
        $overall = $overall -and $ok
        $ok = Test-Shared "$arch-9-cross-same-arch" $legacyProbe '--cross-process' $crossPattern -RequireAlias
        $overall = $overall -and $ok
        $ok = Test-Shared "$arch-9-cross-$other" $legacyProbe "--cross-process `"$peerLegacy`"" $crossPattern -RequireAlias
        $overall = $overall -and $ok

        foreach ($producer in '11','12') {
            foreach ($consumer in '11','12') {
                foreach ($sync in 'cpu','fence') {
                    $prefix = "$arch-$producer-to-$consumer-$sync"
                    $alias = $consumer -eq '12'
                    $ok = Test-Shared "$prefix-local" $ntProbe "$producer $consumer $sync 28" $ntPattern -RequireAlias:$alias
                    $overall = $overall -and $ok
                    $ok = Test-Shared "$prefix-cross-$arch" $ntProbe "$producer $consumer $sync 28 `"$sameNt`"" $ntPattern -RequireAlias:$alias
                    $overall = $overall -and $ok
                    $ok = Test-Shared "$prefix-cross-$other" $ntProbe "$producer $consumer $sync 28 `"$peerNt`"" $ntPattern -RequireAlias:$alias
                    $overall = $overall -and $ok
                }
            }
        }

        foreach ($case in @('11 12 cpu 87', '12 11 cpu 87', '11 12 cpu 88', '12 12 cpu 88',
                             '11 11 keyed 28', '11 11on12 keyed 28')) {
            $name = $case.Replace(' ', '-')
            $alias = ($case.Split(' ')[1] -in '12','11on12')
            $ok = Test-Shared "$arch-$name-cross-$other" $ntProbe "$case `"$peerNt`"" $ntPattern -RequireAlias:$alias
            $overall = $overall -and $ok
        }
    }
} catch {
    Report "Stopped: $_"
    $overall = $false
}
if ($ExpectedVersion -eq '1.0.26335.2543') { Report "NV14MissingOrUnobserved=$unconfirmed" }
Report "OverallPass=$overall"
Write-Host "Copy the entire $folder folder to /shared."
if (!$overall) { exit 1 }
