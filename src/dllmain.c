/*
 * wildlands-corecount-fix - dllmain.c   (v4)
 *
 * A drop-in "dinput8.dll" proxy that makes Tom Clancy's Ghost Recon Wildlands
 * (GRW.exe) load on modern Intel hybrid CPUs (P-core + E-core) WITHOUT
 * disabling, parking, or reducing any real CPU core. Every physical core stays
 * fully online for Windows and every other process; only GRW.exe is affected.
 *
 * What actually fixes it (confirmed by instrumentation)
 * -----------------------------------------------------
 * AnvilNext's load-time job system needs BOTH halves of what "disable E-cores in
 * BIOS" really does, at once:
 *   (1) COUNT  - the reported number of logical processors must be low; and
 *   (2) EXECUTION - the game's OWN threads must actually run on the low CPUs.
 *
 * The engine calls SetThreadAffinityMask with 0xFFFFFFFF, i.e. it actively
 * spreads its workers across ALL cores including the E-cores, and its load
 * barrier waits on those threads. That is why clamping the count alone (v1/v2)
 * was not enough, and why an EXTERNAL affinity pin failed (the game overrode it).
 *
 * v4 therefore:
 *   - forces every affinity query/set for this process into the low MAX_CORES
 *     CPUs -- keeping the game ON the P-cores and stopping it from spreading
 *     back onto the E-cores (GetProcessAffinityMask, Set{Process,Thread}Affinity
 *     Mask, ntdll!NtSetInformationProcess);
 *   - clamps the reported logical-processor COUNT and TOPOLOGY to MAX_CORES
 *     (GetSystemInfo/..., GetLogicalProcessorInformation[Ex], and the ntdll
 *     direct-call path NtQuerySystemInformation);
 *   - keeps logging light (first-occurrence only) so the hot init path is not
 *     slowed and so nothing is clobbered.
 *
 * Note vs. v3: v3 additionally clamped GetCurrentProcessorNumber to 0..7. With
 * the affinity forcing above, the OS already returns 0..7 for the game's
 * threads, so that clamp was redundant AND its collision behaviour ("n & 7" for
 * a straggler still on an E-core) could corrupt per-CPU indexing under heavy
 * load (in-game benchmark crash). v4 removes it and relies on affinity.
 *
 * Reported target: MAX_CORES logical processors (default 8 = the P-core count /
 * the known-good E-cores-disabled topology). Override with GRW_MAX_CORES.
 *
 * Loads via GRW.exe's static dinput8 import; forwards real DirectInput8 to
 * dinput8_real.dll (src/dinput8.def). Safe under Denuvo (EAC was removed).
 * Reversible: delete the two DLLs from the game folder (uninstall.ps1).
 */

#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>

#include "MinHook.h"

static DWORD     g_max_cores = 8;
static HMODULE   g_self = NULL;

static ULONG_PTR core_keepmask(void)
{
    if (g_max_cores >= (DWORD)(sizeof(ULONG_PTR) * 8))
        return ~(ULONG_PTR)0;
    return ((ULONG_PTR)1 << g_max_cores) - 1;
}

static DWORD popcount_ptr(ULONG_PTR x)
{
    DWORD c = 0;
    while (x) { c += (DWORD)(x & 1u); x >>= 1; }
    return c;
}

/* ------------------------------------------------------------------------- */
/* Light append-only logger (bounded).                                        */
/* ------------------------------------------------------------------------- */
static volatile LONG g_log_lines = 0;

