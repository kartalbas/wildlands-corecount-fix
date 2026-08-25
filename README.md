# wildlands-corecount-fix

A tiny `dinput8.dll` proxy that fixes **Tom Clancy's Ghost Recon Wildlands**
hanging forever on the loading screen on modern **Intel hybrid CPUs**
(P-core + E-core, e.g. Core Ultra 200 / "Arrow Lake") — **without disabling,
parking, or reducing a single real CPU core.**

All physical cores stay fully online for Windows and every other program. Only
`GRW.exe` is constrained. Verified on an **HP OMEN MAX 16 / Intel Core Ultra 9
275HX (8 P-cores + 16 E-cores)** + RTX 5090: the game now loads, runs the
benchmark, and plays — where before it froze on "LADE" forever.

---

## The problem

Wildlands' 2017 *AnvilNext* engine dead-locks during the first load ("LADE") on
CPUs with a hybrid P-core / E-core topology. Symptoms: the process runs, a 4K
window appears, ~1 core spins, RAM freezes at ~1.6 GB, input is ignored, and it
never reaches the menu; no `GamerProfile.xml` is ever written.

The only reliable community fix is to **disable the E-cores in BIOS** (or
`bcdedit /set numproc 8`) — both of which remove cores from the whole OS. On
locked OEM BIOSes (e.g. HP OMEN) you can't even do the former, and neither is
acceptable if you don't want to cripple your CPU for everything else.

## Root cause (confirmed by instrumentation)

Two things happen together, and a fix has to address **both**:

1. **Count** — the engine sizes internal structures from the reported logical
   processor count (it calls `GetSystemInfo`, `GetLogicalProcessorInformation`,
   `GetLogicalProcessorInformationEx(RelationProcessorCore)`, and the same via
   `ntdll!NtQuerySystemInformation`).
2. **Execution** — the engine then calls **`SetThreadAffinityMask(thread,
   0xFFFFFFFF)`**, i.e. it actively spreads its own worker threads across **all**
   cores including the E-cores, and its load barrier waits on those threads.

On a hybrid CPU the workers land on E-cores and the load barrier never
completes. "Disable E-cores in BIOS" works because it removes both the count and
the E-cores from execution at once.

### Why the obvious attempts fail

- **Clamping only the reported count** (a plain CPU-count spoof) leaves the
  workers running on E-cores → still hangs.
- **Setting the process affinity externally** (Process Lasso, a launcher
  wrapper, `start /affinity`, launcher-inherited affinity) fails because the
  game **overrides it** with its own `SetThreadAffinityMask(0xFFFFFFFF)` after
  launch.

## What this does

