/*
 * wildlands-corecount-fix - dllmain.c
 *
 * A drop-in "dinput8.dll" proxy that makes Tom Clancy's Ghost Recon Wildlands
 * (GRW.exe) believe the machine exposes only a small number of logical
 * processors -- WITHOUT disabling, parking, or reducing any real CPU core.
 *
 * The problem
 * -----------
 * Wildlands' 2017 AnvilNext engine dead-locks on the loading screen ("LADE")
 * on modern Intel hybrid CPUs (P-cores + E-cores). The engine sizes an internal
 * worker-thread pool / synchronization barrier from the *reported* logical
 * processor count. On a Core Ultra 9 275HX (8 P-cores + 16 E-cores = 24 logical
 * processors) that count is 24 and the game never finishes loading.
 *
 * The community's reliable fixes -- disable E-cores in BIOS, or
 * "bcdedit /set numproc 8", or MSConfig's "number of processors" -- all work by
 * LOWERING that reported count. Each of them, however, actually removes cores
 * from the whole operating system.
 *
 * What this does instead
 * ----------------------
 * It reproduces the exact same effect for GRW.exe ONLY, by intercepting the
 * Win32 CPU-count APIs and clamping their result to MAX_CORES (default 8).
 * Every physical core stays fully online and schedulable for Windows and for
 * every other process. Only Wildlands is told a smaller number.
 *
 * Why hooking the count works when CPU affinity did not
 * -----------------------------------------------------
 * Setting process affinity to the P-cores does NOT change what GetSystemInfo /
 * GetActiveProcessorCount return -- they still report 24 -- so the engine still
 * spawns 24 workers and still dead-locks. Clamping the reported count is what
 * the BIOS/numproc fixes really do; this DLL does the same thing, per-process.
 *
 * How it gets loaded
 * ------------------
 * GRW.exe imports dinput8.dll. Windows resolves that import from the game
 * directory first, so OUR dinput8.dll is mapped and its DllMain runs during
 * loader initialization -- before the engine ever counts CPUs. We forward all
 * genuine DirectInput8 entry points to the real system DLL, which install.ps1
 * copies next to us as "dinput8_real.dll" (see src/dinput8.def), so input keeps
 * working normally.
 *
 * Anti-tamper note
 * ----------------
 * Easy Anti-Cheat was removed from Wildlands in the August 2026 update; the old
 * "untrusted file" DLL block was EAC, not Denuvo. Only Denuvo Anti-Tamper (DRM)
 * remains. Anti-Tamper protects the game's own image and anti-debug state; it
 * does not checksum kernel32 or block an in-process proxy DLL that hooks Win32
 * APIs. The existing Wildlands mod scene already loads dinput8/winmm proxies
 * under Denuvo, so this technique is safe here.
 *
 * Reversible: delete the two DLLs from the game folder to undo (uninstall.ps1).
 */

#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>

#include "MinHook.h"

/*
 * Number of logical processors reported to the host process.
 * 8 == the P-core count of the Core Ultra 9 275HX, i.e. the same topology the
 * game sees when the E-cores are disabled in BIOS (the known-good state).
 * Override without rebuilding via the GRW_MAX_CORES environment variable.
 */
static DWORD g_max_cores = 8;

/* Handle to this module, captured in DllMain, used to locate the log file. */
static HMODULE g_self = NULL;

