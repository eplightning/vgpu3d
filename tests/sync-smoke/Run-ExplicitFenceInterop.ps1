param([switch]$RestartAdapter, [switch]$D3D12Recovery, [switch]$CheckPrivateRelay, [switch]$Readiness, [switch]$PrivateImport, [switch]$CheckDefault, [switch]$CheckDefaultHistory, [switch]$CompareOptIn, [switch]$CheckBindings, [switch]$SeparateWait, [switch]$CompareKeyedRelay, [switch]$KeyedScaling, [switch]$BoundaryOnly, [switch]$HistoryScaling, [string]$ResultDirectory, [string]$DriverVersion = "1.0.26335.2468")

$ErrorActionPreference = 'Stop'
if ($CheckDefaultHistory) { $CheckDefault = $true }
$adapter = Get-CimInstance Win32_VideoController | Where-Object {
    $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' -and
    $_.DriverVersion -eq $DriverVersion -and $_.ConfigManagerErrorCode -eq 0
} | Select-Object -First 1
if (!$adapter) { throw "Expected a healthy VirtIO GPU adapter on $DriverVersion." }

$started = Get-Date
$folder = if ($ResultDirectory) { $ResultDirectory } else {
    Join-Path ([Environment]::GetFolderPath('Desktop')) ('vgpu-explicit-fence-{0:yyyyMMdd-HHmmss-fff}' -f (Get-Date))
}
$null = New-Item -ItemType Directory -Path $folder -Force
$summary = Join-Path $folder 'summary.txt'
"DriverVersion=$($adapter.DriverVersion)" | Set-Content -LiteralPath $summary -Encoding UTF8
foreach ($name in 'VK_DRIVER_FILES','VK_ICD_FILENAMES','VK_ADD_DRIVER_FILES') {
    Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
}
if ($CheckDefault) {
    foreach ($name in 'VGPU_D3D11_EXPLICIT_FENCE','VGPU_D3D11_SHARED_ORDER','VGPU_D3D11_RESOLVE_HISTORY',
        'VGPU_D3D11_RESOLVE_ORDER','VGPU_D3D11_SHARED_BINDINGS','VGPU_D3D11_SEPARATE_WAIT_CONTEXT') {
        Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
    }
} else {
    $env:VGPU_D3D11_EXPLICIT_FENCE = '1'
}
if ($PrivateImport) {
    Remove-Item Env:VN_VGPU_TEST_D3D12_FENCE_IMPORT, Env:VN_VGPU_TEST_D3D12_FENCE_EXPORT -ErrorAction SilentlyContinue
} else {
    $env:VN_VGPU_TEST_D3D12_FENCE_IMPORT = '1'
}
$env:VN_VGPU_TEST_D3D12_FENCE_TRACE = '1'
$env:VN_DEBUG = 'result'
$env:MESA_LOG = 'file'
$env:MESA_LOG_LEVEL = 'debug'
$env:DXVK_LOG_LEVEL = 'warn'

function Report([string]$Line) {
    Write-Host $Line
    Add-Content -LiteralPath $summary -Encoding UTF8 -Value $Line
}

