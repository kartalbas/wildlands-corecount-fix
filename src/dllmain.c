/*
 * wildlands-corecount-fix - dllmain.c   (v3)
 *
 * A drop-in "dinput8.dll" proxy that makes Tom Clancy's Ghost Recon Wildlands
 * (GRW.exe) load on modern Intel hybrid CPUs (P-core + E-core) WITHOUT
 * disabling, parking, or reducing any real CPU core. Every physical core stays
 * fully online for Windows and every other process; only GRW.exe is affected.
 *
 * Why v1/v2 were not enough
 * -------------------------
 * v1 clamped GetSystemInfo / GetActiveProcessorCount / ...; v2 additionally
 * trimmed GetLogicalProcessorInformation[Ex]. The game still dead-locked at the
 * "LADE" screen. Analysis: AnvilNext's load-time job system needs BOTH halves of
 * what "disable E-cores in BIOS" really does, at the same time:
 *
 *   (1) COUNT: the reported number of logical processors must be low; and
 *   (2) EXECUTION + INDEX: the game's own threads must actually run on
 *       processor numbers 0..N-1, because its load barrier is indexed by the
 *       LIVE processor number (GetCurrentProcessorNumber / x2APIC), not a loop
 *       counter. If a worker runs on processor 15, it signals slot 15, and a
 *       barrier sized for 8 slots never completes.
 *
 * Clamping the count alone (v1/v2) leaves workers running on E-cores (procs
 * 8-23). Pinning affinity alone leaves the count at 24. External affinity also
 * failed because the game RE-SETS its own affinity to all cores. So v3:
 *
 *   - forces every affinity query/set for this process to the low 8 CPUs
 *     (GetProcessAffinityMask, Set/GetThreadAffinityMask, SetProcessAffinityMask,
 *      NtSetInformationProcess) -- keeps the game ON P-cores and stops it from
 *      spreading back onto E-cores;
 *   - clamps GetCurrentProcessorNumber[Ex] / RtlGetCurrentProcessorNumber into
 *     0..7 so the per-core index can never exceed the barrier size;
 *   - keeps the v2 count/topology clamps, and adds the ntdll direct-call path
 *     (NtQuerySystemInformation) in case the engine bypasses kernel32;
 *   - instruments CreateThread (a worker-thread census) and logs the affinity
 *     masks and NtQuerySystemInformation classes, so one run tells us exactly
 *     which mechanism is load-bearing.
 *
 * Reported count target: MAX_CORES logical processors (default 8 = the P-core
 * count / the known-good E-cores-disabled topology). Override with GRW_MAX_CORES.
 *
 * Loads via GRW.exe's static dinput8 import; forwards real DirectInput8 to
 * dinput8_real.dll (src/dinput8.def). Safe under Denuvo (EAC was removed).
 * Reversible: delete the two DLLs from the game folder.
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
/* Append-only file logger with a total-line cap so a busy run can't produce  */
/* a gigantic file. Writes "corespoof.log" next to this DLL.                  */
/* ------------------------------------------------------------------------- */
static volatile LONG g_log_lines = 0;

