# Registers the X-USB Simulator ASIO driver (elevates for the HKLM writes).
# Run from anywhere:  powershell -ExecutionPolicy Bypass -File scripts\install.ps1
$ErrorActionPreference = "Stop"

$dll = Join-Path (Split-Path $PSScriptRoot -Parent) "build\x_usb_sim_asio.dll"
if (-not (Test-Path $dll)) {
    Write-Host "Driver DLL not found: $dll" -ForegroundColor Red
    Write-Host "Build it first:  cmake -G `"MinGW Makefiles`" -B build -DCMAKE_BUILD_TYPE=Release ; cmake --build build"
    exit 1
}

Write-Host "Registering $dll (a UAC prompt will appear)..."
$p = Start-Process regsvr32.exe -ArgumentList "/s", "`"$dll`"" -Verb RunAs -Wait -PassThru
if ($p.ExitCode -ne 0) {
    Write-Host "regsvr32 failed with exit code $($p.ExitCode)" -ForegroundColor Red
    exit $p.ExitCode
}

$key = Get-ItemProperty -Path "HKLM:\SOFTWARE\ASIO\X-USB Simulator" -ErrorAction SilentlyContinue
if ($key) {
    Write-Host "OK - 'X-USB Simulator' is registered:" -ForegroundColor Green
    Write-Host "  CLSID:       $($key.CLSID)"
    Write-Host "  Description: $($key.Description)"
    Write-Host ""
    Write-Host "In REAPER: Preferences -> Audio -> Device -> ASIO -> 'X-USB Simulator'."
    Write-Host "NOTE: the DLL is registered in place - don't move or delete the build folder."
} else {
    Write-Host "Registration did not stick - check HKLM:\SOFTWARE\ASIO manually." -ForegroundColor Red
    exit 1
}
