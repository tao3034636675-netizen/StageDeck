# Starts StageDeck for the programs listed in 要接管的程序.txt (one exe name per line, e.g. notepad.exe).
# Only windows of those programs are staged; everything else is left alone.
# Stop: tray icon -> 退出 StageDeck. Emergency: Ctrl+Alt+Shift+R restores every window.
param(
    [switch]$Admin
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$exe = Join-Path $root 'StageDeck.exe'
if (-not (Test-Path $exe)) {
    $cands = @(
        (Join-Path $root '成品\StageDeck.exe'),
        (Join-Path $root 'build\src\StageDeck.exe')
    ) | Where-Object { Test-Path $_ } | Sort-Object { (Get-Item $_).LastWriteTimeUtc } -Descending
    if ($cands.Count -gt 0) { $exe = $cands[0] } else { $exe = Join-Path $root 'build\src\StageDeck.exe' }
}
$list = Join-Path $root '要接管的程序.txt'

if (-not (Test-Path $exe)) { Write-Host "找不到 $exe ，请先编译。"; Read-Host '按回车关闭'; exit 1 }
if (Get-Process StageDeck -ErrorAction SilentlyContinue) {
    Write-Host 'StageDeck 已经在运行了。如需切换普通/管理员模式或更换接管程序，请先在托盘图标上右键退出（或直接右键托盘点“以管理员身份重启”）。'
    Read-Host '按回车关闭'; exit 0
}
if (-not (Test-Path $list)) { 'notepad.exe' | Out-File $list -Encoding utf8 }

$names = Get-Content $list -Encoding UTF8 | ForEach-Object { $_.Trim() } |
    Where-Object { $_ -and -not $_.StartsWith('#') } | ForEach-Object { ($_ -replace '\.exe$', '').ToLower() }
# Never automatically take over shell hosts, system overlays, or StageDeck itself.
# (Real Explorer file-browser folders & normal UWP apps are filtered safely inside WindowTracker by class name.)
$never = @('stagedeck', 'stagedeckwatchdog', 'stagedecktest', 'powershell', 'cmd', 'conhost',
    'searchhost', 'searchapp', 'startmenuexperiencehost', 'shellexperiencehost',
    'textinputhost', 'lockapp', 'screenclippinghost', 'ctfmon', 'tabtip', 'sihost', 'dwm')
$all = $names -contains '*'
$procAllow = @()
if ($all) {
    $procAllow += '*'
    if ($Admin) {
        $displayNames = @('全部程序（含管理员窗口/游戏启动器）')
    } else {
        $displayNames = @('全部普通程序（含后续新开窗口）')
    }
} else {
    $procAllow = @($names | Where-Object { $_ -ne '*' -and $_ -notin $never })
    $displayNames = $procAllow
}
if ($procAllow.Count -eq 0) {
    Write-Host '要接管的程序.txt 里没有可接管的程序名。'
    Read-Host '按回车关闭'; exit 0
}

$args2 = @('--strip', '--enable-hide') + ($procAllow | ForEach-Object { '--allow-proc'; "$_" })
if ($Admin) {
    Start-Process $exe -ArgumentList $args2 -WorkingDirectory (Split-Path $exe) -Verb RunAs
    Write-Host "已请求以管理员身份启动，接管：$($displayNames -join '、')"
} else {
    Start-Process $exe -ArgumentList $args2 -WorkingDirectory (Split-Path $exe)
    Write-Host "已启动，接管：$($displayNames -join '、')"
}
Write-Host '鼠标贴边调出卡片列；托盘右键或顶部控制中心可打开完整设置；Ctrl+Alt+Shift+R 一键救援。'
Start-Sleep -Milliseconds 900
