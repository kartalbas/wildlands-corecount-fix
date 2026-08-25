# wildlands-corecount-fix
#
# Builds a "dinput8.dll" proxy that clamps the logical-processor count reported
# to Ghost Recon Wildlands (GRW.exe), fixing the Intel hybrid-CPU loading hang
# without disabling any real cores.
#
# Build (from the repo root):
#   cmake -S . -B build
#   cmake --build build --config Release
#
# Works with either the MSVC toolchain (Visual Studio / Build Tools) or a
# MinGW-w64 toolchain. The inline-hook library MinHook is fetched automatically.
#
# The result is a 64-bit dinput8.dll -- the game is 64-bit, so a 64-bit build
# is required.

cmake_minimum_required(VERSION 3.16)

project(wildlands_corecount_fix C)

# --- MinHook (x64 inline hooking library, MIT) -----------------------------
include(FetchContent)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        master
)
FetchContent_MakeAvailable(minhook)

# --- The proxy DLL ---------------------------------------------------------
add_library(dinput8 SHARED src/dllmain.c)

target_link_libraries(dinput8 PRIVATE minhook)
target_compile_definitions(dinput8 PRIVATE _CRT_SECURE_NO_WARNINGS)

# Export forwarders for the real DirectInput8 entry points.
if(MSVC)
    set_target_properties(dinput8 PROPERTIES
        LINK_FLAGS "/DEF:\"${CMAKE_CURRENT_SOURCE_DIR}/src/dinput8.def\"")
else()
    # GNU ld / dlltool consumes a .def passed as a source file.
    target_sources(dinput8 PRIVATE src/dinput8.def)
endif()

# The artifact must be named exactly "dinput8.dll" (no "lib" prefix on MinGW).
set_target_properties(dinput8 PROPERTIES
    PREFIX ""
    OUTPUT_NAME "dinput8")

# Fail early if someone configures a 32-bit build.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "GRW.exe is 64-bit: configure a 64-bit (x64) build.")
endif()