function Start-Case([string]$Exe, [string]$Arguments, [string]$Name) {
    $out = Join-Path $folder "$Name.out.txt"
    $err = Join-Path $folder "$Name.err.txt"
    $env:DXVK_LOG_PATH = Join-Path $folder "$Name.dxvk"
    $null = New-Item -ItemType Directory -Path $env:DXVK_LOG_PATH
    Start-Process -FilePath $Exe -ArgumentList $Arguments -NoNewWindow -PassThru `
        -WorkingDirectory $folder -RedirectStandardOutput $out -RedirectStandardError $err
}

function Run-Case([string]$Exe, [string]$Arguments, [string]$Name, [int]$TokenCount, [switch]$Keyed, [switch]$LegacyKeyed, [switch]$HistoryKeyed, [int]$ExpectedAcquire = $TokenCount, [int]$ExpectedHistoryEdges = 1) {
    $out = Join-Path $folder "$Name.out.txt"
    $err = Join-Path $folder "$Name.err.txt"
    $process = Start-Case $Exe $Arguments $Name
    try {
        $null = $process.Handle
        if ($process.WaitForExit(25000)) {
            $exitCode = $process.ExitCode
        } else {
            & taskkill.exe /PID $process.Id /T /F 2>&1 | Out-File (Join-Path $folder "$Name.timeout.txt")
            $null = $process.WaitForExit(2000)
            $exitCode = -1
        }
    } finally {
        $process.Dispose()
    }
    $diagnostics = Get-Content -LiteralPath $err -Raw
    $tokens = $relays = $published = $private = 0
    if (![string]::IsNullOrEmpty($diagnostics)) {
        $tokens = [regex]::Matches($diagnostics, 'Triton explicit fence: forwarded acquire token').Count
        $relays = [regex]::Matches($diagnostics, 'Triton explicit fence: flush relay queued').Count
        $published = [regex]::Matches($diagnostics, 'Triton explicit fence: inner completion published').Count
        $private = [regex]::Matches($diagnostics, 'Triton explicit fence: private Venus import initialized').Count
    }
    $pass = ($exitCode -eq 0 -and ($Keyed -or $tokens -eq $ExpectedAcquire) -and
        $relays -eq $TokenCount -and $published -eq $TokenCount)
    $separate = 0
    if (![string]::IsNullOrEmpty($diagnostics)) {
        $separate = [regex]::Matches($diagnostics, 'Triton explicit fence: resource-less wait queued on separate context').Count
    }
    if ($PrivateImport) {
        $importOk = if ($SeparateWait -and $TokenCount) { $private -ge $TokenCount } else { $private -eq $TokenCount }
        $pass = $pass -and $importOk
    }
    $keyedOuter = $keyedRelay = 0
    if ($LegacyKeyed -and $diagnostics) {
        $keyedOuter = [regex]::Matches($diagnostics, 'Triton shared order: outer wait passed').Count
        $keyedRelay = [regex]::Matches($diagnostics, 'Triton shared order: inner marker relayed').Count
    }
    if ($LegacyKeyed) {
        $pass = $exitCode -eq 0 -and $keyedOuter -ge $TokenCount -and $keyedRelay -ge $TokenCount
        $pass = $pass -and $tokens -eq $ExpectedAcquire
    }
    $inbound = $resolve = 0
    if ($HistoryKeyed) {
        if ($diagnostics) {
            $inbound = [regex]::Matches($diagnostics, 'Triton shared history: inbound resource=').Count
            $resolve = [regex]::Matches($diagnostics, 'Triton fence DDI: resolve resource=').Count
        }
        $pass = $exitCode -eq 0 -and $tokens -eq $ExpectedAcquire -and $relays -eq $TokenCount -and $private -eq $TokenCount -and
            $inbound -eq $ExpectedHistoryEdges -and $resolve -eq $ExpectedHistoryEdges -and
            $diagnostics -notmatch 'Triton shared order: outer wait passed|Triton shared order: inner marker relayed'
    }
    $privatePublications = 0
    if ($CheckPrivateRelay -and $diagnostics) {
        $privatePublications = [regex]::Matches($diagnostics, 'Triton explicit fence: inner completion published from private device').Count
    }
    if ($CheckPrivateRelay) { $pass = $pass -and $privatePublications -eq $TokenCount }
    $line = "$Name Pass=$pass ExitCode=$exitCode Acquire=$tokens FlushRelay=$relays Published=$published Expected=$TokenCount PrivateImport=$private SeparateWait=$separate"
    if ($CheckPrivateRelay) { $line += " PrivatePublications=$privatePublications" }
    if ($LegacyKeyed) { $line += " KeyedOuter=$keyedOuter KeyedRelay=$keyedRelay" }
    if ($HistoryKeyed) { $line += " HistoryInbound=$inbound Resolve=$resolve" }
    Report $line
    Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
    if ($exitCode -eq -1 -or (Select-String -LiteralPath $out -Quiet -Pattern 'Consumer did not exit|Waiting for consumer returned 258')) {
        Get-WinEvent -FilterHashtable @{
            LogName = 'System'
            ProviderName = 'Display','Microsoft-Windows-DxgKrnl'
            StartTime = $started
        } -ErrorAction SilentlyContinue |
            Select-Object TimeCreated, ProviderName, Id, Message |
            Format-List | Out-File (Join-Path $folder 'display-events.txt')
        throw "A workload stalled. Remaining checks skipped. Copy the entire $folder folder to /shared."
    }
    return $pass
}

function Run-Round([string]$Round) {
    $ok = $true
    foreach ($producer in 'x64','x86') {
        $consumer = if ($producer -eq 'x64') { 'x86' } else { 'x64' }
        $texture = Join-Path $PSScriptRoot "$producer\Check-SharedTextureSync-$producer.exe"
        $texturePeer = Join-Path $PSScriptRoot "$consumer\Check-SharedTextureSync-$consumer.exe"
        $exe = Join-Path $PSScriptRoot "$producer\Check-ExplicitFence-$producer.exe"
        $peer = Join-Path $PSScriptRoot "$consumer\Check-ExplicitFence-$consumer.exe"
        foreach ($pair in '11 11','11 12','12 11') {
            $count = if ($pair -eq '11 11') { 2 } else { 1 }
            $pass = Run-Case $exe ('{0} "{1}"' -f $pair,$peer) "$Round-$producer-to-$consumer-held-$($pair.Replace(' ','-'))" $count
            $ok = $ok -and $pass
        }
        $pass = Run-Case $texture ('fence - "{0}" -' -f $texturePeer) "$Round-$producer-to-$consumer-shared-pixels" 2
        $ok = $ok -and $pass
    }
    return $ok
}

function Test-HeldWait([switch]$ExitWhileHeld) {
    $active = @()
    $d3d12 = @()
    $restart = $null
    $ok = $true
    try {
        foreach ($arch in 'x64','x86') {
            $name = if ($ExitWhileHeld) { "exit-held-$arch" } else { "active-$arch" }
            $eventName = "Local\VgpuD3D11Held-$PID-$arch-$([Guid]::NewGuid())"
            $ready = [Threading.EventWaitHandle]::new($false, [Threading.EventResetMode]::ManualReset, "$eventName-ready")
            $cancel = [Threading.EventWaitHandle]::new($false, [Threading.EventResetMode]::ManualReset, "$eventName-cancel")
            $entry = [pscustomobject]@{ Name = $name; Ready = $ready; Cancel = $cancel; Probe = $null }
            $active += $entry
            $exe = Join-Path $PSScriptRoot "$arch\Check-ExplicitFence-$arch.exe"
            $mode = if ($ExitWhileHeld) { '--exit-held' } else { '--restart-wait' }
            $entry.Probe = Start-Case $exe ('{0} "{1}-ready" "{1}-cancel"' -f $mode,$eventName) $name
            $null = $entry.Probe.Handle
        }
        foreach ($entry in $active) {
            $clock = [Diagnostics.Stopwatch]::StartNew()
            while (!$entry.Ready.WaitOne(50)) {
                if ($entry.Probe.HasExited -or $clock.Elapsed.TotalSeconds -ge 8) {
                    throw "$($entry.Name) did not reach the pending D3D11 wait."
                }
            }
            $err = Join-Path $folder "$($entry.Name).err.txt"
            foreach ($message in 'forwarded acquire token','flush relay queued') {
                if (!(Select-String -LiteralPath $err -Pattern "Triton explicit fence: $message" -SimpleMatch -Quiet)) {
                    throw "$($entry.Name) did not exercise the explicit path."
                }
            }
        }
        if (@($active | Where-Object { $_.Probe.HasExited }).Count -ne 0) {
            throw 'A probe exited before the test action.'
        }

        if ($ExitWhileHeld) {
            Report 'Both D3D11 waits are held. Running a separate D3D11 interop case before exiting them.'
            $exe = Join-Path $PSScriptRoot 'x64\Check-ExplicitFence-x64.exe'
            $peer = Join-Path $PSScriptRoot 'x86\Check-ExplicitFence-x86.exe'
            $ok = Run-Case $exe ('11 11 "{0}"' -f $peer) 'independent-while-held' 2
            foreach ($entry in $active) {
                if ($entry.Probe.HasExited) { throw "$($entry.Name) exited before it was asked." }
                $null = $entry.Cancel.Set()
            }
        } else {
            if ($D3D12Recovery) {
                Remove-Item Env:VGPU_D3D12_SCHEDULER_WAIT, Env:VGPU_D3D12_DRAIN_FENCE_RELAY -ErrorAction SilentlyContinue
                $env:VGPU_D3D12_SCHEDULER_TIMING = '1'
                foreach ($arch in 'x64','x86') {
                    $name = "active-d3d12-$arch"
                    $exe = Join-Path $PSScriptRoot "$arch\tearcheck12.exe"
                    $probe = Start-Case $exe '45 80 0 3 0' $name
                    $d3d12 += [pscustomobject]@{ Name=$name; Probe=$probe }
                    $null = $probe.Handle
                }
                foreach ($entry in $d3d12) {
                    $log = Join-Path $folder "$($entry.Name).err.txt"
                    $clock = [Diagnostics.Stopwatch]::StartNew()
                    while (!(Select-String -LiteralPath $log -Pattern 'first inner drain fence relayed from private device' -SimpleMatch -Quiet)) {
                        if ($entry.Probe.HasExited -or $clock.Elapsed.TotalSeconds -ge 8) {
                            throw "$($entry.Name) did not use the private device before the restart."
                        }
                        Start-Sleep -Milliseconds 50
                    }
                }
                Report 'Both D3D12 render workloads are using the private-device relay.'
            }
            Report 'Both D3D11 waits are held. Approve the prompt for one display-adapter restart.'
            $restart = Start-Process -FilePath "$env:SystemRoot\System32\pnputil.exe" `
                -ArgumentList ('/restart-device "{0}"' -f $adapter.PNPDeviceID) -Verb RunAs -PassThru -WindowStyle Hidden
            $null = $restart.Handle
            if (!$restart.WaitForExit(25000)) { throw 'The adapter restart timed out.' }
            Report "PnP restart exit=$($restart.ExitCode)"
            if ($restart.ExitCode -ne 0) { throw 'The adapter restart failed.' }

        }

        foreach ($entry in $active) {
            if ($entry.Probe.WaitForExit(8000)) {
                Report "$($entry.Name) exit=$($entry.Probe.ExitCode)"
                $ok = $ok -and ($entry.Probe.ExitCode -eq 0)
                if ($ExitWhileHeld) {
                    $out = Join-Path $folder "$($entry.Name).out.txt"
                    if (!(Select-String -LiteralPath $out -Pattern 'Exiting with the producer fence still at zero' -SimpleMatch -Quiet)) {
                        Report "$($entry.Name) did not verify the fence remained held"
                        $ok = $false
                    }
                }
            } else {
                Report "$($entry.Name) did not exit after the test action"
                $ok = $false
            }
        }
        foreach ($entry in $d3d12) {
            $exited = $entry.Probe.WaitForExit(10000)
            $log = Join-Path $folder "$($entry.Name).out.txt"
            $removed = Select-String -LiteralPath $log -Pattern 'D3D12 device lost' -SimpleMatch -Quiet
            $recovered = $exited -and $entry.Probe.ExitCode -eq 3 -and $removed
            Report "$($entry.Name) exited=$exited deviceRemoved=$removed pass=$recovered"
            $ok = $ok -and $recovered
        }
        $clock = [Diagnostics.Stopwatch]::StartNew()
        do {
            $health = Get-PnpDevice -InstanceId $adapter.PNPDeviceID -ErrorAction SilentlyContinue
            if ($health.Status -eq 'OK') { break }
            Start-Sleep -Milliseconds 200
        } while ($clock.Elapsed.TotalSeconds -lt 10)
        Report "Adapter status=$($health.Status)"
        if ($health.Status -ne 'OK') { throw 'The adapter did not return to OK status.' }
    } finally {
        foreach ($entry in $d3d12) {
            if (!$entry.Probe.HasExited) {
                $entry.Probe.Kill()
                $null = $entry.Probe.WaitForExit(2000)
            }
            $entry.Probe.Dispose()
        }
        if ($restart) { $restart.Dispose() }
        foreach ($entry in $active) {
            $null = $entry.Cancel.Set()
        }
        foreach ($entry in $active) {
            if ($entry.Probe) {
                if (!$entry.Probe.WaitForExit(6000)) {
                    $entry.Probe.Kill()
                    $null = $entry.Probe.WaitForExit(2000)
                }
                $entry.Probe.Dispose()
                $out = Join-Path $folder "$($entry.Name).out.txt"
                $err = Join-Path $folder "$($entry.Name).err.txt"
                Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
            }
            $entry.Ready.Dispose()
            $entry.Cancel.Dispose()
        }
    }
    return $ok
}

