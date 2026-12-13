$desktop = [Environment]::GetFolderPath('Desktop')
$failure = Join-Path $desktop 'vgpu-restart-error.txt'
$last = Get-ChildItem -LiteralPath $desktop -Directory -Filter 'vgpu-restart-waits-20*' | Sort-Object Name -Descending | Select-Object -First 1
if (Test-Path $failure) {
    Write-Host "Error file from $((Get-Item $failure).LastWriteTime)"
    Get-Content $failure
}
if (!$last) { Write-Host "No capture folder found in $desktop"; return }
Write-Host $last.FullName
foreach ($file in 'summary.txt','observer-errors.txt','events.log','pnp-events.log','kernel.log','pnp.txt','pnp-error.txt') {
    $path = Join-Path $last.FullName $file
    if ((Test-Path $path) -and (Get-Item $path).Length) { Write-Host $file; Get-Content $path -Tail 12 }
}
Get-ChildItem $last.FullName -Filter '*.etl' | Format-Table Name,Length,LastWriteTime
