#Requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'
$dir = Join-Path $env:ProgramData 'VgpuDwmDumps'
$cdb = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Debuggers\x64\cdb.exe'
if (!(Test-Path $cdb)) { $cdb = (Get-Command cdb.exe -ErrorAction Stop).Source }
foreach ($dump in Get-ChildItem -LiteralPath $dir -Filter '*.dmp') {
    $log = Join-Path ([Environment]::GetFolderPath('Desktop')) ($dump.Name + '.txt')
    & $cdb -z $dump.FullName -logo $log -y "srv*$env:LOCALAPPDATA\VgpuSymbols*https://msdl.microsoft.com/download/symbols" -c '.exr -1; .ecxr; kv; !analyze -v; q'
    Write-Host "Stack saved to $log"
}