function Measure-OrdinaryFlush {
    $ok = $true
    $env:VN_VGPU_TEST_D3D12_FENCE_TRACE = '0'
    $env:MESA_LOG_LEVEL = 'error'
    try {
        foreach ($arch in 'x64','x86') {
            $exe = Join-Path $PSScriptRoot "$arch\Check-ExplicitFence-$arch.exe"
            foreach ($pair in 1..3) {
                $modes = if ($pair % 2 -eq 0) { '1','0' } else { '0','1' }
                foreach ($mode in $modes) {
                    $env:VGPU_D3D11_EXPLICIT_FENCE = $mode
                    $name = "ordinary-$arch-pair$pair-mode$mode"
                    $probe = Start-Case $exe '--flush-cost' $name
                    try {
                        $null = $probe.Handle
                        if (!$probe.WaitForExit(30000)) {
                            $probe.Kill()
                            $null = $probe.WaitForExit(2000)
                            throw "$name timed out."
                        }
                        $out = Join-Path $folder "$name.out.txt"
                        $err = Join-Path $folder "$name.err.txt"
                        $timing = Select-String -LiteralPath $out -Pattern '^Ordinary flushes='
                        $usedRelay = Select-String -LiteralPath $err -Pattern 'Triton explicit fence: inner completion published' -SimpleMatch -Quiet
                        $pass = $probe.ExitCode -eq 0 -and $timing -and ($usedRelay -eq ($mode -eq '1'))
                        Report "$name pass=$pass relay=$usedRelay $($timing.Line)"
                        $ok = $ok -and $pass
                    } finally {
                        $probe.Dispose()
                    }
                }
            }
        }
    } finally {
        $env:VGPU_D3D11_EXPLICIT_FENCE = '1'
        $env:VN_VGPU_TEST_D3D12_FENCE_TRACE = '1'
        $env:MESA_LOG_LEVEL = 'debug'
    }
    return $ok
}

