# Unregisters the X-USB Simulator ASIO driver (elevates).
$ErrorActionPreference = "Stop"

$dll = Join-Path (Split-Path $PSScriptRoot -Parent) "build\x_usb_sim_asio.dll"
if (Test-Path $dll) {
    Write-Host "Unregistering $dll (a UAC prompt will appear)..."
    Start-Process regsvr32.exe -ArgumentList "/u", "/s", "`"$dll`"" -Verb RunAs -Wait | Out-Null
}

if (Get-ItemProperty -Path "HKLM:\SOFTWARE\ASIO\X-USB Simulator" -ErrorAction SilentlyContinue) {
    Write-Host "Registry entry still present - removing via reg.exe (elevated)..."
    Start-Process reg.exe -ArgumentList 'delete', '"HKLM\SOFTWARE\ASIO\X-USB Simulator"', '/f' -Verb RunAs -Wait
}
Write-Host "Done. The real X-USB driver is untouched." -ForegroundColor Green
