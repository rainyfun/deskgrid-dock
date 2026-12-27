$ErrorActionPreference = 'Stop'
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $scriptDir
$relExe = Join-Path $repoRoot 'release\DeskGrid-v1.0.0.exe'
if (-not (Test-Path $relExe)) {
  throw "未找到发布成品：$relExe"
}

$distDir = Join-Path $scriptDir 'dist'
$stageDir = Join-Path $distDir 'DeskGrid-v1.0.0-win64'
$zipPath = Join-Path $distDir 'DeskGrid-v1.0.0-win64.zip'

if (Test-Path $stageDir) { Remove-Item -Path $stageDir -Recurse -Force }
if (Test-Path $zipPath) { Remove-Item -Path $zipPath -Force }
New-Item -ItemType Directory -Path $stageDir -Force | Out-Null

Copy-Item -Path $relExe -Destination (Join-Path $stageDir 'DeskGrid-v1.0.0.exe') -Force
foreach ($f in @('Install-DeskGrid.ps1', 'Uninstall-DeskGrid.ps1', '安装 DeskGrid v1.0.0.cmd', '卸载 DeskGrid.cmd', 'README.txt')) {
  Copy-Item -Path (Join-Path $scriptDir $f) -Destination (Join-Path $stageDir $f) -Force
}

Compress-Archive -Path (Join-Path $stageDir '*') -DestinationPath $zipPath -CompressionLevel Optimal -Force
Remove-Item -Path $stageDir -Recurse -Force

$zipInfo = Get-Item $zipPath
Write-Host ("Built release zip: {0} ({1:N0} bytes)" -f $zipInfo.FullName, $zipInfo.Length)