/* ------------------------------------------------------------------------- */
/* Minimal append-only file logger.                                          */
/* Writes "corespoof.log" next to this DLL so we can confirm, after a launch, */
/* that the proxy loaded and which hooks fired. Fails silently.              */
/* ------------------------------------------------------------------------- */
static void log_line(const char *fmt, ...)
{
    char module_path[MAX_PATH];
    DWORD n = GetModuleFileNameA(g_self, module_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return;

    /* Trim the file name, keep the trailing backslash of the directory. */
    char *last_sep = strrchr(module_path, '\\');
    if (!last_sep)
        return;
    last_sep[1] = '\0';

    char log_path[MAX_PATH];
    if (snprintf(log_path, sizeof(log_path), "%scorespoof.log", module_path) < 0)
        return;

    FILE *f = fopen(log_path, "a");
    if (!f)
        return;

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "[%02d:%02d:%02d.%03d] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);

    fputc('\n', f);
    fclose(f);
}

/* ------------------------------------------------------------------------- */
/* Real (trampoline) function pointers, filled in by MinHook.                */
/* ------------------------------------------------------------------------- */
typedef void  (WINAPI *pfn_GetSystemInfo)(LPSYSTEM_INFO);
typedef void  (WINAPI *pfn_GetNativeSystemInfo)(LPSYSTEM_INFO);
typedef DWORD (WINAPI *pfn_GetActiveProcessorCount)(WORD);
typedef DWORD (WINAPI *pfn_GetMaximumProcessorCount)(WORD);
typedef WORD  (WINAPI *pfn_GetActiveProcessorGroupCount)(void);

static pfn_GetSystemInfo               real_GetSystemInfo = NULL;
static pfn_GetNativeSystemInfo         real_GetNativeSystemInfo = NULL;
static pfn_GetActiveProcessorCount     real_GetActiveProcessorCount = NULL;
static pfn_GetMaximumProcessorCount    real_GetMaximumProcessorCount = NULL;
static pfn_GetActiveProcessorGroupCount real_GetActiveProcessorGroupCount = NULL;

/* Clamp helper. */
static DWORD clamp_cores(DWORD value)
{
    return (value > g_max_cores) ? g_max_cores : value;
}

/* ------------------------------------------------------------------------- */
/* Detours: call the genuine API, then clamp the processor count it reports.  */
/* ------------------------------------------------------------------------- */
static void WINAPI hook_GetSystemInfo(LPSYSTEM_INFO si)
{
    real_GetSystemInfo(si);
    if (si && si->dwNumberOfProcessors > g_max_cores)
        si->dwNumberOfProcessors = g_max_cores;
}

static void WINAPI hook_GetNativeSystemInfo(LPSYSTEM_INFO si)
{
    real_GetNativeSystemInfo(si);
    if (si && si->dwNumberOfProcessors > g_max_cores)
        si->dwNumberOfProcessors = g_max_cores;
}

static DWORD WINAPI hook_GetActiveProcessorCount(WORD group)
{
    /* Covers both a specific group and ALL_PROCESSOR_GROUPS (0xFFFF). */
    return clamp_cores(real_GetActiveProcessorCount(group));
}

static DWORD WINAPI hook_GetMaximumProcessorCount(WORD group)
{
    return clamp_cores(real_GetMaximumProcessorCount(group));
}

static WORD WINAPI hook_GetActiveProcessorGroupCount(void)
{
    /* Present a single processor group so the clamped count is self-consistent
     * (24 logical processors already fit in one group on this CPU, so this is
     * a no-op on the target machine, but we force it defensively). */
    (void)real_GetActiveProcessorGroupCount;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Configuration + hook installation.                                        */
/* ------------------------------------------------------------------------- */
static void load_config(void)
{
    char buf[16];
    DWORD n = GetEnvironmentVariableA("GRW_MAX_CORES", buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) {
        int v = atoi(buf);
        if (v >= 1 && v <= 256)
            g_max_cores = (DWORD)v;
    }
}

/* Create + enable one kernel32 hook, logging the outcome. */
static int hook_api(const char *name, LPVOID detour, LPVOID *real_out)
{
    MH_STATUS s = MH_CreateHookApi(L"kernel32", name, detour, real_out);
    if (s != MH_OK) {
        log_line("  hook %-32s FAILED to create (MH_STATUS=%d)", name, (int)s);
        return 0;
    }
    log_line("  hook %-32s created", name);
    return 1;
}

static int install_hooks(void)
{
    if (MH_Initialize() != MH_OK) {
        log_line("MH_Initialize failed");
        return 0;
    }

    int ok = 1;
    ok &= hook_api("GetSystemInfo",               (LPVOID)hook_GetSystemInfo,               (LPVOID *)&real_GetSystemInfo);
    ok &= hook_api("GetNativeSystemInfo",         (LPVOID)hook_GetNativeSystemInfo,         (LPVOID *)&real_GetNativeSystemInfo);
    ok &= hook_api("GetActiveProcessorCount",     (LPVOID)hook_GetActiveProcessorCount,     (LPVOID *)&real_GetActiveProcessorCount);
    ok &= hook_api("GetMaximumProcessorCount",    (LPVOID)hook_GetMaximumProcessorCount,    (LPVOID *)&real_GetMaximumProcessorCount);
    ok &= hook_api("GetActiveProcessorGroupCount",(LPVOID)hook_GetActiveProcessorGroupCount,(LPVOID *)&real_GetActiveProcessorGroupCount);

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        log_line("MH_EnableHook failed");
        ok = 0;
    }
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Entry point.                                                              */
/* We install the hooks synchronously in DLL_PROCESS_ATTACH so they are live  */
/* before the game's entry point runs and counts processors. dinput8.dll is   */
/* a static import of GRW.exe, so this DllMain executes during loader init,    */
/* ahead of the engine. (No LoadLibrary is performed here, so doing this under */
/* the loader lock is safe.)                                                   */
/* ------------------------------------------------------------------------- */
BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;

    switch (reason) {
    case DLL_PROCESS_ATTACH:
        g_self = (HMODULE)hinst;
        DisableThreadLibraryCalls(hinst);
        load_config();
        {
            int ok = install_hooks();
            log_line("attach: reporting max_cores=%lu, hooks=%s",
                     (unsigned long)g_max_cores, ok ? "ENABLED" : "INCOMPLETE");
        }
        break;

    case DLL_PROCESS_DETACH:
        MH_Uninitialize();
        break;

    default:
        break;
    }
    return TRUE;
}