static void log_line(const char *fmt, ...)
{
    if (InterlockedIncrement(&g_log_lines) > 400)
        return;

    char module_path[MAX_PATH];
    DWORD n = GetModuleFileNameA(g_self, module_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    char *sep = strrchr(module_path, '\\');
    if (!sep) return;
    sep[1] = '\0';

    char log_path[MAX_PATH];
    if (snprintf(log_path, sizeof(log_path), "%scorespoof.log", module_path) < 0) return;
    FILE *f = fopen(log_path, "a");
    if (!f) return;

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* Log only the first `cap` firings of a call site. */
static LONG note(volatile LONG *counter, LONG cap, const char *fmt, ...)
{
    LONG idx = InterlockedIncrement(counter);
    if (idx <= cap) {
        char buf[256];
        va_list ap; va_start(ap, fmt);
        _vsnprintf(buf, sizeof(buf) - 1, fmt, ap); buf[sizeof(buf) - 1] = '\0';
        va_end(ap);
        log_line("%s", buf);
    }
    return idx;
}

/* ========================================================================= */
/* Real function pointers.                                                    */
/* ========================================================================= */
typedef void      (WINAPI *pfn_GetSystemInfo)(LPSYSTEM_INFO);
typedef DWORD     (WINAPI *pfn_GetActiveProcessorCount)(WORD);
typedef DWORD     (WINAPI *pfn_GetMaximumProcessorCount)(WORD);
typedef WORD      (WINAPI *pfn_GetActiveProcessorGroupCount)(void);
typedef BOOL      (WINAPI *pfn_GLPI)(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION, PDWORD);
typedef BOOL      (WINAPI *pfn_GLPIEx)(LOGICAL_PROCESSOR_RELATIONSHIP, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, PDWORD);
typedef BOOL      (WINAPI *pfn_GetProcessAffinityMask)(HANDLE, PDWORD_PTR, PDWORD_PTR);
typedef BOOL      (WINAPI *pfn_SetProcessAffinityMask)(HANDLE, DWORD_PTR);
typedef DWORD_PTR (WINAPI *pfn_SetThreadAffinityMask)(HANDLE, DWORD_PTR);
typedef DWORD     (WINAPI *pfn_SetThreadIdealProcessor)(HANDLE, DWORD);
typedef BOOL      (WINAPI *pfn_SetThreadIdealProcessorEx)(HANDLE, PPROCESSOR_NUMBER, PPROCESSOR_NUMBER);
typedef HANDLE    (WINAPI *pfn_CreateThread)(LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD);
typedef LONG      (WINAPI *pfn_NtQSI)(ULONG, PVOID, ULONG, PULONG);
typedef LONG      (WINAPI *pfn_NtSIP)(HANDLE, ULONG, PVOID, ULONG);

static pfn_GetSystemInfo                real_GetSystemInfo;
static pfn_GetSystemInfo                real_GetNativeSystemInfo;
static pfn_GetActiveProcessorCount      real_GetActiveProcessorCount;
static pfn_GetMaximumProcessorCount     real_GetMaximumProcessorCount;
static pfn_GetActiveProcessorGroupCount real_GetActiveProcessorGroupCount;
static pfn_GLPI                         real_GLPI;
static pfn_GLPIEx                       real_GLPIEx;
static pfn_GetProcessAffinityMask       real_GetProcessAffinityMask;
static pfn_SetProcessAffinityMask       real_SetProcessAffinityMask;
static pfn_SetThreadAffinityMask        real_SetThreadAffinityMask;
static pfn_SetThreadIdealProcessor      real_SetThreadIdealProcessor;
static pfn_SetThreadIdealProcessorEx    real_SetThreadIdealProcessorEx;
static pfn_CreateThread                 real_CreateThread;
static pfn_NtQSI                        real_NtQSI;
static pfn_NtSIP                        real_NtSIP;

static volatile LONG c_GSI, c_GNSI, c_GAPC, c_GMPC, c_GAPGC, c_GLPI, c_GLPIEx,
                     c_GPAM, c_SPAM, c_STAM, c_STIP, c_STIPEx, c_CreateThread;

static DWORD clamp_cores(DWORD v) { return (v > g_max_cores) ? g_max_cores : v; }

/* ========================================================================= */
/* COUNT clamps.                                                              */
/* ========================================================================= */
static void WINAPI hook_GetSystemInfo(LPSYSTEM_INFO si)
{
    real_GetSystemInfo(si);
    if (si && si->dwNumberOfProcessors > g_max_cores) si->dwNumberOfProcessors = g_max_cores;
    note(&c_GSI, 1, "  >> engine called GetSystemInfo");
}
static void WINAPI hook_GetNativeSystemInfo(LPSYSTEM_INFO si)
{
    real_GetNativeSystemInfo(si);
    if (si && si->dwNumberOfProcessors > g_max_cores) si->dwNumberOfProcessors = g_max_cores;
    note(&c_GNSI, 1, "  >> engine called GetNativeSystemInfo");
}
static DWORD WINAPI hook_GetActiveProcessorCount(WORD g)
{
    note(&c_GAPC, 1, "  >> engine called GetActiveProcessorCount");
    return clamp_cores(real_GetActiveProcessorCount(g));
}
static DWORD WINAPI hook_GetMaximumProcessorCount(WORD g)
{
    note(&c_GMPC, 1, "  >> engine called GetMaximumProcessorCount");
    return clamp_cores(real_GetMaximumProcessorCount(g));
}
static WORD WINAPI hook_GetActiveProcessorGroupCount(void)
{
    (void)real_GetActiveProcessorGroupCount;
    note(&c_GAPGC, 1, "  >> engine called GetActiveProcessorGroupCount");
    return 1;
}

/* ========================================================================= */
/* TOPOLOGY trims (keep only CPUs 0..MAX_CORES-1).                            */
/* ========================================================================= */
static BOOL WINAPI hook_GLPI(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION buf, PDWORD len)
{
    BOOL ok = real_GLPI(buf, len);
    LONG n = InterlockedIncrement(&c_GLPI);
    if (!ok || !buf || !len) return ok;
    ULONG_PTR keep = core_keepmask();
    DWORD count = *len / (DWORD)sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION), w = 0;
    for (DWORD r = 0; r < count; r++) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION e = buf[r];
        e.ProcessorMask &= keep;
        if (e.ProcessorMask == 0 && (e.Relationship == RelationProcessorCore || e.Relationship == RelationCache))
            continue;
        buf[w++] = e;
    }
    *len = w * (DWORD)sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
    if (n == 1) log_line("  >> GetLogicalProcessorInformation trimmed %lu -> %lu entries", (unsigned long)count, (unsigned long)w);
    return TRUE;
}

