$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Start this launcher from a regular desktop session. It will prompt to elevate the recorder.'
}
$recorder = Join-Path $PSScriptRoot 'Capture-UnrealFreeze.ps1'
$ready = Join-Path $env:TEMP ('vgpu-elemental-' + [Guid]::NewGuid().ToString('N') + '.ready')
$arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Seconds 75 -PresentRoute -ReadyFile "{1}"' -f
    $recorder,$ready
$worker = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $arguments `
    -Verb RunAs -WindowStyle Hidden -PassThru

function Record([string]$File, [string]$Message) {
    Add-Content -LiteralPath (Join-Path $folder $File) -Value "$([DateTime]::UtcNow.ToString('o')) $Message" -Encoding UTF8
}

function Test-FlipColors {
    $exe = Join-Path $PSScriptRoot 'tearcheck12.exe'
    $env:VGPU_TEARCHECK_BUFFER_SIZE = '1600x900'
    Remove-Item Env:VGPU_TEARCHECK_NO_CAPTURE -ErrorAction SilentlyContinue
    foreach ($depth in 8,10) {
        $stdout = Join-Path $folder "flip-$depth.stdout.txt"
        $stderr = Join-Path $folder "flip-$depth.stderr.txt"
        Write-Host "Checking $depth-bit flip. Leave its window visible."
        Record 'summary.txt' "Starting $depth-bit flip"
        $probe = Start-Process -FilePath $exe -ArgumentList "4 1 0 3 0 0 $depth" -WorkingDirectory $folder `
            -PassThru -NoNewWindow -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        try {
            $null = $probe.Handle
            if (!$probe.WaitForExit(8000)) {
                Record 'summary.txt' "$depth-bit flip timed out, stopping probe"
                try { $probe.Kill() } catch [InvalidOperationException] {}
                $null = $probe.WaitForExit(2000)
                throw 'The color probe timed out. Return this capture.'
            }
            $out = [string](Get-Content -LiteralPath $stdout -Raw)
            $colors = [regex]::Match($out, 'Visible colors: red=(\d+) blue=(\d+) format=(\d+)')
            $visible = $colors.Success -and [int]$colors.Groups[1].Value -gt 0 -and [int]$colors.Groups[2].Value -gt 0
            Record 'summary.txt' "$depth-bit flip exit=$($probe.ExitCode) bothColors=$visible $($colors.Value)"
        } finally {
            $probe.Dispose()
        }
    }
    Remove-Item Env:VGPU_TEARCHECK_BUFFER_SIZE -ErrorAction SilentlyContinue
}

try {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath $ready) -and !$worker.HasExited -and $clock.Elapsed.TotalSeconds -lt 15) {
        Start-Sleep -Milliseconds 100
    }
    if (!(Test-Path -LiteralPath $ready)) { throw 'The elevated recorder did not arm.' }
    $folder = (Get-Content -LiteralPath $ready -Raw).Trim()
    Test-FlipColors
    Record 'summary.txt' 'Benchmark launch requested after the color probes'
    Write-Host 'Launch the same DX12 & NO VSYNC benchmark now. The recording stops automatically.'
    Write-Host "Copy the full $folder folder back to /shared once the recording ends."
    $null = $worker.WaitForExit(80000)
} finally {
    Remove-Item -LiteralPath $ready -ErrorAction SilentlyContinue
    $worker.Dispose()
}