function Confirm-RegistryDefaults {
    $registry = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
    $key = $null
    try {
        $key = $registry.OpenSubKey('SOFTWARE\vgpu')
        $settings = 'D3D11ExplicitFence','D3D11SharedOrder'
        if ($CheckDefaultHistory) { $settings += 'D3D11ResolveHistory' }
        foreach ($setting in $settings) {
            $value = if ($key) { $key.GetValue($setting, 'absent') } else { 'absent' }
            Report "$setting registry=$value"
            if ($CheckDefaultHistory -and $value -ne 'absent') {
                throw "Remove the $setting registry override before checking compiled defaults."
            }
            if ($value -eq 0) { throw "$setting is disabled by the machine rollback switch." }
        }
    } finally {
        if ($key) { $key.Dispose() }
        $registry.Dispose()
    }
}

function Check-KeyedShaders([switch]$Legacy, [switch]$History) {
    $ok = $true
    foreach ($producer in 'x64','x86') {
        $consumer = if ($producer -eq 'x64') { 'x86' } else { 'x64' }
        $exe = Join-Path $PSScriptRoot "$producer\Check-SharedTextureSync-$producer.exe"
        $peer = Join-Path $PSScriptRoot "$consumer\Check-SharedTextureSync-$consumer.exe"
        $modes = 'keyed-draw','keyed-dispatch'
        if ($History) { $modes += 'keyed','keyed-copy' }
        foreach ($mode in $modes) {
            $pass = Run-Case $exe ('{0} - "{1}" -' -f $mode,$peer) "default-$producer-to-$consumer-$mode" 2 -Keyed -LegacyKeyed:$Legacy -HistoryKeyed:$History -ExpectedAcquire 0 -ExpectedHistoryEdges 3
            $ok = $ok -and $pass
        }
    }
    return $ok
}