A `dinput8.dll` proxy loaded into `GRW.exe` (which statically imports it, so our
`DllMain` runs before the engine counts CPUs) installs in-process inline hooks
(via [MinHook](https://github.com/TsudaKageyu/minhook)) that, **for this process
only**, make it behave as if it had `MAX_CORES` logical processors (default 8 =
the P-core count):

| Hooked | Effect |
|---|---|
| `GetProcessAffinityMask` | reports `0xFF` (the P-cores) |
| `SetProcessAffinityMask`, `SetThreadAffinityMask` | the requested mask is AND-ed into `0xFF` — **this is the key**: the game can no longer put its threads on the E-cores |
| `SetThreadIdealProcessor[Ex]` | ideal CPU clamped to 0..7 |
| `ntdll!NtSetInformationProcess(ProcessAffinityMask)` | forced to `0xFF` (the ntdll layer of the same) |
| `GetSystemInfo`, `GetNativeSystemInfo`, `GetActiveProcessorCount`, `GetMaximumProcessorCount`, `GetActiveProcessorGroupCount` | reported count clamped to 8 |
| `GetLogicalProcessorInformation`, `...Ex` | topology trimmed to CPUs 0..7 |
| `ntdll!NtQuerySystemInformation` (`SystemBasicInformation`, `...LogicalProcessorInformation`) | the direct-call path, clamped too |

The genuine DirectInput8 exports are forwarded to the real system DLL
(`dinput8_real.dll`, placed by `install.ps1`), so input is unaffected.

This reproduces exactly what "E-cores disabled in BIOS" achieves — the game sees
8 CPUs and only ever runs on the P-cores — **but every real core stays online
for the rest of the system, and nothing is changed permanently.**

### Anti-tamper

Easy Anti-Cheat was removed from Wildlands in the August 2026 update; the old
"untrusted file" DLL block was EAC, not Denuvo. Only Denuvo *Anti-Tamper* (DRM)
remains, and it does not checksum kernel32 or block an in-process proxy DLL that
hooks Win32 APIs. The existing Wildlands mod scene already loads `dinput8` /
`winmm` proxies under Denuvo, so this approach is safe here.

---

## Prebuilt DLL

A ready-to-use 64-bit build is committed at **`dist/dinput8.dll`** (MinGW-w64
gcc 15.2 + MinHook). To just use the fix, skip the build and run
`scripts\install.ps1` — it picks up `dist\dinput8.dll` automatically.

## Build

Requires **CMake 3.16+** and **either** the MSVC toolchain (Visual Studio /
Build Tools, x64) **or** a MinGW-w64 `gcc`. First build needs internet (MinHook
is fetched by CMake). Must be a **64-bit** build.

```bat
scripts\build.bat
```
or:
```bat
cmake -S . -B build -G "MinGW Makefiles"   REM or a VS generator
cmake --build build --config Release
```
Output: `build\dinput8.dll` (MinGW) or `build\Release\dinput8.dll` (MSVC).

> No compiler? `scoop install gcc cmake`, or `winget install Kitware.CMake` +
> the VS Build Tools "Desktop development with C++" workload.

## Install

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```
Copies `dinput8_real.dll` (a copy of the system `dinput8.dll`) and the proxy
`dinput8.dll` into the game folder. Override the location with
`-GameDir "<folder containing GRW.exe>"`. Then launch Wildlands normally via
Ubisoft Connect.

## Verify / tune

- After a launch, `corespoof.log` in the game folder shows `hooks=ENABLED` and,
  e.g., `SetThreadAffinityMask requested=0xFFFFFFFF forced=0xFF` — proof the game
  tried to spread onto all cores and was kept on the P-cores.
- Success = the game loads past "LADE" into the menu and `GamerProfile.xml`
  appears under the Ubisoft `savegames` folder.
- Change the reported count without rebuilding: `setx GRW_MAX_CORES 12` then
  relaunch (`8` is the tested default = the P-core count).

## Uninstall

```powershell
powershell -ExecutionPolicy Bypass -File scripts\uninstall.ps1
```

## Troubleshooting

- **No `corespoof.log`** → the proxy didn't load. Confirm `dinput8.dll` sits next
  to the `GRW.exe` that actually runs. If your build doesn't import `dinput8`,
  rebuild the proxy as `winmm.dll` / `version.dll` (rename `OUTPUT_NAME` and the
  `.def` forward target).
- **Loads but crashes in-game** → try a lower `GRW_MAX_CORES` (e.g. 6), or
  uncomment a proactive whole-process pin in `DllMain`.
- **Input dead** → make sure `dinput8_real.dll` exists (install.ps1 creates it).

## Layout

```
src/dllmain.c       Proxy + inline hooks (MinHook): affinity forcing + count/topology clamp.
src/dinput8.def     Export forwarders to dinput8_real.dll.
CMakeLists.txt      Build (fetches MinHook).
scripts/            build.bat, install.ps1, uninstall.ps1.
dist/dinput8.dll    Prebuilt 64-bit proxy.
```

## Credits

Diagnosis and design assisted by Claude (Opus + Fable). The count-spoof lineage
(`DOW2CoreFix` → `SpaceMarineCoreFix` → `CPUCoreCountFix`) informed the count
half; the decisive addition here is intercepting the game's own affinity calls.

## License

MIT — see `LICENSE`.
