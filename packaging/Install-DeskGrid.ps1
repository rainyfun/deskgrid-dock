param(
  [switch]$NoLaunch,
  [switch]$Silent
)

$ErrorActionPreference = 'Stop'
$appName = 'DeskGrid'
$appVersion = '1.0.1'
$installDir = Join-Path $env:LOCALAPPDATA 'Programs\DeskGrid'
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path

# Locate packaged exe (prefer DeskGrid-v1.0.1.exe, fallback DeskGrid.exe)
$srcExe = Join-Path $scriptDir 'DeskGrid-v1.0.1.exe'
if (-not (Test-Path $srcExe)) {
  $srcExe = Join-Path $scriptDir 'DeskGrid.exe'
}
if (-not (Test-Path $srcExe)) {
  $srcExe = Join-Path (Split-Path -Parent $scriptDir) 'release\DeskGrid-v1.0.1.exe'
}
if (-not (Test-Path $srcExe)) {
  throw "未找到 DeskGrid-v1.0.1.exe，请将安装包解压到同一目录后再运行。"
}

$dstExe = Join-Path $installDir 'DeskGrid.exe'
$srcUninstPs = Join-Path $scriptDir 'Uninstall-DeskGrid.ps1'
$srcUninstCmd = Join-Path $scriptDir '卸载 DeskGrid.cmd'

# 1. Gracefully exit any running DeskGrid instance before updating binary.
$running = Get-Process | Where-Object { $_.Name -like 'DeskGrid*' }
if ($running) {
  if (Test-Path $dstExe) {
    Start-Process -FilePath $dstExe -ArgumentList '--quit' -Wait
  } elseif (Test-Path $srcExe) {
    Start-Process -FilePath $srcExe -ArgumentList '--quit' -Wait
  }
  Start-Sleep -Milliseconds 700
  $still = Get-Process | Where-Object { $_.Name -like 'DeskGrid*' }
  if ($still) {
    $still | Stop-Process -Force
    Start-Process -FilePath $srcExe -ArgumentList '--restore-taskbar' -Wait
    Start-Sleep -Milliseconds 300
  }
}

# 2. Copy executable and safe uninstaller scripts.
New-Item -ItemType Directory -Path $installDir -Force | Out-Null
Copy-Item -Path $srcExe -Destination $dstExe -Force
if (Test-Path $srcUninstPs) {
  Copy-Item -Path $srcUninstPs -Destination (Join-Path $installDir 'Uninstall-DeskGrid.ps1') -Force
}
if (Test-Path $srcUninstCmd) {
  Copy-Item -Path $srcUninstCmd -Destination (Join-Path $installDir '卸载 DeskGrid.cmd') -Force
}

# 3. Create Start Menu and Desktop shortcuts with embedded icon.
$wsh = New-Object -ComObject WScript.Shell
$startMenuDir = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\DeskGrid'
New-Item -ItemType Directory -Path $startMenuDir -Force | Out-Null

$lnkTargets = @(
  (Join-Path $startMenuDir 'DeskGrid.lnk'),
  (Join-Path ([Environment]::GetFolderPath('Desktop')) 'DeskGrid.lnk')
)
foreach ($lnkPath in $lnkTargets) {
  $lnk = $wsh.CreateShortcut($lnkPath)
  $lnk.TargetPath = $dstExe
  $lnk.WorkingDirectory = $installDir
  $lnk.IconLocation = "$dstExe,0"
  $lnk.Description = 'DeskGrid v1.0.1'
  $lnk.Save()
}

# 4. Register per-user Add/Remove Programs entry (no admin required).
$uninstKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\DeskGrid'
New-Item -Path $uninstKey -Force | Out-Null
$uninstPsInstalled = Join-Path $installDir 'Uninstall-DeskGrid.ps1'
$sizeKB = [int]([Math]::Ceiling((Get-Item $dstExe).Length / 1KB))

Set-ItemProperty -Path $uninstKey -Name 'DisplayName' -Value $appName
Set-ItemProperty -Path $uninstKey -Name 'DisplayVersion' -Value $appVersion
Set-ItemProperty -Path $uninstKey -Name 'Publisher' -Value $appName
Set-ItemProperty -Path $uninstKey -Name 'DisplayIcon' -Value "$dstExe,0"
Set-ItemProperty -Path $uninstKey -Name 'InstallLocation' -Value $installDir
Set-ItemProperty -Path $uninstKey -Name 'InstallDate' -Value (Get-Date -Format 'yyyyMMdd')
Set-ItemProperty -Path $uninstKey -Name 'EstimatedSize' -Value $sizeKB -Type DWord
Set-ItemProperty -Path $uninstKey -Name 'NoModify' -Value 1 -Type DWord
Set-ItemProperty -Path $uninstKey -Name 'NoRepair' -Value 1 -Type DWord
Set-ItemProperty -Path $uninstKey -Name 'UninstallString' -Value "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$uninstPsInstalled`""

if (-not $Silent) {
  Write-Host "======================================" -ForegroundColor Cyan
  Write-Host "  DeskGrid v$appVersion 安装完成！" -ForegroundColor Green
  Write-Host "  安装目录：$installDir"
  Write-Host "  已创建开始菜单与桌面快捷方式"
  Write-Host "  卸载前将自动退出程序并恢复任务栏与桌面收纳"
  Write-Host "======================================" -ForegroundColor Cyan
}

if (-not $NoLaunch) {
  Start-Process -FilePath $dstExe -WorkingDirectory $installDir
}