function Compare-KeyedRelay {
    $ok = $true
    $drawCounts = if ($KeyedScaling) { 1,5,20 } else { 20 }
    foreach ($arch in 'x64','x86') {
        $exe = Join-Path $PSScriptRoot "$arch\Check-SharedTextureSync-$arch.exe"
        $candidate = if ($HistoryScaling) { 'history' } else { 'explicit' }
        $modes = if ($arch -eq 'x64') { 'keyed',$candidate } else { $candidate,'keyed' }
        foreach ($draws in $drawCounts) {
            foreach ($mode in $modes) {
                $legacy = $mode -eq 'keyed'
                $history = $mode -eq 'history'
                $env:VGPU_D3D11_RESOLVE_HISTORY = if ($history) { '1' } else { '0' }
                $env:VGPU_D3D11_FENCE_TRACE = if ($history) { '1' } else { '0' }
                $env:VGPU_D3D11_EXPLICIT_FENCE = if ($mode -eq 'explicit') { '1' } else { '0' }
                $name = "burst-$mode-$arch-$draws"
                $pass = Run-Case $exe "--keyed-burst $draws" $name 1 -LegacyKeyed:$legacy -HistoryKeyed:$history -ExpectedAcquire 0
                Get-Content -LiteralPath (Join-Path $folder "$name.out.txt") |
                    Where-Object { $_ -like 'KeyedBurst:*' } | ForEach-Object { Report "$name $_" }
                $ok = $ok -and $pass
            }
        }
    }
    return $ok
}

