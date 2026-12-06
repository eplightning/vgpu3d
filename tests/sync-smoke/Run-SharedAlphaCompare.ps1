$ErrorActionPreference = 'Stop'

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run from a regular Windows prompt. The Vulkan loader ignores driver-manifest overrides in elevated processes.'
}

$desktop = [Environment]::GetFolderPath('Desktop')
$folder = Join-Path $desktop ('vgpu-shared-alpha-compare-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
New-Item -ItemType Directory -Path $folder | Out-Null
$summary = Join-Path $folder 'summary.txt'
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter -or $adapter.DriverVersion -notin '1.0.26335.2418','1.0.26335.2419') {
    throw 'Expected a healthy VirtIO GPU with driver .2418 or .2419.'
}
"InstalledDriver=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8

function Run-Check($exe, $name, $arguments) {
    $stdout = Join-Path $folder "$name.out.txt"
    $stderr = Join-Path $folder "$name.err.txt"
    $options = @{
        FilePath = Join-Path $PSScriptRoot $exe
        WorkingDirectory = $folder
        PassThru = $true
        RedirectStandardOutput = $stdout
        RedirectStandardError = $stderr
    }
    if ($arguments) { $options.ArgumentList = $arguments }
    $process = Start-Process @options
    $null = $process.Handle
    if (!$process.WaitForExit(15000)) {
        if (!$process.HasExited) { $process.Kill() }
        $null = $process.WaitForExit(1000)
        throw "$name timed out."
    }

    $output = @(Get-Content -LiteralPath $stdout)
    "$name exit=$($process.ExitCode)" | Tee-Object -FilePath $summary -Append | Write-Host
    $output | Tee-Object -FilePath $summary -Append | Write-Host
    [pscustomobject]@{ ExitCode = $process.ExitCode; Output = $output }
}

Remove-Item Env:VN_PERF, Env:VK_LOADER_DRIVERS_SELECT, Env:VK_LOADER_DRIVERS_DISABLE -ErrorAction SilentlyContinue
$checks = @{}
$run = 0
foreach ($version in '2418','2419','2419','2418') {
    $run++
    $dll = (Get-Item -LiteralPath (Join-Path $PSScriptRoot "venus-$version.dll")).FullName
    $manifest = Join-Path $PSScriptRoot "venus-$version.json"
    $env:VK_DRIVER_FILES = $manifest
    $env:VK_ICD_FILENAMES = $manifest
    $detail = Run-Check 'Check-SharedAlpha.exe' "$run-$version-stages" ('"{0}"' -f $dll)
    if ($detail.ExitCode -notin 0,1 -or !($detail.Output -like 'Loaded Venus:*')) {
        throw "Could not verify the $version Venus DLL. See $summary."
    }
    if (@($detail.Output -like 'Import timing:*').Count -ne 2) {
        throw "Missing $version legacy or NT import timings. See $summary."
    }
    if ($run -le 2) {
        $original = Run-Check 'Check-SharedTextures.exe' "$version-original" $null
        if ($original.ExitCode -notin 0,1 -or !($original.Output -match '^(PASS|FAIL) BGRA')) {
            throw "The original fixture failed before reaching shared-texture readback. See $summary."
        }
        $checks[$version] = @($detail.Output | Where-Object {
            $_ -notlike 'Loaded Venus:*' -and $_ -notlike 'Import timing:*'
        }) + $original.Output
    }
}
$newline = [Environment]::NewLine
$unchanged = ($checks['2418'] -join $newline) -ceq ($checks['2419'] -join $newline)
"SameResults=$unchanged" | Tee-Object -FilePath $summary -Append

$manifest = Join-Path $PSScriptRoot 'venus-2419.json'
$env:VK_DRIVER_FILES = $manifest
$env:VK_ICD_FILENAMES = $manifest
$venus = (Get-Item -LiteralPath (Join-Path $PSScriptRoot 'venus-2419.dll')).FullName
foreach ($variant in 'baseline','fixed') {
    $dll = (Get-Item -LiteralPath (Join-Path $PSScriptRoot "$variant\dxvk_d3d11.dll")).FullName
    $check = Run-Check 'Check-SharedTextures.exe' "dxvk-$variant" ('"{0}" "{1}"' -f $dll, $venus)
    if ($check.ExitCode -notin 0,1 -or !($check.Output -like 'Loaded Venus:*') -or
            !($check.Output -match '^(PASS|FAIL) BGRA')) {
        throw "The $variant DXVK fixture failed before reaching shared-texture readback. See $summary."
    }
}
"FixedDxvkExitCode=$($check.ExitCode)" | Tee-Object -FilePath $summary -Append
Write-Host "Summary: $summary"
if (!$unchanged -or $check.ExitCode -ne 0) { exit 1 }
