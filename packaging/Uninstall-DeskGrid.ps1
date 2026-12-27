param(
  [switch]$PurgeData,
  [switch]$Silent
)

$ErrorActionPreference = 'Continue'
$installDir = Join-Path $env:LOCALAPPDATA 'Programs\DeskGrid'
$exePath = Join-Path $installDir 'DeskGrid.exe'

if (-not $Silent) {
  Write-Host '正在安全卸载 DeskGrid...' -ForegroundColor Cyan
}

# 1. Gracefully exit, restore Windows taskbar, and restore organized desktop items.
if (Test-Path $exePath) {
  Write-Host '  [1/4] 正在退出运行中的 DeskGrid...'
  Start-Process -FilePath $exePath -ArgumentList '--quit' -Wait
  Start-Sleep -Milliseconds 700
  $still = Get-Process | Where-Object { $_.Name -like 'DeskGrid*' }
  if ($still) {
    $still | Stop-Process -Force
    Start-Sleep -Milliseconds 300
  }

  Write-Host '  [2/4] 正在恢复系统任务栏...'
  Start-Process -FilePath $exePath -ArgumentList '--restore-taskbar' -Wait

  Write-Host '  [3/4] 正在还原桌面收纳图标...'
  Start-Process -FilePath $exePath -ArgumentList '--restore-desktop' -Wait
} else {
  $still = Get-Process | Where-Object { $_.Name -like 'DeskGrid*' }
  if ($still) {
    $still | Stop-Process -Force
  }
}

# 2. Remove autostart values and shortcuts and uninstall registry entry.
Write-Host '  [4/4] 正在清理快捷方式与启动项...'
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
foreach ($valName in @('DeskGridDockNative', 'DeskGridDock', 'DeskGrid')) {
  Remove-ItemProperty -Path $runKey -Name $valName -ErrorAction SilentlyContinue
}

$desktopLnk = Join-Path ([Environment]::GetFolderPath('Desktop')) 'DeskGrid.lnk'
$startMenuDir = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\DeskGrid'
Remove-Item -Path $desktopLnk -Force -ErrorAction SilentlyContinue
Remove-Item -Path $startMenuDir -Recurse -Force -ErrorAction SilentlyContinue

$uninstKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\DeskGrid'
Remove-Item -Path $uninstKey -Recurse -Force -ErrorAction SilentlyContinue

# 3. Optionally purge user config/data (preserved by default).
$dataDir = Join-Path $env:APPDATA 'deskgrid-dock-native'
if ($PurgeData -and (Test-Path $dataDir)) {
  Remove-Item -Path $dataDir -Recurse -Force -ErrorAction SilentlyContinue
}

# 4. Schedule delayed deletion of install directory so this script can finish cleanly.
if (Test-Path $installDir) {
  $cmd = "timeout /t 2 /nobreak >nul & rmdir /s /q `"$installDir`""
  Start-Process -FilePath 'cmd.exe' -ArgumentList '/c', $cmd -WindowStyle Hidden
}

if (-not $Silent) {
  Write-Host ''
  Write-Host 'DeskGrid 已安全卸载，系统任务栏与桌面收纳已恢复。' -ForegroundColor Green
  if (-not $PurgeData -and (Test-Path $dataDir)) {
    Write-Host "提示：已保留配置备份于 $dataDir（如需彻底删除请带 -PurgeData 参数运行）。" -ForegroundColor DarkGray
  }
}
