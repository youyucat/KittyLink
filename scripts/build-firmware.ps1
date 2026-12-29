param(
    [string]$IdfPath = "D:\esp\v5.5.6\esp-idf",
    [string]$Target = "esp32s3"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$Project = Join-Path $RepoRoot "firmware\esp32sx"

if (-not (Test-Path (Join-Path $IdfPath "export.ps1"))) {
    throw "ESP-IDF export.ps1 not found under $IdfPath"
}

$env:IDF_PATH = $IdfPath
if (-not $env:IDF_TOOLS_PATH -and (Test-Path "C:\Espressif\tools")) {
    $env:IDF_TOOLS_PATH = "C:\Espressif\tools"
}
& (Join-Path $IdfPath "export.ps1")

Push-Location $Project
try {
    & idf.py -D "IDF_TARGET=$Target" -B build-radio `
        -D "SDKCONFIG=build-radio/sdkconfig" `
        -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.horco_s3;sdkconfig.defaults.radio" `
        build merge-bin
    if ($LASTEXITCODE -ne 0) { throw "Radio firmware build failed" }

    & idf.py -D "IDF_TARGET=$Target" -B build-wifi `
        -D "SDKCONFIG=build-wifi/sdkconfig" `
        -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.horco_s3" `
        build merge-bin
    if ($LASTEXITCODE -ne 0) { throw "Wi-Fi firmware build failed" }

    $BinDir = Join-Path $RepoRoot "firmware\bin"
    New-Item -ItemType Directory -Force -Path $BinDir | Out-Null
    Copy-Item build-radio\merged-binary.bin (Join-Path $BinDir "kittylink-horco-s3-radio.bin") -Force
    Copy-Item build-wifi\merged-binary.bin (Join-Path $BinDir "kittylink-horco-s3-wifi.bin") -Force
} finally {
    Pop-Location
}
