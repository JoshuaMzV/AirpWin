$ErrorActionPreference = "SilentlyContinue"
$InstallDir = Join-Path $env:LOCALAPPDATA "Programs\AirpWin"

Get-Process -Name "AirpWin" | Stop-Process -Force
Start-Sleep -Milliseconds 300

Remove-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "AirpWin"
Remove-Item -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\AirpWin" -Recurse -Force
Remove-Item -Path (Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs\AirpWin") -Recurse -Force
Remove-Item -Path (Join-Path ([Environment]::GetFolderPath("Desktop")) "AirpWin.lnk") -Force
Remove-Item -Path $InstallDir -Recurse -Force

Write-Host "AirpWin desinstalado."
