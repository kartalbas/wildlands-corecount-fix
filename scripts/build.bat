@echo off
REM ---------------------------------------------------------------------------
REM Configure and build the dinput8.dll proxy via CMake.
REM
REM Requirements (either toolchain works):
REM   * CMake 3.16+  AND
REM   * Visual Studio / Build Tools (MSVC, x64)  OR  a MinGW-w64 gcc in PATH.
REM   * Internet access on first build (MinHook is fetched by CMake).
REM
REM Output: build\dinput8.dll  (MinGW)  or  build\Release\dinput8.dll  (MSVC).
REM ---------------------------------------------------------------------------
setlocal
cd /d "%~dp0\.."

where cmake >nul 2>nul
if errorlevel 1 (
    echo ERROR: cmake not found in PATH. Install CMake first.
    exit /b 1
)

if not exist build mkdir build

cmake -S . -B build -A x64
if errorlevel 1 (
    echo.
    echo x64 generator flag not accepted ^(likely a MinGW generator^); retrying without -A.
    cmake -S . -B build
    if errorlevel 1 exit /b 1
)

cmake --build build --config Release
if errorlevel 1 exit /b 1

echo.
echo Build finished. Look for dinput8.dll under the build\ folder.
echo Next: powershell -ExecutionPolicy Bypass -File scripts\install.ps1
endlocal