static BOOL WINAPI hook_GLPIEx(LOGICAL_PROCESSOR_RELATIONSHIP rel, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buf, PDWORD len)
{
    BOOL ok = real_GLPIEx(rel, buf, len);
    LONG n = InterlockedIncrement(&c_GLPIEx);
    if (!ok || !buf || !len) return ok;
    ULONG_PTR keep = core_keepmask();
    BYTE *base = (BYTE *)buf;
    DWORD total = *len, roff = 0, woff = 0, dropped = 0;
    while (roff < total) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *rec = (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(base + roff);
        DWORD size = rec->Size;
        if (size == 0 || roff + size > total) break;
        BOOL keepRec = TRUE;
        if (rec->Relationship == RelationProcessorCore) {
            ULONG_PTR any = 0;
            for (WORD g = 0; g < rec->Processor.GroupCount; g++) { rec->Processor.GroupMask[g].Mask &= keep; any |= rec->Processor.GroupMask[g].Mask; }
            if (any == 0) keepRec = FALSE;
        } else if (rec->Relationship == RelationGroup) {
            for (WORD g = 0; g < rec->Group.ActiveGroupCount; g++) {
                rec->Group.GroupInfo[g].ActiveProcessorMask &= keep;
                DWORD pc = popcount_ptr(rec->Group.GroupInfo[g].ActiveProcessorMask);
                rec->Group.GroupInfo[g].ActiveProcessorCount = (BYTE)pc;
                rec->Group.GroupInfo[g].MaximumProcessorCount = (BYTE)pc;
            }
        }
        if (keepRec) { if (woff != roff) memmove(base + woff, base + roff, size); woff += size; }
        else dropped++;
        roff += size;
    }
    *len = woff;
    if (n == 1) log_line("  >> GetLogicalProcessorInformationEx dropped %lu core record(s)", (unsigned long)dropped);
    return TRUE;
}

