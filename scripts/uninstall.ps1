<#
.SYNOPSIS
    Removes the dinput8.dll core-count proxy from the Ghost Recon Wildlands
    game folder, restoring the original state.

.PARAMETER GameDir
    The Wildlands install folder (the one containing GRW.exe).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\uninstall.ps1
#>

param(
    [string]$GameDir = "E:\games\Ubisoft\Ubisoft Game Launcher\games\Tom Clancy's Ghost Recon Wildlands"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $GameDir)) { Write-Host "Game folder not found: $GameDir" -ForegroundColor Red; exit 1 }

$proxy   = Join-Path $GameDir "dinput8.dll"
$real    = Join-Path $GameDir "dinput8_real.dll"
$log     = Join-Path $GameDir "corespoof.log"
$backup  = Join-Path $GameDir "dinput8.dll.orig-backup"

# Remove our proxy (or restore a pre-existing dinput8.dll if we backed one up).
if (Test-Path $backup) {
    Move-Item -LiteralPath $backup -Destination $proxy -Force
    Write-Host "Restored original dinput8.dll from backup." -ForegroundColor Green
} elseif (Test-Path $proxy) {
    Remove-Item -LiteralPath $proxy -Force
    Write-Host "Removed proxy dinput8.dll." -ForegroundColor Green
}

foreach ($f in @($real, $log)) {
    if (Test-Path $f) { Remove-Item -LiteralPath $f -Force; Write-Host "Removed $(Split-Path -Leaf $f)." -ForegroundColor Green }
}

Write-Host "Uninstall complete. The game folder is back to its original state." -ForegroundColor Cyan
