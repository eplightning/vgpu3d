$ErrorActionPreference = 'Stop'
$folder = Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-resolve-history-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
$null = New-Item -ItemType Directory -Path $folder
$summary = Join-Path $folder 'summary.txt'

function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}

$powerShell = Join-Path $PSHOME 'powershell.exe'
$version = '1.0.26335.2484'
$boundary = Join-Path $PSScriptRoot 'Run-KeyedBoundary.ps1'
$interop = Join-Path $PSScriptRoot 'Run-ExplicitFenceInterop.ps1'
$env:VGPU_D3D11_RESOLVE_ORDER = '0'
Report "Results in $folder"
& $powerShell -NoProfile -ExecutionPolicy Bypass -File $boundary -TraceOnly -ResolveSurvey -ResolveHistory -ResolveDriverVersion $version -HandoffDirectory (Join-Path $folder 'keyed')
Report "KeyedSurveyExit=$LASTEXITCODE"

& $powerShell -NoProfile -ExecutionPolicy Bypass -File $interop -PrivateImport -BoundaryOnly -DriverVersion $version -ResultDirectory (Join-Path $folder 'explicit')
Report "ExplicitSuiteExit=$LASTEXITCODE"

& $powerShell -NoProfile -ExecutionPolicy Bypass -File $interop -PrivateImport -CompareKeyedRelay -KeyedScaling -HistoryScaling -DriverVersion $version -ResultDirectory (Join-Path $folder 'scaling')
Report "ScalingExit=$LASTEXITCODE"

$env:VGPU_D3D11_RESOLVE_HISTORY = '1'
$env:VGPU_D3D11_EXPLICIT_FENCE = '1'
$env:VGPU_D3D11_SHARED_ORDER = '1'
$env:VGPU_TEARCHECK_COUNTS_ONLY = '1'
foreach ($name in 'VGPU_TEARCHECK_NO_CAPTURE','VGPU_TEARCHECK_BUFFER_SIZE','VGPU_TEARCHECK_FLUSHES','VGPU_TEARCHECK_IDLE_SHARED') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
Report 'Keep the flip test window visible until it finishes.'
$exe = Join-Path $PSScriptRoot 'x64\tearcheck.exe'
$out = Join-Path $folder 'flip.out.txt'
$err = Join-Path $folder 'flip.err.txt'
$launch = @{
    FilePath = $exe
    ArgumentList = '45 1 1 3 0 0'
    NoNewWindow = $true
    RedirectStandardOutput = $out
    RedirectStandardError = $err
    WorkingDirectory = $folder
    PassThru = $true
}
$flip = Start-Process @launch
try {
    $null = $flip.Handle
    if ($flip.WaitForExit(60000)) {
        Report "FlipExit=$($flip.ExitCode)"
        $capture = Select-String -LiteralPath $out -Pattern 'mixed-frame captures:'
        if ($capture) { Report $capture.Line }
    } else {
        $flip.Kill()
        Report 'FlipExit=timeout'
    }
} finally {
    $flip.Dispose()
}
Report "Copy the entire $folder folder to /shared."