function Measure-FlushHeavyApp {
    $ok = $true
    $env:VGPU_TEARCHECK_FLUSHES = '20'
    $env:VGPU_TEARCHECK_BUFFER_SIZE = '960x540'
    Remove-Item Env:VGPU_TEARCHECK_COUNTS_ONLY -ErrorAction SilentlyContinue
    $env:VN_VGPU_TEST_D3D12_FENCE_TRACE = '0'
    $env:MESA_LOG_LEVEL = 'error'
    $exe = Join-Path $PSScriptRoot 'x64\tearcheck.exe'

    $trial = 0
    $modes = 'default','off','off','default'
    $appArguments = '5 1 0 3 0 0 120'
    $frames = 600
    if ($SeparateWait) { $modes = 'split-context','same-context' }
    if ($CheckBindings) {
        $env:VGPU_TEARCHECK_IDLE_SHARED = '1'
        $modes = 'bound','device'
        $appArguments = '3 1 0 3 0 0 120'
        $frames = 360
    } else {
        Remove-Item Env:VGPU_TEARCHECK_IDLE_SHARED -ErrorAction SilentlyContinue
    }
    try {
        foreach ($mode in $modes) {
            $trial++
            if ($SeparateWait) {
                $env:VGPU_D3D11_SEPARATE_WAIT_CONTEXT = if ($mode -eq 'split-context') { '1' } else { '0' }
            } elseif ($CheckBindings) {
                $env:VGPU_D3D11_SHARED_BINDINGS = if ($mode -eq 'bound') { '1' } else { '0' }
            } elseif ($mode -eq 'off') {
                $env:VGPU_D3D11_EXPLICIT_FENCE = '0'
            } elseif ($CompareOptIn) {
                $env:VGPU_D3D11_EXPLICIT_FENCE = '1'
            } else {
                Remove-Item Env:VGPU_D3D11_EXPLICIT_FENCE -ErrorAction SilentlyContinue
            }
            $name = "flush-heavy-trial$trial-$mode"
            $probe = Start-Case $exe $appArguments $name
            try {
                $null = $probe.Handle
                if (!$probe.WaitForExit(25000)) {
                    $probe.Kill()
                    $null = $probe.WaitForExit(2000)
                    throw "$name timed out."
                }
                $out = Join-Path $folder "$name.out.txt"
                $err = Join-Path $folder "$name.err.txt"
                $paced = Select-String -LiteralPath $out -Pattern "^Paced frames: count=$frames target_hz=120 fps=([0-9.]+) "
                $reachedTarget = $paced -and [double]::Parse($paced.Matches[0].Groups[1].Value,
                    [Globalization.CultureInfo]::InvariantCulture) -ge 114
                $timing = Select-String -LiteralPath $out -Pattern '^Active frame time:'
                $relay = Select-String -LiteralPath $err -Pattern 'Triton explicit fence: inner completion published' -SimpleMatch -Quiet
                $private = Select-String -LiteralPath $err -Pattern 'Triton explicit fence: private Venus import initialized' -SimpleMatch -Quiet
                $pass = $probe.ExitCode -eq 0 -and $timing -and ($relay -eq ($mode -ne 'off'))
                if (!$CheckBindings -or $mode -eq 'bound') {
                    $pass = $pass -and $reachedTarget
                }
                Report "$name Pass=$pass Relay=$relay PrivateImport=$private ReachedTarget=$reachedTarget"
                Get-Content -LiteralPath $out,$err | Add-Content -LiteralPath $summary -Encoding UTF8
                $ok = $ok -and $pass
            } finally {
                $probe.Dispose()
            }
        }
    } finally {
        Remove-Item Env:VGPU_D3D11_EXPLICIT_FENCE, Env:VGPU_TEARCHECK_FLUSHES, Env:VGPU_TEARCHECK_BUFFER_SIZE, Env:VGPU_TEARCHECK_IDLE_SHARED,
            Env:VGPU_D3D11_SHARED_BINDINGS, Env:VGPU_D3D11_SEPARATE_WAIT_CONTEXT -ErrorAction SilentlyContinue
        $env:VN_VGPU_TEST_D3D12_FENCE_TRACE = '1'
        $env:MESA_LOG_LEVEL = 'debug'
    }
    return $ok
}

