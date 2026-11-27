param([int]$Phase, [string]$Dest)
$s = Split-Path $MyInvocation.MyCommand.Path
$root = Split-Path -Parent $s
function Arr { $d = Get-ItemProperty 'HKCU:\Control Panel\Desktop'; "$($d.WindowArrangementActive) $($d.DockMoving) $($d.SnapSizing)" }
New-Item -ItemType Directory -Force $Dest | Out-Null
function HasRecoveryFiles {
    $p = "$env:LOCALAPPDATA\StageDeck"
    if (-not (Test-Path $p)) { return $false }
    $items = @(Get-ChildItem $p -Force -ErrorAction SilentlyContinue)
    if ($items.Count -eq 0) {
        Remove-Item $p -Force -ErrorAction SilentlyContinue
        return $false
    }
    return $true
}
if (HasRecoveryFiles) { 'ABORT: recovery dir'; return 90 }
if (Get-Process | ? { $_.Name -match 'StageDeck|mydock|^dock_' }) { 'ABORT: process'; return 91 }
"snap setting before: $(Arr)"
& "$s\snap_windows.ps1" -Out "$Dest\windows_before.txt"
$exe = "$root\build\tests\StageDeckPhase${Phase}Verify.exe"
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process $exe -WorkingDirectory $root -NoNewWindow -PassThru -RedirectStandardOutput "$Dest\stdout.txt" -RedirectStandardError "$Dest\stderr.txt"
$null = $p.Handle
if (-not $p.WaitForExit(180000)) { 'ABORT: timeout, killing'; $p.Kill(); $p.WaitForExit() }
"EXIT $($p.ExitCode)  sec $([math]::Round($sw.Elapsed.TotalSeconds,1))"
Start-Sleep 2
& "$s\snap_windows.ps1" -Out "$Dest\windows_after.txt"
$diff = @(Compare-Object (gc "$Dest\windows_before.txt") (gc "$Dest\windows_after.txt"))
"window diff: $($diff.Count)"; $diff | % { $_.SideIndicator + ' ' + $_.InputObject }
"snap setting after: $(Arr)"
$left = @(Get-Process | ? { $_.Name -match 'StageDeck' })
$hasRecAfter = HasRecoveryFiles
"leftover procs: $($left.Count)"; "recovery dir exists: $hasRecAfter"
Get-ChildItem "$root\evidence\phase$Phase" -File | ? { $_.Name -match "^(phase$Phase|p$Phase)_" -and $_.LastWriteTime -gt (Get-Date).AddMinutes(-5) } | % { Copy-Item $_.FullName $Dest; $_.Name }
if ($p.ExitCode -eq 0 -and $diff.Count -eq 0 -and $left.Count -eq 0 -and -not $hasRecAfter) { 'CLEAN' } else { 'NOT CLEAN' }
