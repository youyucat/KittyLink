param(
    [string]$IdfPath = "D:\esp\v5.5.6\esp-idf"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

& (Join-Path $PSScriptRoot "build-firmware.ps1") -IdfPath $IdfPath

Push-Location (Join-Path $RepoRoot "host")
try {
    cargo test -p kittylink-gateway
    if ($LASTEXITCODE -ne 0) { throw "Rust gateway tests failed" }
    cargo build --release -p kittylink-gateway
    if ($LASTEXITCODE -ne 0) { throw "Rust gateway build failed" }
    $BinDir = Join-Path $RepoRoot "host\bin"
    New-Item -ItemType Directory -Force -Path $BinDir | Out-Null
    $Name = if ($IsWindows -or $env:OS -eq "Windows_NT") { "kittylink-gateway.exe" } else { "kittylink-gateway" }
    Copy-Item (Join-Path "target\release" $Name) (Join-Path $BinDir $Name) -Force
} finally {
    Pop-Location
}
