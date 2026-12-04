#include "rm.h"

int max2(int a, int b) { return a > b ? a : b; }
int min2(int a, int b) { return a < b ? a : b; }

/* ------------------------------------------------------------------------- */
/* Samples are stored in tenths. NOVAL marks a missing reading. Sampling threads write these values and
   the UI thread reads them. */

volatile LONG g_cpuLoad    = NOVAL;
volatile LONG g_cpuTemp    = NOVAL;
volatile LONG g_gpuLoad    = NOVAL;
volatile LONG g_gpuTemp    = NOVAL;
volatile LONG g_ramFree    = NOVAL;   /* GB x10 */
volatile LONG g_ramUsedPct = NOVAL;   /* % x10 */
volatile LONG g_diskFree   = NOVAL;   /* Free space on C: in tenths of a GB. */
volatile LONG g_diskUsedPct = NOVAL;  /* % x10 */
volatile LONG g_netDown    = NOVAL;   /* Mbit/s x10 */
volatile LONG g_netUp      = NOVAL;
volatile LONG g_netDownPct = NOVAL;   /* Bar length in tenths of a percent, on a logarithmic scale relative to link speed. */
volatile LONG g_netUpPct   = NOVAL;
volatile LONG g_coreCount;
volatile LONG g_coreLoad[MAX_CORES];  /* Load per logical processor in tenths of a percent. */
volatile LONG g_coreTemp[MAX_CORES];  /* Temperature per logical processor in tenths of a degree Celsius (PawnIO). */
volatile LONG g_tempSource;           /* 0 = unavailable, 1 = Intel package and cores, 2 = WMI, 3 = AMD package. */

void put(volatile LONG *dst, double v)
{
    InterlockedExchange(dst, isnan(v) ? NOVAL : (LONG)lround(v * 10.0));
}

LONG get(volatile LONG *src)
{
    return InterlockedCompareExchange(src, 0, 0);
}

/* ------------------------------------------------------------------------- */
/* CPU load and RAM */

static PDH_HQUERY   g_pdhQuery;
static PDH_HCOUNTER g_pdhCounter;
static BOOL         g_pdhOk;
static ULONGLONG    g_prevIdle, g_prevTotal;

static ULONGLONG ft2u(FILETIME f)
{
    return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

static void cpu_init(void)
{
    if (PdhOpenQueryW(NULL, 0, &g_pdhQuery) == ERROR_SUCCESS) {
        if (PdhAddEnglishCounterW(g_pdhQuery, L"\\Processor Information(_Total)\\% Processor Utility",
                                  0, &g_pdhCounter) == ERROR_SUCCESS &&
            PdhCollectQueryData(g_pdhQuery) == ERROR_SUCCESS) {
            g_pdhOk = TRUE;
        } else {
            PdhCloseQuery(g_pdhQuery);
            g_pdhQuery = NULL;
        }
    }
    FILETIME i, k, u;
    if (GetSystemTimes(&i, &k, &u)) {
        g_prevIdle  = ft2u(i);
        g_prevTotal = ft2u(k) + ft2u(u);
    }
}

static double cpu_sample(void)
{
    double fallback = NAN;
    FILETIME i, k, u;
    if (GetSystemTimes(&i, &k, &u)) {
        ULONGLONG idle = ft2u(i), total = ft2u(k) + ft2u(u);
        ULONGLONG di = idle - g_prevIdle, dt = total - g_prevTotal;
        g_prevIdle = idle;
        g_prevTotal = total;
        if (dt > 0 && di <= dt)
            fallback = 100.0 * (double)(dt - di) / (double)dt;
    }
    if (g_pdhOk) {
        PDH_FMT_COUNTERVALUE v;
        if (PdhCollectQueryData(g_pdhQuery) == ERROR_SUCCESS &&
            PdhGetFormattedCounterValue(g_pdhCounter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, NULL, &v) == ERROR_SUCCESS &&
            (v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA)) {
            double d = v.doubleValue;
            if (d < 0) d = 0;
            if (d > 100) d = 100;
            return d;
        }
    }
    return fallback;
}

static void ram_sample(void)
{
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    if (!GlobalMemoryStatusEx(&ms) || ms.ullTotalPhys == 0) {
        put(&g_ramFree, NAN);
        put(&g_ramUsedPct, NAN);
        return;
    }
    put(&g_ramFree, (double)ms.ullAvailPhys / (1024.0 * 1024.0 * 1024.0));
    put(&g_ramUsedPct, 100.0 * (double)(ms.ullTotalPhys - ms.ullAvailPhys) / (double)ms.ullTotalPhys);
}

/* Free space on the system drive. */
static void disk_sample(void)
{
    WCHAR root[MAX_PATH] = L"C:\\";
    WCHAR win[MAX_PATH];
    if (GetWindowsDirectoryW(win, MAX_PATH) >= 2 && win[1] == L':') {   /* The Windows drive, usually C:. */
        root[0] = win[0];
    }
    ULARGE_INTEGER freeToUs, total, totalFree;
    if (!GetDiskFreeSpaceExW(root, &freeToUs, &total, &totalFree) || total.QuadPart == 0) {
        put(&g_diskFree, NAN);
        put(&g_diskUsedPct, NAN);
        return;
    }
    put(&g_diskFree, (double)freeToUs.QuadPart / (1024.0 * 1024.0 * 1024.0));
    put(&g_diskUsedPct, 100.0 * (double)(total.QuadPart - totalFree.QuadPart) / (double)total.QuadPart);
}

/* ------------------------------------------------------------------------- */
/* Load per logical processor. */

typedef struct {
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
} CorePerf;
typedef LONG (WINAPI *NtQSI_fn)(int, PVOID, ULONG, PULONG);

static NtQSI_fn p_ntqsi;
static CorePerf g_prevCores[MAX_CORES], g_curCores[MAX_CORES];
static BOOL     g_coresInit;

static BOOL ntqsi_load(void)
{
    if (!p_ntqsi) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        if (nt) p_ntqsi = (NtQSI_fn)(void (*)(void))GetProcAddress(nt, "NtQuerySystemInformation");
    }
    return p_ntqsi != NULL;
}