static void log_line(const char *fmt, ...)
{
    if (InterlockedIncrement(&g_log_lines) > 6000)
        return;

    char module_path[MAX_PATH];
    DWORD n = GetModuleFileNameA(g_self, module_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return;
    char *sep = strrchr(module_path, '\\');
    if (!sep) return;
    sep[1] = '\0';

    char log_path[MAX_PATH];
    if (snprintf(log_path, sizeof(log_path), "%scorespoof.log", module_path) < 0)
        return;
    FILE *f = fopen(log_path, "a");
    if (!f) return;

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* Log the first `cap` times a given call site fires (bounds high-frequency
 * hooks). Returns the 1-based call index. */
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
typedef DWORD     (WINAPI *pfn_GetCurrentProcessorNumber)(void);
typedef void      (WINAPI *pfn_GetCurrentProcessorNumberEx)(PPROCESSOR_NUMBER);
typedef HANDLE    (WINAPI *pfn_CreateThread)(LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD);
typedef LONG      (WINAPI *pfn_NtQSI)(ULONG, PVOID, ULONG, PULONG);            /* NtQuerySystemInformation */
typedef LONG      (WINAPI *pfn_NtSIP)(HANDLE, ULONG, PVOID, ULONG);           /* NtSetInformationProcess */
typedef DWORD     (WINAPI *pfn_RtlGetCurrentProcessorNumber)(void);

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
static pfn_GetCurrentProcessorNumber    real_GetCurrentProcessorNumber;
static pfn_GetCurrentProcessorNumberEx  real_GetCurrentProcessorNumberEx;
static pfn_CreateThread                 real_CreateThread;
static pfn_NtQSI                        real_NtQSI;
static pfn_NtSIP                        real_NtSIP;
static pfn_RtlGetCurrentProcessorNumber real_RtlGetCurrentProcessorNumber;

/* Call counters (for capped logging / census). */
static volatile LONG c_GSI, c_GNSI, c_GAPC, c_GMPC, c_GAPGC, c_GLPI, c_GLPIEx,
                     c_GPAM, c_SPAM, c_STAM, c_STIP, c_STIPEx, c_GCPN, c_GCPNEx,
                     c_CreateThread, c_NtQSI, c_NtSIP, c_RtlGCPN;

static DWORD clamp_cores(DWORD v) { return (v > g_max_cores) ? g_max_cores : v; }
static DWORD clamp_index(DWORD n) { return (n > g_max_cores - 1) ? (n & (g_max_cores - 1 ? g_max_cores - 1 : 0)) : n; }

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
    if (!ok || !buf || !len) {
        if (n == 1) log_line("  >> engine called GetLogicalProcessorInformation (sizing/failed)");
        return ok;
    }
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
    if (n <= 3) log_line("  >> GetLogicalProcessorInformation data: %lu -> %lu entries", (unsigned long)count, (unsigned long)w);
    return TRUE;
}

static BOOL WINAPI hook_GLPIEx(LOGICAL_PROCESSOR_RELATIONSHIP rel, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buf, PDWORD len)
{
    BOOL ok = real_GLPIEx(rel, buf, len);
    LONG n = InterlockedIncrement(&c_GLPIEx);
    if (!ok || !buf || !len) {
        if (n <= 3) log_line("  >> engine called GetLogicalProcessorInformationEx (rel=%d, sizing/failed)", (int)rel);
        return ok;
    }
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
    if (n <= 3) log_line("  >> GetLogicalProcessorInformationEx data (rel=%d): dropped %lu core record(s)", (int)rel, (unsigned long)dropped);
    return TRUE;
}

/* ========================================================================= */
/* AFFINITY: keep this process' threads on CPUs 0..MAX_CORES-1, and stop the   */
/* game from resetting itself back onto the E-cores.                          */
/* ========================================================================= */
static BOOL WINAPI hook_GetProcessAffinityMask(HANDLE h, PDWORD_PTR proc, PDWORD_PTR sys)
{
    BOOL ok = real_GetProcessAffinityMask(h, proc, sys);
    ULONG_PTR keep = core_keepmask();
    if (proc) *proc = keep;
    if (sys)  *sys  = keep;
    note(&c_GPAM, 20, "  >> GetProcessAffinityMask -> 0x%zX (was reporting full set)", (size_t)keep);
    return ok ? TRUE : TRUE; /* report the clamped view even if the real call failed */
}
static BOOL WINAPI hook_SetProcessAffinityMask(HANDLE h, DWORD_PTR mask)
{
    ULONG_PTR keep = core_keepmask();
    DWORD_PTR m = (DWORD_PTR)(mask & keep);
    if (m == 0) m = (DWORD_PTR)keep;
    note(&c_SPAM, 20, "  >> SetProcessAffinityMask requested=0x%zX forced=0x%zX", (size_t)mask, (size_t)m);
    return real_SetProcessAffinityMask(h, m);
}
static DWORD_PTR WINAPI hook_SetThreadAffinityMask(HANDLE h, DWORD_PTR mask)
{
    ULONG_PTR keep = core_keepmask();
    DWORD_PTR m = (DWORD_PTR)(mask & keep);
    if (m == 0) m = (DWORD_PTR)keep;
    note(&c_STAM, 100, "  >> SetThreadAffinityMask requested=0x%zX forced=0x%zX ret=%p",
         (size_t)mask, (size_t)m, __builtin_return_address(0));
    return real_SetThreadAffinityMask(h, m);
}
static DWORD WINAPI hook_SetThreadIdealProcessor(HANDLE h, DWORD idp)
{
    DWORD v = (idp >= 64) ? idp /* MAXIMUM_PROCESSORS query sentinel: pass through */
                          : (idp > g_max_cores - 1 ? g_max_cores - 1 : idp);
    note(&c_STIP, 50, "  >> SetThreadIdealProcessor requested=%lu forced=%lu", (unsigned long)idp, (unsigned long)v);
    return real_SetThreadIdealProcessor(h, v);
}
static BOOL WINAPI hook_SetThreadIdealProcessorEx(HANDLE h, PPROCESSOR_NUMBER ideal, PPROCESSOR_NUMBER prev)
{
    PROCESSOR_NUMBER local;
    if (ideal) {
        local = *ideal;
        local.Group = 0;
        if (local.Number > (BYTE)(g_max_cores - 1)) local.Number = (BYTE)(g_max_cores - 1);
    }
    note(&c_STIPEx, 50, "  >> SetThreadIdealProcessorEx clamped");
    return real_SetThreadIdealProcessorEx(h, ideal ? &local : NULL, prev);
}

/* ========================================================================= */
/* PER-CORE INDEX: clamp the live processor number into 0..MAX_CORES-1.        */
/* Called extremely often -> log only the first time.                         */
/* ========================================================================= */
static DWORD WINAPI hook_GetCurrentProcessorNumber(void)
{
    note(&c_GCPN, 1, "  >> engine called GetCurrentProcessorNumber (clamped to 0..%lu)", (unsigned long)(g_max_cores - 1));
    return clamp_index(real_GetCurrentProcessorNumber());
}
static void WINAPI hook_GetCurrentProcessorNumberEx(PPROCESSOR_NUMBER p)
{
    real_GetCurrentProcessorNumberEx(p);
    if (p) { p->Group = 0; if (p->Number > (BYTE)(g_max_cores - 1)) p->Number = (BYTE)(p->Number & (g_max_cores - 1)); }
    note(&c_GCPNEx, 1, "  >> engine called GetCurrentProcessorNumberEx (clamped)");
}
static DWORD WINAPI hook_RtlGetCurrentProcessorNumber(void)
{
    note(&c_RtlGCPN, 1, "  >> engine called ntdll!RtlGetCurrentProcessorNumber (clamped)");
    return clamp_index(real_RtlGetCurrentProcessorNumber());
}

/* ========================================================================= */
/* WORKER-THREAD CENSUS (decisive): how many threads does the engine spawn?    */
/* ~8 => count-spoof reached it; ~24 => it still sees all cores somewhere.     */
/* ========================================================================= */
static HANDLE WINAPI hook_CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack,
                                       LPTHREAD_START_ROUTINE start, LPVOID param,
                                       DWORD flags, LPDWORD tid)
{
    LONG n = InterlockedIncrement(&c_CreateThread);
    if (n <= 150) log_line("  CreateThread #%ld start=%p", (long)n, (void *)start);
    return real_CreateThread(sa, stack, start, param, flags, tid);
}

