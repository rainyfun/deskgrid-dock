param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found at $vswhere"
}

$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "Visual Studio C++ Build Tools installation not found"
}

$devCmd = Join-Path $vsPath 'Common7\Tools\VsDevCmd.bat'
if (-not (Test-Path $devCmd)) {
    throw "VsDevCmd.bat not found at $devCmd"
}

$cmakeBin = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin'
$ninjaBin = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'

$buildDir = Join-Path $root 'build'
if ($Clean -and (Test-Path $buildDir)) {
    Write-Host "Cleaning build directory: $buildDir"
    Remove-Item -Path $buildDir -Recurse -Force
}

$cmdLine = "call `"$devCmd`" -arch=x64 -host_arch=x64 && cmake -S `"$root`" -B `"$buildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Config && cmake --build `"$buildDir`" && ctest --test-dir `"$buildDir`" --output-on-failure"

Write-Host "Running VS2022 Build Tools ($Config)..."
cmd /c $cmdLine
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}
