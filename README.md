# wildlands-corecount-fix

A tiny `dinput8.dll` proxy that fixes **Tom Clancy's Ghost Recon Wildlands**
hanging forever on the loading screen on modern **Intel hybrid CPUs**
(P-core + E-core, e.g. Core Ultra 200 / "Arrow Lake") — **without disabling,
parking, or reducing a single real CPU core.**

All physical cores stay fully online for Windows and every other program. Only
`GRW.exe` is told a smaller logical-processor count.

---

## The problem

Wildlands' 2017 *AnvilNext* engine dead-locks during the first load ("LADE") on
CPUs with many logical processors and a hybrid P/E topology. Symptoms:

- The process runs, a 3840×2160 window appears, ~125 % CPU is burned, RAM sits
  frozen at ~1.6 GB, input is ignored, and it never reaches the menu; or it
  stalls even earlier at the splash with 0 % CPU.
- No `GamerProfile.xml` is ever written (the first load never completes).

The engine sizes an internal worker-thread pool / sync barrier from the
**reported logical-processor count**. On a Core Ultra 9 275HX that is **24**
(8 P-cores + 16 E-cores) and the load dead-locks.

## Why the usual advice is unacceptable here

The community's *reliable* fixes all **lower the reported count by removing
cores from the whole OS**:

- Disable E-cores in BIOS (HP OMEN's locked Insyde BIOS can't even do this),
- `bcdedit /set numproc 8`,
- MSConfig → "number of processors".

The requirement for this project is explicitly **not** to reduce cores.

## Why CPU affinity does *not* work

Pinning `GRW.exe` to the P-cores (even inherited at process creation, which is
all the popular "P-Cores Only" wrapper does) **does not change** what
`GetSystemInfo` / `GetActiveProcessorCount` return — they still report 24 — so
the engine still spawns 24 workers and still dead-locks. Affinity controls
*where* threads run, not *how many* the game creates.

## What this does instead

It intercepts the Win32 CPU-count APIs **inside `GRW.exe` only** and clamps their
result to `MAX_CORES` (default **8**, the P-core count / the known-good
"E-cores-disabled" topology):

| Hooked API | Behaviour |
|---|---|
| `GetSystemInfo`, `GetNativeSystemInfo` | clamp `dwNumberOfProcessors` |
| `GetActiveProcessorCount` | clamp return value |
| `GetMaximumProcessorCount` | clamp return value |
| `GetActiveProcessorGroupCount` | report a single group |

This reproduces exactly what the BIOS / `numproc` fixes achieve — the game reads
**8** — but no real core is disabled. Hooks are inline (via
[MinHook](https://github.com/TsudaKageyu/minhook)) so they catch the calls no
matter how the (Denuvo-packed) executable resolves them.

## How it loads / anti-tamper

`GRW.exe` statically imports `dinput8.dll`, so Windows maps **our** DLL from the
game folder first and runs its `DllMain` **before** the engine counts CPUs. We
forward every genuine DirectInput8 export to the real system DLL (installed
beside us as `dinput8_real.dll`), so input is unaffected.

**Easy Anti-Cheat was removed from Wildlands in the August 2026 update** — the
old "untrusted file" DLL block was EAC, not Denuvo. Only Denuvo *Anti-Tamper*
(DRM) remains, and it does not checksum kernel32 or block an in-process proxy
DLL that hooks Win32 APIs. The existing Wildlands mod scene already loads
`dinput8`/`winmm` proxies under Denuvo, so this approach is safe here.

---

## Prebuilt DLL

A ready-to-use 64-bit build is committed at **`dist/dinput8.dll`** (produced with
MinGW-w64 gcc 15.2 against MinHook). If you just want the fix, skip the build
step and run `scripts\install.ps1` — it picks up `dist\dinput8.dll`
automatically. The full build tree is also checked in under `build/` for
reference.

## Build

Requires **CMake 3.16+** and **either** the MSVC toolchain (Visual Studio /
Build Tools, x64) **or** a MinGW-w64 `gcc`. First build needs internet access
(MinHook is fetched automatically). The DLL must be **64-bit**.

```bat
scripts\build.bat
```

or manually:

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
```

Output: `build\Release\dinput8.dll` (MSVC) or `build\dinput8.dll` (MinGW).

> No compiler yet? Install one of:
> - MSVC Build Tools: `winget install Microsoft.VisualStudio.2022.BuildTools` (add the "Desktop development with C++" workload), plus `winget install Kitware.CMake`.
> - MinGW-w64: `winget install BrechtSanders.WinLibs.POSIX.UCRT` (or via MSYS2), plus CMake.

## Install

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

This copies `dinput8_real.dll` (a copy of the system `dinput8.dll`) and the
built `dinput8.dll` into the game folder. Override the folder with
`-GameDir "<path to the folder containing GRW.exe>"`.

Then launch Wildlands normally through **Ubisoft Connect**.

## Verify / tune

- After a launch attempt, read **`corespoof.log`** in the game folder. You want
  to see `hooks=ENABLED` and the hooks listed as `created`.
- Success = the ~125 % CPU spin stops, the game reaches the menu, and
  `GamerProfile.xml` is finally written (under the Ubisoft `savegames` folder).
- Try a different reported count without rebuilding:
  `setx GRW_MAX_CORES 12` (then relaunch). `8` is the safe default; `6`–`16`
  are worth trying if 8 misbehaves.

## Uninstall

```powershell
powershell -ExecutionPolicy Bypass -File scripts\uninstall.ps1
```

## Troubleshooting

- **No `corespoof.log` appears** → the proxy was not loaded. Confirm the DLL is
  next to the same `GRW.exe` that actually runs, and (in Process Explorer) that
  `dinput8.dll` is mapped from the game folder. If Wildlands does not import
  `dinput8` on your build, rebuild the proxy as `winmm.dll` or `version.dll`
  (rename `OUTPUT_NAME` and the `.def` forward target accordingly) — both are
  near-universally imported.
- **Log shows `hooks=ENABLED` but it still hangs** → the engine may read the
  topology via `GetLogicalProcessorInformationEx`. That hook is intentionally
  left out of v1 (faking its variable-length buffer is involved); add it as a
  follow-up. Also try a lower `GRW_MAX_CORES` (e.g. 6).
- **Game won't start at all / input dead** → make sure `dinput8_real.dll` exists
  in the game folder (install.ps1 creates it); without it the forwarders can't
  resolve.

## Layout

```
src/dllmain.c       The proxy + inline CPU-count hooks (MinHook).
src/dinput8.def     Export forwarders to dinput8_real.dll.
CMakeLists.txt      Build (fetches MinHook).
scripts/build.bat   Configure + build via CMake.
scripts/install.ps1 Copy the two DLLs into the game folder.
scripts/uninstall.ps1  Undo.
```

## Credits / prior art

The count-spoof approach follows the lineage of `DOW2CoreFix` →
`SpaceMarineCoreFix` → `CPUCoreCountFix`, extended here to also clamp the modern
`GetActiveProcessorCount` API (not just `GetSystemInfo`) and to default to 8.

## License

MIT — see `LICENSE`.
