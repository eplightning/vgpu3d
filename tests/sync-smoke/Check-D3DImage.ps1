param([ValidateSet('shared','private','plain','software','d3d11')][string]$Mode = 'shared')

$ErrorActionPreference = 'Stop'
try {
    Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase,System.Xaml,System.Drawing
    $refs = @([Windows.Window].Assembly.Location, [Windows.Media.Visual].Assembly.Location,
        [Windows.DependencyObject].Assembly.Location, [System.Xaml.XamlReader].Assembly.Location,
        [Drawing.Bitmap].Assembly.Location)
    Add-Type -Path (Join-Path $PSScriptRoot 'Check-D3DImage.cs') -ReferencedAssemblies $refs
    if ($Mode -in 'plain','software') {
        if (![D3DImageSmoke]::RunPlain($Mode -eq 'software')) { throw 'The plain WPF window did not display green.' }
        Write-Host 'PASS: plain WPF window displayed green.'
        exit 0
    }
    $source = switch ($Mode) { 'd3d11' { 2 } 'shared' { 1 } default { 0 } }
    if (![D3DImageSmoke]::Run((Join-Path $PSScriptRoot 'CheckD3DImage.dll'), $source)) { throw 'The WPF window did not display all expected colors.' }
    Write-Host 'PASS: WPF D3DImage displayed all four frames.'
    exit 0
} catch {
    Write-Host "FAIL: $_"
    exit 1
}
