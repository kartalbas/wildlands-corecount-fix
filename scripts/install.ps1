<#
.SYNOPSIS
    Installs the dinput8.dll core-count proxy into the Ghost Recon Wildlands
    game folder.

.DESCRIPTION
    Copies two files into the game directory (the one that contains GRW.exe):

      1. dinput8_real.dll  -- a verbatim copy of C:\Windows\System32\dinput8.dll.
                              Our proxy forwards all real DirectInput8 calls here,
                              so input keeps working.
      2. dinput8.dll       -- the built proxy that clamps the reported CPU count.

    Everything is reversible with uninstall.ps1. No real CPU core is touched;
    only GRW.exe is told a smaller processor count.

.PARAMETER GameDir
    The Wildlands install folder (the one containing GRW.exe). Defaults to the
    detected Ubisoft Connect path on this machine.

.PARAMETER DllPath
    Path to the freshly built dinput8.dll. If omitted, the script looks in the
    usual CMake output locations under .\build.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\install.ps1
#>

param(
    [string]$GameDir = "E:\games\Ubisoft\Ubisoft Game Launcher\games\Tom Clancy's Ghost Recon Wildlands",
    [string]$DllPath
)

$ErrorActionPreference = "Stop"

function Fail($msg) { Write-Host "ERROR: $msg" -ForegroundColor Red; exit 1 }

# --- Locate the built proxy DLL -------------------------------------------
if (-not $DllPath) {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $candidates = @(
        (Join-Path $repoRoot "dist\dinput8.dll"),           # committed prebuilt (no compiler needed)
        (Join-Path $repoRoot "build\Release\dinput8.dll"),  # MSVC multi-config
        (Join-Path $repoRoot "build\dinput8.dll"),          # MinGW / single-config
        (Join-Path $repoRoot "build\src\dinput8.dll")
    )
    $DllPath = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $DllPath) {
        Fail "Built dinput8.dll not found. Build it first (see README), or pass -DllPath."
    }
}
if (-not (Test-Path $DllPath)) { Fail "Proxy DLL not found: $DllPath" }

# --- Validate game folder --------------------------------------------------
if (-not (Test-Path $GameDir))                  { Fail "Game folder not found: $GameDir" }
if (-not (Test-Path (Join-Path $GameDir "GRW.exe"))) { Fail "GRW.exe not found in: $GameDir" }

# --- Copy the genuine system dinput8.dll as the forward target -------------
$sysDinput8 = Join-Path $env:WINDIR "System32\dinput8.dll"
if (-not (Test-Path $sysDinput8)) { Fail "System dinput8.dll not found at $sysDinput8" }
$realTarget = Join-Path $GameDir "dinput8_real.dll"
Copy-Item -LiteralPath $sysDinput8 -Destination $realTarget -Force
Write-Host "Placed forward target : $realTarget" -ForegroundColor Green

# --- Back up any pre-existing dinput8.dll (normally there is none) ----------
$proxyTarget = Join-Path $GameDir "dinput8.dll"
if (Test-Path $proxyTarget) {
    $backup = Join-Path $GameDir "dinput8.dll.orig-backup"
    if (-not (Test-Path $backup)) {
        Copy-Item -LiteralPath $proxyTarget -Destination $backup -Force
        Write-Host "Backed up existing dinput8.dll -> dinput8.dll.orig-backup" -ForegroundColor Yellow
    }
}

# --- Install the proxy -----------------------------------------------------
Copy-Item -LiteralPath $DllPath -Destination $proxyTarget -Force
Write-Host "Installed proxy       : $proxyTarget" -ForegroundColor Green

Write-Host ""
Write-Host "Done. Launch Wildlands normally via Ubisoft Connect." -ForegroundColor Cyan
Write-Host "The reported core count defaults to 8. To try another value, set an" -ForegroundColor Cyan
Write-Host "environment variable before launching, e.g.:  setx GRW_MAX_CORES 12" -ForegroundColor Cyan
Write-Host "After a launch attempt, check the log:  $(Join-Path $GameDir 'corespoof.log')" -ForegroundColor Cyan