/* ========================================================================= */
/* ntdll direct-call path (bypasses kernel32).                                */
/* ========================================================================= */

/* SYSTEM_BASIC_INFORMATION (x64 layout). Only the tail two fields matter. */
typedef struct _SBI {
    ULONG     Reserved;
    ULONG     TimerResolution;
    ULONG     PageSize;
    ULONG     NumberOfPhysicalPages;
    ULONG     LowestPhysicalPageNumber;
    ULONG     HighestPhysicalPageNumber;
    ULONG     AllocationGranularity;
    ULONG_PTR MinimumUserModeAddress;
    ULONG_PTR MaximumUserModeAddress;
    ULONG_PTR ActiveProcessorsAffinityMask;
    CCHAR     NumberOfProcessors;
} SBI;

#define SYS_BASIC_INFO       0
#define SYS_LPI              73
#define SYS_LPI_AND_GROUP    107
#define SYS_CPU_SET_INFO     175

static LONG WINAPI hook_NtQSI(ULONG cls, PVOID buf, ULONG len, PULONG retlen)
{
    LONG st = real_NtQSI(cls, buf, len, retlen);

    /* Log the first time each class id is seen (bounded). */
    note(&c_NtQSI, 200, "  ntdll!NtQuerySystemInformation class=%lu status=0x%lX", (unsigned long)cls, (unsigned long)st);

    if (st == 0 /* STATUS_SUCCESS */ && buf) {
        if (cls == SYS_BASIC_INFO && len >= sizeof(SBI)) {
            SBI *sbi = (SBI *)buf;
            if ((DWORD)(unsigned char)sbi->NumberOfProcessors > g_max_cores)
                sbi->NumberOfProcessors = (CCHAR)g_max_cores;
            sbi->ActiveProcessorsAffinityMask = core_keepmask();
        }
        /* SYS_LPI / SYS_LPI_AND_GROUP arrive here too if the engine skips
         * kernel32; the kernel32 GLPI/GLPIEx hooks already forward to these,
         * but if called directly we still want them trimmed. They share the
         * same buffer format, so reuse the trimming by delegating:            */
        else if (cls == SYS_LPI) {
            /* Same record layout as GetLogicalProcessorInformation. */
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

#define PROC_AFFINITY_MASK_CLASS 21   /* ProcessAffinityMask */

static LONG WINAPI hook_NtSIP(HANDLE proc, ULONG cls, PVOID info, ULONG len)
{
    if (cls == PROC_AFFINITY_MASK_CLASS && info && len >= sizeof(ULONG_PTR)) {
        ULONG_PTR keep = core_keepmask();
        ULONG_PTR m = (*(ULONG_PTR *)info) & keep;
        if (m == 0) m = keep;
        note(&c_NtSIP, 20, "  ntdll!NtSetInformationProcess(ProcessAffinityMask) forced=0x%zX", (size_t)m);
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
    log_line("  hook %-32s created", name);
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
    /* Affinity */
    ok &= hook_api(L"kernel32", "GetProcessAffinityMask",   (LPVOID)hook_GetProcessAffinityMask,   (LPVOID *)&real_GetProcessAffinityMask);
    ok &= hook_api(L"kernel32", "SetProcessAffinityMask",   (LPVOID)hook_SetProcessAffinityMask,   (LPVOID *)&real_SetProcessAffinityMask);
    ok &= hook_api(L"kernel32", "SetThreadAffinityMask",    (LPVOID)hook_SetThreadAffinityMask,    (LPVOID *)&real_SetThreadAffinityMask);
    ok &= hook_api(L"kernel32", "SetThreadIdealProcessor",  (LPVOID)hook_SetThreadIdealProcessor,  (LPVOID *)&real_SetThreadIdealProcessor);
    ok &= hook_api(L"kernel32", "SetThreadIdealProcessorEx",(LPVOID)hook_SetThreadIdealProcessorEx,(LPVOID *)&real_SetThreadIdealProcessorEx);
    /* Per-core index */
    ok &= hook_api(L"kernel32", "GetCurrentProcessorNumber",   (LPVOID)hook_GetCurrentProcessorNumber,   (LPVOID *)&real_GetCurrentProcessorNumber);
    ok &= hook_api(L"kernel32", "GetCurrentProcessorNumberEx", (LPVOID)hook_GetCurrentProcessorNumberEx, (LPVOID *)&real_GetCurrentProcessorNumberEx);
    /* Census */
    ok &= hook_api(L"kernel32", "CreateThread", (LPVOID)hook_CreateThread, (LPVOID *)&real_CreateThread);
    /* ntdll direct path (best-effort: don't fail the whole install if missing) */
    hook_api(L"ntdll", "NtQuerySystemInformation",  (LPVOID)hook_NtQSI, (LPVOID *)&real_NtQSI);
    hook_api(L"ntdll", "NtSetInformationProcess",   (LPVOID)hook_NtSIP, (LPVOID *)&real_NtSIP);
    hook_api(L"ntdll", "RtlGetCurrentProcessorNumber", (LPVOID)hook_RtlGetCurrentProcessorNumber, (LPVOID *)&real_RtlGetCurrentProcessorNumber);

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
            log_line("attach: reporting max_cores=%lu, affinity forced to low %lu CPUs, hooks=%s",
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
