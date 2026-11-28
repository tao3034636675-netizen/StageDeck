param(
    [switch]$Autostart,
    [switch]$Uninstall
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$inst = Join-Path $env:LOCALAPPDATA 'Programs\StageDeck'
$sm = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\StageDeck'
$suLnk = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Startup\StageDeck.lnk'
$cfgDir = Join-Path $env:LOCALAPPDATA 'StageDeck'
$cfgPath = Join-Path $cfgDir 'settings.json'

function Stop-StageDeckSafely([string]$ExePath) {
    $running = @(Get-Process StageDeck, StageDeckWatchdog -ErrorAction SilentlyContinue)
    if ($running.Count -eq 0) { return }
    if (-not $ExePath -or -not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
        throw 'StageDeck 正在运行，但找不到救援程序，已中止操作。请先退出 StageDeck 并确认窗口恢复后再重试。'
    }
    $rescueProc = Start-Process -FilePath $ExePath -ArgumentList '--rescue' -PassThru -WindowStyle Hidden
    if (-not $rescueProc.WaitForExit(30000)) {
        # Leave the main process, watchdog and rescue process alive so recovery can continue.
        throw 'StageDeck 救援等待超时，已中止操作并保留运行中的进程。请确认窗口恢复后再重试。'
    }
    if ($rescueProc.ExitCode -notin @(0, 20)) {
        throw "StageDeck 救援未成功（退出码 $($rescueProc.ExitCode)），已中止操作。请先恢复窗口后再重试。"
    }
    Start-Sleep -Milliseconds 300
    Get-Process StageDeck, StageDeckWatchdog -ErrorAction SilentlyContinue | ForEach-Object {
        try { $_.CloseMainWindow() | Out-Null } catch {}
    }
    Start-Sleep -Milliseconds 500
    # After --rescue has already restored all hidden windows, force-stop remaining background processes
    # (StageDeckWatchdog has no window and StageDeck's main window is hidden, so CloseMainWindow alone won't exit them).
    Get-Process StageDeck, StageDeckWatchdog -ErrorAction SilentlyContinue | ForEach-Object {
        try { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue } catch {}
    }
    for ($i = 0; $i -lt 20; $i++) {
        if (-not (Get-Process StageDeck, StageDeckWatchdog -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 150
    }
}

if ($Uninstall) {
    $instExe = Join-Path $inst 'StageDeck.exe'
    Stop-StageDeckSafely $instExe
    Set-Location $env:TEMP
    Remove-Item $suLnk -Force -ErrorAction SilentlyContinue
    Remove-Item $sm -Recurse -Force -ErrorAction SilentlyContinue
    if (Test-Path $cfgPath) {
        try {
            $obj = Get-Content $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
            $obj | Add-Member -NotePropertyName autoStart -NotePropertyValue $false -Force
            [System.IO.File]::WriteAllText($cfgPath, ($obj | ConvertTo-Json -Depth 10), [System.Text.UTF8Encoding]::new($false))
        } catch {}
    }
    if (Test-Path $inst) {
        $selfInsideInst = $PSCommandPath.StartsWith($inst, [System.StringComparison]::OrdinalIgnoreCase)
        if ($selfInsideInst) {
            Start-Process cmd.exe -ArgumentList "/c timeout /t 2 /nobreak >nul & rmdir /s /q `"$inst`"" -WindowStyle Hidden
            Write-Host 'StageDeck 已完成救援并卸载（后台清理安装目录中，含开机自启快捷方式）。'
            exit 0
        }
        Remove-Item $inst -Recurse -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $inst) {
        Write-Host "警告：部分文件被占用，未能完全删除 $inst ，请关闭相关占用后手动删除。"
        exit 1
    }
    Write-Host 'StageDeck 已卸载干净（含开机自启快捷方式）。'
    exit 0
}

$bin = Join-Path $root 'build\src'
if (-not (Test-Path (Join-Path $bin 'StageDeck.exe'))) {
    $bin = Join-Path $root '成品'
}
if (-not (Test-Path (Join-Path $bin 'StageDeck.exe'))) {
    Write-Host "找不到编译产物 StageDeck.exe ，请先完成编译。"
    exit 1
}

$enableAuto = $Autostart.IsPresent
if (-not $enableAuto -and [Environment]::UserInteractive -and $args -notcontains '--no-autostart') {
    $ans = Read-Host '是否同时开启开机自动启动？(Y/n)'
    $enableAuto = ($ans -ne 'n' -and $ans -ne 'N')
}

Stop-StageDeckSafely (Join-Path $inst 'StageDeck.exe')
New-Item -ItemType Directory -Force $inst, $sm | Out-Null
Copy-Item (Join-Path $bin 'StageDeck.exe') (Join-Path $inst 'StageDeck.exe') -Force
Copy-Item (Join-Path $bin 'StageDeckWatchdog.exe') (Join-Path $inst 'StageDeckWatchdog.exe') -Force
if (-not (Test-Path (Join-Path $inst '要接管的程序.txt'))) {
    Copy-Item (Join-Path $root '要接管的程序.txt') (Join-Path $inst '要接管的程序.txt') -Force
}
Copy-Item (Join-Path $root '启动StageDeck.bat') (Join-Path $inst '启动StageDeck.bat') -Force
Copy-Item (Join-Path $root 'tools_start_stagedeck.ps1') (Join-Path $inst 'tools_start_stagedeck.ps1') -Force
Copy-Item (Join-Path $root '安装StageDeck.bat') (Join-Path $inst '安装StageDeck.bat') -Force
Copy-Item $PSCommandPath (Join-Path $inst 'tools_install_stagedeck.ps1') -Force
Copy-Item (Join-Path $root '卸载StageDeck.bat') (Join-Path $inst '卸载StageDeck.bat') -Force

$exeInst = Join-Path $inst 'StageDeck.exe'
$ws = New-Object -ComObject WScript.Shell
$s1 = $ws.CreateShortcut((Join-Path $sm 'StageDeck.lnk'))
$s1.TargetPath = (Join-Path $inst '启动StageDeck.bat')
$s1.WorkingDirectory = $inst
$s1.IconLocation = "$exeInst,0"
$s1.Save()

$s2 = $ws.CreateShortcut((Join-Path $sm '卸载 StageDeck.lnk'))
$s2.TargetPath = (Join-Path $inst '卸载StageDeck.bat')
$s2.WorkingDirectory = $inst
$s2.IconLocation = "$exeInst,0"
$s2.Save()

if ($enableAuto) {
    $s3 = $ws.CreateShortcut($suLnk)
    $s3.TargetPath = $exeInst
    $s3.Arguments = '--enable-hide --strip --allow-proc *'
    $s3.WorkingDirectory = $inst
    $s3.Description = 'StageDeck 台前调度开机自启'
    $s3.IconLocation = "$exeInst,0"
    $s3.WindowStyle = 1
    $s3.Save()

    New-Item -ItemType Directory -Force $cfgDir | Out-Null
    if (Test-Path $cfgPath) {
        $obj = Get-Content $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $obj | Add-Member -NotePropertyName autoStart -NotePropertyValue $true -Force
        [System.IO.File]::WriteAllText($cfgPath, ($obj | ConvertTo-Json -Depth 10), [System.Text.UTF8Encoding]::new($false))
    } else {
        $json = ([ordered]@{ version = 1; autoStart = $true } | ConvertTo-Json)
        [System.IO.File]::WriteAllText($cfgPath, $json, [System.Text.UTF8Encoding]::new($false))
    }
    Write-Host '已安装并开启 Windows 开机自动启动（Startup 快捷方式 + settings.json 已同步）。'
} else {
    Remove-Item $suLnk -Force -ErrorAction SilentlyContinue
    if (Test-Path $cfgPath) {
        try {
            $obj = Get-Content $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
            $obj | Add-Member -NotePropertyName autoStart -NotePropertyValue $false -Force
            [System.IO.File]::WriteAllText($cfgPath, ($obj | ConvertTo-Json -Depth 10), [System.Text.UTF8Encoding]::new($false))
        } catch {}
    }
    Write-Host '已安装至用户目录（未开启开机自启）。'
}
