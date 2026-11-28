# Starts StageDeck for the programs listed in 要接管的程序.txt (one exe name per line, e.g. notepad.exe).
# Only windows of those programs are staged; everything else is left alone.
# Stop: tray icon -> 退出 StageDeck. Emergency: Ctrl+Alt+Shift+R restores every window.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$exe = Join-Path $root 'StageDeck.exe'
if (-not (Test-Path $exe)) { $exe = Join-Path $root 'build\src\StageDeck.exe' }
$list = Join-Path $root '要接管的程序.txt'

if (-not (Test-Path $exe)) { Write-Host "找不到 $exe ，请先编译。"; Read-Host '按回车关闭'; exit 1 }
if (Get-Process StageDeck -ErrorAction SilentlyContinue) {
    Write-Host 'StageDeck 已经在运行了。要换接管的程序，先在托盘图标上右键退出，再重新双击。'
    Read-Host '按回车关闭'; exit 0
}
if (-not (Test-Path $list)) { 'notepad.exe' | Out-File $list -Encoding utf8 }

$names = Get-Content $list -Encoding UTF8 | ForEach-Object { $_.Trim() } |
    Where-Object { $_ -and -not $_.StartsWith('#') } | ForEach-Object { ($_ -replace '\.exe$', '').ToLower() }
# Never automatically take over shell hosts, system overlays, admin tools, or StageDeck itself.
# (Real Explorer file-browser folders & normal UWP apps are filtered safely inside WindowTracker by class name.)
$never = @('stagedeck', 'stagedeckwatchdog', 'stagedecktest', 'powershell', 'cmd', 'conhost',
    'searchhost', 'searchapp', 'startmenuexperiencehost', 'shellexperiencehost',
    'textinputhost', 'lockapp', 'screenclippinghost', 'ctfmon', 'tabtip', 'sihost', 'dwm')
$all = $names -contains '*'
$procAllow = @()
if ($all) {
    $procAllow += '*'
    $displayNames = @('全部普通程序（含后续新开窗口）')
} else {
    $procAllow = @($names | Where-Object { $_ -ne '*' -and $_ -notin $never })
    $displayNames = $procAllow
}
if ($procAllow.Count -eq 0) {
    Write-Host '要接管的程序.txt 里没有可接管的程序名。'
    Read-Host '按回车关闭'; exit 0
}

$args2 = @('--strip', '--enable-hide') + ($procAllow | ForEach-Object { '--allow-proc'; "$_" })
Start-Process $exe -ArgumentList $args2 -WorkingDirectory (Split-Path $exe)
Write-Host "已启动，接管：$($displayNames -join '、')"
Write-Host '鼠标贴边调出卡片列；托盘右键或顶部控制中心可打开完整设置；Ctrl+Alt+Shift+R 一键救援。'
Start-Sleep -Milliseconds 900