try {
    Report "Results in $folder"
    if ($CheckDefault) { Confirm-RegistryDefaults }
    if ($CheckBindings -or $SeparateWait -or $CompareKeyedRelay) {
        $env:VGPU_D3D11_SHARED_BINDINGS = '1'
        Remove-Item Env:VGPU_D3D11_SHARED_ORDER -ErrorAction SilentlyContinue
    }
    if ($SeparateWait) { $env:VGPU_D3D11_SEPARATE_WAIT_CONTEXT = '1' }
    if ($CompareKeyedRelay) {
        $env:VGPU_D3D11_SHARED_ORDER = '1'
        Remove-Item Env:VGPU_D3D11_KEEP_KEYED_RELAY, Env:VGPU_D3D11_SEPARATE_WAIT_CONTEXT -ErrorAction SilentlyContinue
    }
    if ($BoundaryOnly) {
        $env:VGPU_D3D11_SHARED_ORDER = '0'
        $env:VGPU_D3D11_RESOLVE_HISTORY = '0'
        $env:VGPU_D3D11_FENCE_TRACE = '1'
        $env:VGPU_D3D11_SEPARATE_WAIT_CONTEXT = '0'
        Report 'Explicit suite: per-access shared ordering disabled for the test processes.'
    }
    if ($PrivateImport -and !$CompareKeyedRelay) {
        foreach ($arch in 'x64','x86') {
            $exe = Join-Path $PSScriptRoot "$arch\Check-ExplicitFence-$arch.exe"
            if (!(Run-Case $exe '--public-fence-caps' "public-capabilities-$arch" 0)) {
                throw "$arch did not verify that public fence import and export are disabled."
            }
        }
        $exe = Join-Path $PSScriptRoot 'x64\Check-ExplicitFence-x64.exe'
        $peer = Join-Path $PSScriptRoot 'x86\Check-ExplicitFence-x86.exe'
        if (!(Run-Case $exe ('11 11 "{0}"' -f $peer) 'private-import-preflight' 2)) {
            throw 'The private-import preflight failed.'
        }
    }
    if ($CheckDefaultHistory) {
        $env:VGPU_D3D11_FENCE_TRACE = '1'
        $interop = Run-Round 'default'
        $keyed = Check-KeyedShaders -History
        $overall = $interop -and $keyed
    } elseif ($CheckDefault) {
        $interop = Run-Round 'default'
        $keyed = Check-KeyedShaders
        $sanity = Measure-FlushHeavyApp
        $overall = $interop -and $keyed -and $sanity
    } elseif ($BoundaryOnly) {
        $interop = Run-Round 'boundaries-only'
        $env:VGPU_D3D11_EXPLICIT_FENCE = '0'
        $env:VGPU_D3D11_SHARED_ORDER = '1'
        Report 'Keyed suite: existing default shared ordering enabled for the test processes.'
        $keyed = Check-KeyedShaders -Legacy
        $overall = $interop -and $keyed
    } elseif ($CompareKeyedRelay) {
        $overall = Compare-KeyedRelay
    } elseif ($CompareOptIn -or $CheckBindings -or $SeparateWait) {
        $interop = Run-Round 'opt-in'
        $keyed = if ($CheckBindings) { Check-KeyedShaders } else { $true }
        $isolated = !$SeparateWait -or (Select-String -LiteralPath $summary -Pattern 'resource-less wait queued on separate context' -SimpleMatch -Quiet)
        if (!$isolated) { Report 'The runtime did not route any tested waits to the separate context.' }
        $sanity = Measure-FlushHeavyApp
        $overall = $interop -and $keyed -and $isolated -and $sanity
    } elseif ($Readiness) {
        $exited = Test-HeldWait -ExitWhileHeld
        $fresh = Run-Round 'after-exit'
        $cost = Measure-OrdinaryFlush
        $overall = $exited -and $fresh -and $cost
    } else {
        $overall = Run-Round 'before-1'
    }
    if ($RestartAdapter -and $overall) {
        if (!$Readiness -and !$CheckDefault) { $overall = Run-Round 'before-2' }
        if ($overall) {
            $recovered = Test-HeldWait
            $fresh = Run-Round 'after'
            $overall = $recovered -and $fresh
        }
    }
} catch {
    Report "FAIL: $($_.Exception.Message)"
    $overall = $false
}
Report "OverallPass=$overall"
Write-Host "Copy the entire $folder folder to /shared."
if (!$overall) { exit 1 }
