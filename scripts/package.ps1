$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $Root "build"
$DistDir = Join-Path $Root "dist\AirpWin"

if (!(Test-Path (Join-Path $BuildDir "AirpWin.exe"))) {
    Write-Error "No se encontró build\AirpWin.exe. Ejecuta scripts\build.ps1 primero."
}

if (Test-Path $DistDir) {
    Remove-Item $DistDir -Recurse -Force
}
New-Item -ItemType Directory -Path $DistDir | Out-Null

# Copiar ejecutable principal y DLLs runtime necesarias
Copy-Item (Join-Path $BuildDir "AirpWin.exe") $DistDir
Get-ChildItem $BuildDir -Filter "*.dll" | Copy-Item -Destination $DistDir

# Crear guía rápida sin dependencias externas
@"
AirpWin v0.9.0 — Receptor AirPlay 2 para Windows
=================================================

Requisitos:
- Windows 10 / 11 (64 bits)
- NO requiere Apple Bonjour (usa mDNS nativo de Windows)
- Si Windows pide VCRUNTIME140.dll, instala "Microsoft Visual C++ Redistributable x64".

Controles rápidos:
- F11 / Doble clic : Pantalla completa
- Ctrl + T         : Siempre visible (Always on Top)
- M                : Silenciar / Activar audio
- Clic derecho en el icono de la bandeja : Menú completo y consola de logs
"@ | Set-Content -Path (Join-Path $DistDir "LEEME.txt") -Encoding UTF8

$ZipPath = Join-Path $Root "dist\AirpWin-win64.zip"
if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
Compress-Archive -Path "$DistDir\*" -DestinationPath $ZipPath

Write-Host "Empaquetado listo:"
Write-Host "  Carpeta : $DistDir"
Write-Host "  ZIP     : $ZipPath"
