$ErrorActionPreference = "Stop"

$env:Path = [System.Environment]::GetEnvironmentVariable("Path","Machine") + ";" + [System.Environment]::GetEnvironmentVariable("Path","User")
$env:VCPKG_ROOT = "D:\Dev\vcpkg"
$env:VCPKG_DEFAULT_BINARY_CACHE = "D:\Dev\vcpkg-cache"
$vcvars = "D:\Dev\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat"
$root = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $root "build"
$toolchain = "D:\Dev\vcpkg\scripts\buildsystems\vcpkg.cmake"

$cmd = "`"$vcvars`" >nul && cmake -S `"$root`" -B `"$buildDir`" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=`"$toolchain`" && cmake --build `"$buildDir`""
cmd /c $cmd
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}
Write-Host "Built successfully: $buildDir\AirpWin.exe" -ForegroundColor Green