/* ========================================================================= */
/* AFFINITY: keep this process' threads on CPUs 0..MAX_CORES-1 and stop the    */
/* game from resetting itself back onto the E-cores. This is the key fix.      */
/* ========================================================================= */
static BOOL WINAPI hook_GetProcessAffinityMask(HANDLE h, PDWORD_PTR proc, PDWORD_PTR sys)
{
    BOOL ok = real_GetProcessAffinityMask(h, proc, sys);
    ULONG_PTR keep = core_keepmask();
    if (proc) *proc = keep;
    if (sys)  *sys  = keep;
    note(&c_GPAM, 3, "  >> GetProcessAffinityMask -> 0x%zX", (size_t)keep);
    (void)ok;
    return TRUE;
}
static BOOL WINAPI hook_SetProcessAffinityMask(HANDLE h, DWORD_PTR mask)
{
    ULONG_PTR keep = core_keepmask();
    DWORD_PTR m = (DWORD_PTR)(mask & keep);
    if (m == 0) m = (DWORD_PTR)keep;
    note(&c_SPAM, 3, "  >> SetProcessAffinityMask requested=0x%zX forced=0x%zX", (size_t)mask, (size_t)m);
    return real_SetProcessAffinityMask(h, m);
}
static DWORD_PTR WINAPI hook_SetThreadAffinityMask(HANDLE h, DWORD_PTR mask)
{
    ULONG_PTR keep = core_keepmask();
    DWORD_PTR m = (DWORD_PTR)(mask & keep);
    if (m == 0) m = (DWORD_PTR)keep;
    note(&c_STAM, 5, "  >> SetThreadAffinityMask requested=0x%zX forced=0x%zX", (size_t)mask, (size_t)m);
    return real_SetThreadAffinityMask(h, m);
}
static DWORD WINAPI hook_SetThreadIdealProcessor(HANDLE h, DWORD idp)
{
    DWORD v = (idp >= 64) ? idp : (idp > g_max_cores - 1 ? g_max_cores - 1 : idp);
    note(&c_STIP, 3, "  >> SetThreadIdealProcessor %lu -> %lu", (unsigned long)idp, (unsigned long)v);
    return real_SetThreadIdealProcessor(h, v);
}
static BOOL WINAPI hook_SetThreadIdealProcessorEx(HANDLE h, PPROCESSOR_NUMBER ideal, PPROCESSOR_NUMBER prev)
{
    PROCESSOR_NUMBER local;
    if (ideal) { local = *ideal; local.Group = 0; if (local.Number > (BYTE)(g_max_cores - 1)) local.Number = (BYTE)(g_max_cores - 1); }
    note(&c_STIPEx, 3, "  >> SetThreadIdealProcessorEx clamped");
    return real_SetThreadIdealProcessorEx(h, ideal ? &local : NULL, prev);
}

/* Worker-thread census (counter only; logged at a few thresholds). */
static HANDLE WINAPI hook_CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack,
                                       LPTHREAD_START_ROUTINE start, LPVOID param,
                                       DWORD flags, LPDWORD tid)
{
    LONG n = InterlockedIncrement(&c_CreateThread);
    if (n == 8 || n == 16 || n == 32 || n == 64 || n == 128 || n == 256 || n == 512)
        log_line("  worker-thread census: %ld threads created so far", (long)n);
    return real_CreateThread(sa, stack, start, param, flags, tid);
}

/* ========================================================================= */
/* ntdll direct-call path (bypasses kernel32).                                */
/* ========================================================================= */
typedef struct _SBI {
    ULONG Reserved, TimerResolution, PageSize, NumberOfPhysicalPages,
          LowestPhysicalPageNumber, HighestPhysicalPageNumber, AllocationGranularity;
    ULONG_PTR MinimumUserModeAddress, MaximumUserModeAddress, ActiveProcessorsAffinityMask;
    CCHAR NumberOfProcessors;
} SBI;

#define SYS_BASIC_INFO 0
#define SYS_LPI        73
static BOOL  g_ntqsi_seen[512];

static LONG WINAPI hook_NtQSI(ULONG cls, PVOID buf, ULONG len, PULONG retlen)
{
    LONG st = real_NtQSI(cls, buf, len, retlen);
    if (cls < 512 && !g_ntqsi_seen[cls]) { g_ntqsi_seen[cls] = TRUE; log_line("  NtQuerySystemInformation class=%lu (first seen)", (unsigned long)cls); }

    if (st == 0 && buf) {
        if (cls == SYS_BASIC_INFO && len >= sizeof(SBI)) {
            SBI *sbi = (SBI *)buf;
            if ((DWORD)(unsigned char)sbi->NumberOfProcessors > g_max_cores) sbi->NumberOfProcessors = (CCHAR)g_max_cores;
            sbi->ActiveProcessorsAffinityMask = core_keepmask();
        } else if (cls == SYS_LPI) {
            ULONG_PTR keep = core_keepmask();
            DWORD count = (retlen ? *retlen : len) / (DWORD)sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION), w = 0;
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION *a = (SYSTEM_LOGICAL_PROCESSOR_INFORMATION *)buf;
            for (DWORD r = 0; r < count; r++) {
                SYSTEM_LOGICAL_PROCESSOR_INFORMATION e = a[r];
                e.ProcessorMask &= keep;
                if (e.ProcessorMask == 0 && (e.Relationship == RelationProcessorCore || e.Relationship == RelationCache)) continue;
                a[w++] = e;
            }
            if (retlen) *retlen = w * (DWORD)sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
        }
    }
    return st;
}