static void cores_sample(void)
{
    if (!ntqsi_load()) return;
    ULONG len = 0;
    if (p_ntqsi(8 /* SystemProcessorPerformanceInformation */, g_curCores, sizeof g_curCores, &len) < 0)
        return;
    int n = (int)(len / sizeof(CorePerf));
    if (n > MAX_CORES) n = MAX_CORES;
    if (g_coresInit) {
        for (int i = 0; i < n; i++) {
            LONGLONG idle = g_curCores[i].IdleTime.QuadPart - g_prevCores[i].IdleTime.QuadPart;
            LONGLONG kernel = g_curCores[i].KernelTime.QuadPart - g_prevCores[i].KernelTime.QuadPart;
            LONGLONG user = g_curCores[i].UserTime.QuadPart - g_prevCores[i].UserTime.QuadPart;
            put(&g_coreLoad[i], core_load_percent(idle, kernel, user));
        }
        InterlockedExchange(&g_coreCount, n);
    }
    memcpy(g_prevCores, g_curCores, (size_t)n * sizeof(CorePerf));
    g_coresInit = TRUE;
}

/* ------------------------------------------------------------------------- */
/* Collect GPU and RAM details on a dedicated thread while the corresponding panel is open. Regular
   sampling can continue while process enumeration or PDH waits. */


CRITICAL_SECTION g_detLock;
GpuDetail        g_gpuDet;
RamDetail        g_ramDet;
volatile LONG    g_detWant;     /* 0 = none, 1 = GPU, 2 = RAM, 3 = network. */
volatile LONG    g_detSeq;      /* Incremented after each new sample. */
HANDLE           g_detEvent;    /* Wake the thread as soon as a panel opens. */

/* NtQuerySystemInformation(SystemProcessInformation) returns all process names and private working
   sets in one call, without opening individual processes. */

static BYTE  *g_procBuf;
static ULONG  g_procBufLen;

const SysProc *proc_snapshot(void)
{
    if (!ntqsi_load()) return NULL;
    for (int tries = 0; tries < 6; tries++) {
        if (!g_procBuf) {
            if (!g_procBufLen) g_procBufLen = 512 * 1024;
            g_procBuf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, g_procBufLen);
            if (!g_procBuf) { g_procBufLen = 0; return NULL; }
        }
        ULONG need = 0;
        LONG st = p_ntqsi(5 /* SystemProcessInformation */, g_procBuf, g_procBufLen, &need);
        if (st >= 0) return (const SysProc *)g_procBuf;
        if (st != (LONG)0xC0000004 /* STATUS_INFO_LENGTH_MISMATCH */) return NULL;
        HeapFree(GetProcessHeap(), 0, g_procBuf);
        g_procBuf = NULL;
        ULONG grow = g_procBufLen * 2;
        g_procBufLen = need + 128 * 1024 > grow ? need + 128 * 1024 : grow;
    }
    return NULL;
}

const SysProc *proc_next(const SysProc *p)
{
    return p->NextEntryOffset ? (const SysProc *)((const BYTE *)p + p->NextEntryOffset) : NULL;
}

/* "chrome.exe" → "chrome" */
void proc_name(const SysProc *p, WCHAR *out, int cap)
{
    int n = p->ImageName.Buffer ? p->ImageName.Length / 2 : 0;
    if (n >= 4 && _wcsnicmp(p->ImageName.Buffer + n - 4, L".exe", 4) == 0) n -= 4;
    if (n > cap - 1) n = cap - 1;
    if (n > 0) memcpy(out, p->ImageName.Buffer, (size_t)n * sizeof(WCHAR));
    out[n > 0 ? n : 0] = 0;
    if (n <= 0) lstrcpynW(out, (ULONG_PTR)p->UniqueProcessId == 4 ? L"System" : L"?", cap);
}

