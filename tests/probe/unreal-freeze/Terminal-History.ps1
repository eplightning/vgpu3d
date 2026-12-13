param([string]$OutputFile = (Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) 'terminal-history.txt'))
$ErrorActionPreference = 'Stop'
$since = (Get-Date).AddDays(-2)
$filter = @{ LogName='Application'; Id=1000,1001,1002,1026; StartTime=$since }
$events = @(Get-WinEvent -FilterHashtable $filter -ErrorAction SilentlyContinue | Where-Object {
    $_.Message -match '(?i)\b(WindowsTerminal|OpenConsole|conhost|powershell|pwsh|dwm|cmd)\.exe\b'
})
$gpus = Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' }
& {
    "Checked $([DateTime]::UtcNow.ToString('o')) active=$($gpus.DriverVersion) events=$($events.Count)"
    foreach ($e in $events) {
        "$($e.TimeCreated.ToUniversalTime().ToString('o')) $($e.ProviderName) $($e.Id)"
        $e.Message
    }
    foreach ($dir in @("$env:LOCALAPPDATA\CrashDumps","$env:LOCALAPPDATA\Microsoft\Windows\WER\ReportArchive","$env:ProgramData\Microsoft\Windows\WER\ReportArchive","$env:ProgramData\Microsoft\Windows\WER\ReportQueue")) {
        Get-ChildItem -LiteralPath $dir -ErrorAction SilentlyContinue | Where-Object {
            $_.LastWriteTime -ge $since -and $_.Name -match '(?i)WindowsTerminal|OpenConsole|conhost\.exe|powershell\.exe'
        } | ForEach-Object { "$($_.LastWriteTimeUtc.ToString('o')) $($_.FullName)" }
    }
} | Set-Content -LiteralPath $OutputFile -Encoding UTF8
Write-Host "Saved $OutputFile"
