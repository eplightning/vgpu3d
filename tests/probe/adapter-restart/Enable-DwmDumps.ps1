#Requires -RunAsAdministrator
param([switch]$Restore)
$ErrorActionPreference = 'Stop'
$key = 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\dwm.exe'
$dir = Join-Path $env:ProgramData 'VgpuDwmDumps'
$backup = Join-Path $env:ProgramData 'VgpuDwmDumps.previous.xml'
if ($Restore) {
    $state = Import-Clixml -LiteralPath $backup
    foreach ($entry in $state) {
        if ($entry.Kind) {
            New-ItemProperty -Path $key -Name $entry.Name -Value $entry.Value -PropertyType $entry.Kind -Force | Out-Null
        } else {
            Remove-ItemProperty -Path $key -Name $entry.Name -ErrorAction SilentlyContinue
        }
    }
    Remove-Item -LiteralPath $backup
    Write-Host 'Previous dump settings restored. Existing dumps are retained.'
    return
}
New-Item -ItemType Directory -Force -Path $dir | Out-Null
& icacls.exe $dir /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-90-0:(OI)(CI)M'
if ($LASTEXITCODE) { throw 'Could not grant DWM access to the dump folder.' }
if (!(Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
if (!(Test-Path $backup)) {
    $reg = Get-Item $key
    $state = foreach ($name in 'DumpType','DumpCount','DumpFolder') {
        $kind = if ($reg.GetValueNames() -contains $name) { $reg.GetValueKind($name).ToString() }
        [pscustomobject]@{Name=$name;Kind=$kind;Value=$reg.GetValue($name,$null,'DoNotExpandEnvironmentNames')}
    }
    $state | Export-Clixml -LiteralPath $backup
}
New-ItemProperty -Path $key -Name DumpFolder -Value $dir -PropertyType ExpandString -Force | Out-Null
New-ItemProperty -Path $key -Name DumpType -Value 2 -PropertyType DWord -Force | Out-Null
New-ItemProperty -Path $key -Name DumpCount -Value 2 -PropertyType DWord -Force | Out-Null
Get-ItemProperty $key | Select-Object DumpFolder,DumpType,DumpCount