/* Group by application name and select the largest totals. */
#define MAX_GROUPS 512
static TopItem g_groups[MAX_GROUPS];

int group_add(int n, const WCHAR *name, double v)
{
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(g_groups[i].name, name) == 0) {
            g_groups[i].value += v;
            g_groups[i].count++;
            return n;
        }
    }
    if (n >= MAX_GROUPS) return n;
    lstrcpynW(g_groups[n].name, name, 40);
    g_groups[n].count = 1;
    g_groups[n].value = v;
    return n + 1;
}

int group_top(int n, TopItem *out, int max, double minValue)
{
    int k = 0;
    while (k < max) {
        int best = -1;
        for (int i = 0; i < n; i++)
            if (g_groups[i].count > 0 && g_groups[i].value >= minValue &&
                (best < 0 || g_groups[i].value > g_groups[best].value))
                best = i;
        if (best < 0) break;
        out[k++] = g_groups[best];
        g_groups[best].count = 0;                   /* Already selected. */
    }
    return k;
}

static void ram_detail_sample(RamDetail *d)
{
    ZeroMemory(d, sizeof *d);
    d->sampled = TRUE;
    d->installed = d->commit = d->commitLimit = d->cached = -1;

    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys) {
        d->total = (double)ms.ullTotalPhys / GB_D;
        d->avail = (double)ms.ullAvailPhys / GB_D;
        d->used = d->total - d->avail;
        d->valid = TRUE;
    }
    ULONGLONG kb = 0;
    if (GetPhysicallyInstalledSystemMemory(&kb) && kb)
        d->installed = (double)kb / (1024.0 * 1024.0);

    PERFORMANCE_INFORMATION pi;
    if (K32GetPerformanceInfo(&pi, sizeof pi)) {
        double ps = (double)pi.PageSize;
        d->commit = (double)pi.CommitTotal * ps / GB_D;
        d->commitLimit = (double)pi.CommitLimit * ps / GB_D;
        d->cached = (double)pi.SystemCache * ps / GB_D;
    }

    const SysProc *p = proc_snapshot();
    int n = 0;
    for (; p; p = proc_next(p)) {
        if ((ULONG_PTR)p->UniqueProcessId == 0) continue;           /* Idle */
        WCHAR name[40];
        proc_name(p, name, 40);
        n = group_add(n, name, (double)p->WorkingSetPrivateSize.QuadPart / GB_D);
    }
    d->nTop = group_top(n, d->top, TOP_N, 1.0 / 1024.0);   /* At least 1 MB. */
}

DWORD WINAPI detail_thread(LPVOID unused)
{
    (void)unused;
    DWORD idleWait = INFINITE;
    LONG prevWant = 0;
    for (;;) {
        LONG want = get(&g_detWant);
        if (want == 1 && prevWant != 1)
            g_detailEngines.samples = 0;                         /* Start a fresh sample interval when a panel opens. */
        if (want != 3 && prevWant == 3)
            net_etw_stop();                           /* Trace network traffic only while the panel is open. */
        if (want == 3 && prevWant != 3)
            net_detail_reset();
        prevWant = want;
        if (want == 1) {
            static GpuDetail d;
            gpu_detail_sample(&d);
            EnterCriticalSection(&g_detLock);
            g_gpuDet = d;
            LeaveCriticalSection(&g_detLock);
        } else if (want == 2) {
            static RamDetail d;
            ram_detail_sample(&d);
            EnterCriticalSection(&g_detLock);
            g_ramDet = d;
            LeaveCriticalSection(&g_detLock);
        } else if (want == 3) {
            static NetDetail d;
            net_detail_sample(&d);
            EnterCriticalSection(&g_detLock);
            g_netDet = d;
            LeaveCriticalSection(&g_detLock);
        }
        if (want) {
            idleWait = 15000;
            InterlockedIncrement(&g_detSeq);
        } else if (idleWait == 0) {          /* Release the PDH query and its memory when the panels close. */
            idleWait = INFINITE;
            gpu_eng_close(&g_detailEngines);
            if (g_procBuf) { HeapFree(GetProcessHeap(), 0, g_procBuf); g_procBuf = NULL; g_procBufLen = 0; }
        }
        DWORD timeout = want ? (want == 1 && g_detailEngines.samples == 1 ? 500 : 1000) : idleWait;
        if (WaitForSingleObject(g_detEvent, timeout) == WAIT_TIMEOUT && !want)
            idleWait = 0;
    }
    return 0;
}

/* Sample CPU, RAM, GPU, network and per-core load once per second. */
DWORD WINAPI sampler_thread(LPVOID unused)
{
    (void)unused;
    cpu_init();
    int diskTick = 0;

    for (;;) {
        if (diskTick-- <= 0) {           /* Free disk space changes slowly. Sample it every ten seconds. */
            disk_sample();
            diskTick = 10;
        }
        Sleep(1000);

        put(&g_cpuLoad, cpu_sample());
        ram_sample();
        net_sample();
        cores_sample();

        gpu_sample();
    }
    return 0;
}
