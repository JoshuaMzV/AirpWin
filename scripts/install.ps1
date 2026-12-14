param(
    [switch]$AutoStart,
    [switch]$NoDesktopShortcut
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$SourceDir = Join-Path $Root "dist\AirpWin"
if (!(Test-Path (Join-Path $SourceDir "AirpWin.exe"))) {
    $SourceDir = Join-Path $Root "build"
}
if (!(Test-Path (Join-Path $SourceDir "AirpWin.exe"))) {
    Write-Error "No se encontró AirpWin.exe. Ejecuta scripts\build.ps1 o scripts\package.ps1 primero."
}

$InstallDir = Join-Path $env:LOCALAPPDATA "Programs\AirpWin"
Get-Process -Name "AirpWin" -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 300

New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
Copy-Item (Join-Path $SourceDir "AirpWin.exe") $InstallDir -Force
Get-ChildItem $SourceDir -Filter "*.dll" | Copy-Item -Destination $InstallDir -Force
Copy-Item (Join-Path $PSScriptRoot "uninstall.ps1") $InstallDir -Force

$ExePath = Join-Path $InstallDir "AirpWin.exe"
$WshShell = New-Object -ComObject WScript.Shell

# Acceso directo en Menú Inicio
$StartMenuDir = Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs\AirpWin"
New-Item -ItemType Directory -Path $StartMenuDir -Force | Out-Null
$StartShortcut = $WshShell.CreateShortcut((Join-Path $StartMenuDir "AirpWin.lnk"))
$StartShortcut.TargetPath = $ExePath
$StartShortcut.WorkingDirectory = $InstallDir
$StartShortcut.Description = "AirpWin — Receptor AirPlay 2"
$StartShortcut.Save()

# Acceso directo en Escritorio
if (-not $NoDesktopShortcut) {
    $DesktopShortcut = $WshShell.CreateShortcut((Join-Path ([Environment]::GetFolderPath("Desktop")) "AirpWin.lnk"))
    $DesktopShortcut.TargetPath = $ExePath
    $DesktopShortcut.WorkingDirectory = $InstallDir
    $DesktopShortcut.Description = "AirpWin — Receptor AirPlay 2"
    $DesktopShortcut.Save()
}

# Arranque automático opcional
if ($AutoStart) {
    Set-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "AirpWin" -Value "`"$ExePath`""
}

# Registrar en Programas y Características (Uninstall)
$UninstKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\AirpWin"
New-Item -Path $UninstKey -Force | Out-Null
Set-ItemProperty -Path $UninstKey -Name "DisplayName" -Value "AirpWin"
Set-ItemProperty -Path $UninstKey -Name "DisplayVersion" -Value "0.8.1"
Set-ItemProperty -Path $UninstKey -Name "Publisher" -Value "AirpWin"
Set-ItemProperty -Path $UninstKey -Name "DisplayIcon" -Value $ExePath
Set-ItemProperty -Path $UninstKey -Name "InstallLocation" -Value $InstallDir
Set-ItemProperty -Path $UninstKey -Name "UninstallString" -Value "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$InstallDir\uninstall.ps1`""
Set-ItemProperty -Path $UninstKey -Name "NoModify" -Value 1 -Type DWord
Set-ItemProperty -Path $UninstKey -Name "NoRepair" -Value 1 -Type DWord

Write-Host "AirpWin instalado correctamente en: $InstallDir"
