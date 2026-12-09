$ErrorActionPreference = 'Stop'
$desktop = [Environment]::GetFolderPath('DesktopDirectory')
$log = Join-Path $desktop ('vgpu-rgb10-blt-readback-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))

function Record([string]$Message) {
    Add-Content -LiteralPath $log -Value $Message -Encoding UTF8
    Write-Host $Message
}

$versions = Get-CimInstance Win32_PnPSignedDriver -Filter "DeviceClass = 'DISPLAY'" |
    Where-Object { $_.DeviceID -like 'PCI\VEN_1AF4&DEV_1050*' } |
    Select-Object -ExpandProperty DriverVersion
Record "DriverVersion=$($versions -join ',')"

$failed = 0
foreach ($arch in 'x64','x86') {
    $exe = Join-Path $PSScriptRoot "Check-BltReadbackExport-$arch.exe"
    foreach ($size in '1080p','4k') {
        Record ''
        Record "$arch $size"
        & $exe "--bar-$size" | ForEach-Object { Record $_ }
        $exitCode = $LASTEXITCODE
        Record "ExitCode=$exitCode"
        if ($exitCode -ne 0) { ++$failed }
    }
}
Record "FailedCases=$failed"
Write-Host "Copy this output file to /shared when finished: $log"
if ($failed) { exit 1 }
