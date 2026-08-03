# Downloads the Steinberg ASIO SDK headers (not redistributable, so they are
# not in the repo). Run once after cloning, before building.
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$tp = Join-Path $root "third_party"

if (Test-Path (Join-Path $tp "ASIOSDK\common\iasiodrv.h")) {
    Write-Host "ASIO SDK already present." -ForegroundColor Green
    exit 0
}

$zip = Join-Path $tp "asiosdk.zip"
Write-Host "Downloading ASIO SDK from steinberg.net..."
Invoke-WebRequest -Uri "https://www.steinberg.net/asiosdk" -OutFile $zip
Expand-Archive -Path $zip -DestinationPath $tp -Force

# normalize the extracted folder name (zips ship as e.g. asiosdk_2.3.3_...)
if (-not (Test-Path (Join-Path $tp "ASIOSDK"))) {
    $extracted = Get-ChildItem $tp -Directory | Where-Object { $_.Name -match "^(asiosdk|ASIOSDK)" } | Select-Object -First 1
    if ($extracted) { Rename-Item $extracted.FullName (Join-Path $tp "ASIOSDK") }
}

if (Test-Path (Join-Path $tp "ASIOSDK\common\iasiodrv.h")) {
    Write-Host "ASIO SDK ready in third_party\ASIOSDK." -ForegroundColor Green
} else {
    Write-Host "SDK extracted but headers not found - check third_party\ manually." -ForegroundColor Red
    exit 1
}