#define PROC_AFFINITY_MASK_CLASS 21
static LONG WINAPI hook_NtSIP(HANDLE proc, ULONG cls, PVOID info, ULONG len)
{
    if (cls == PROC_AFFINITY_MASK_CLASS && info && len >= sizeof(ULONG_PTR)) {
        ULONG_PTR keep = core_keepmask();
        ULONG_PTR m = (*(ULONG_PTR *)info) & keep;
        if (m == 0) m = keep;
        return real_NtSIP(proc, cls, &m, (ULONG)sizeof(m));
    }
    return real_NtSIP(proc, cls, info, len);
}

/* ========================================================================= */
/* Configuration + installation.                                             */
/* ========================================================================= */
static void load_config(void)
{
    char buf[16];
    DWORD n = GetEnvironmentVariableA("GRW_MAX_CORES", buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) { int v = atoi(buf); if (v >= 1 && v <= 256) g_max_cores = (DWORD)v; }
}

static int hook_api(const wchar_t *mod, const char *name, LPVOID detour, LPVOID *real_out)
{
    MH_STATUS s = MH_CreateHookApi(mod, name, detour, real_out);
    if (s != MH_OK) { log_line("  hook %-32s FAILED (MH_STATUS=%d)", name, (int)s); return 0; }
    return 1;
}

static int install_hooks(void)
{
    if (MH_Initialize() != MH_OK) { log_line("MH_Initialize failed"); return 0; }
    int ok = 1;
    /* Count */
    ok &= hook_api(L"kernel32", "GetSystemInfo",                (LPVOID)hook_GetSystemInfo,                (LPVOID *)&real_GetSystemInfo);
    ok &= hook_api(L"kernel32", "GetNativeSystemInfo",          (LPVOID)hook_GetNativeSystemInfo,          (LPVOID *)&real_GetNativeSystemInfo);
    ok &= hook_api(L"kernel32", "GetActiveProcessorCount",      (LPVOID)hook_GetActiveProcessorCount,      (LPVOID *)&real_GetActiveProcessorCount);
    ok &= hook_api(L"kernel32", "GetMaximumProcessorCount",     (LPVOID)hook_GetMaximumProcessorCount,     (LPVOID *)&real_GetMaximumProcessorCount);
    ok &= hook_api(L"kernel32", "GetActiveProcessorGroupCount", (LPVOID)hook_GetActiveProcessorGroupCount, (LPVOID *)&real_GetActiveProcessorGroupCount);
    /* Topology */
    ok &= hook_api(L"kernel32", "GetLogicalProcessorInformation",   (LPVOID)hook_GLPI,   (LPVOID *)&real_GLPI);
    ok &= hook_api(L"kernel32", "GetLogicalProcessorInformationEx", (LPVOID)hook_GLPIEx, (LPVOID *)&real_GLPIEx);
    /* Affinity (the key fix) */
    ok &= hook_api(L"kernel32", "GetProcessAffinityMask",   (LPVOID)hook_GetProcessAffinityMask,   (LPVOID *)&real_GetProcessAffinityMask);
    ok &= hook_api(L"kernel32", "SetProcessAffinityMask",   (LPVOID)hook_SetProcessAffinityMask,   (LPVOID *)&real_SetProcessAffinityMask);
    ok &= hook_api(L"kernel32", "SetThreadAffinityMask",    (LPVOID)hook_SetThreadAffinityMask,    (LPVOID *)&real_SetThreadAffinityMask);
    ok &= hook_api(L"kernel32", "SetThreadIdealProcessor",  (LPVOID)hook_SetThreadIdealProcessor,  (LPVOID *)&real_SetThreadIdealProcessor);
    ok &= hook_api(L"kernel32", "SetThreadIdealProcessorEx",(LPVOID)hook_SetThreadIdealProcessorEx,(LPVOID *)&real_SetThreadIdealProcessorEx);
    /* Census (diagnostic) */
    ok &= hook_api(L"kernel32", "CreateThread", (LPVOID)hook_CreateThread, (LPVOID *)&real_CreateThread);
    /* ntdll direct path (best-effort) */
    hook_api(L"ntdll", "NtQuerySystemInformation", (LPVOID)hook_NtQSI, (LPVOID *)&real_NtQSI);
    hook_api(L"ntdll", "NtSetInformationProcess",  (LPVOID)hook_NtSIP, (LPVOID *)&real_NtSIP);

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) { log_line("MH_EnableHook failed"); ok = 0; }
    return ok;
}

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
            log_line("attach: max_cores=%lu, affinity forced to low %lu CPUs, hooks=%s",
                     (unsigned long)g_max_cores, (unsigned long)g_max_cores, ok ? "ENABLED" : "INCOMPLETE");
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
