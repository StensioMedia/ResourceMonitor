/*
 * ResourceMonitor – CPU, GPU, temperaturer, RAM och nätverk i aktivitetsfältet.
 *
 * Ren C mot Win32. Inga beroenden utöver Windows egna DLL:er.
 *  - CPU-last:      PDH "\Processor Information(_Total)\% Processor Utility" (samma som Aktivitetshanteraren)
 *  - Kärnor:        NtQuerySystemInformation(SystemProcessorPerformanceInformation)
 *  - RAM:           GlobalMemoryStatusEx
 *  - GPU-last/temp: NVML (nvml.dll som följer med NVIDIA-drivrutinen)
 *  - Nätverk:       GetIfEntry2 på det kort som har standardvägen ut på internet
 *  - Adresser:      ETW (Microsoft-Windows-Kernel-Network) medan nätverksrutan är öppen (kräver administratör)
 *  - CPU-temp:      PawnIO-drivrutinen + IntelMSR-modulen (kräver administratör),
 *                   annars WMI från LibreHardwareMonitor om det körs
 *
 * All mätning sker i bakgrundstrådar; fönstertråden läser bara färdiga värden,
 * så gränssnittet kan aldrig hänga på en drivrutin, WMI eller nätverket.
 *
 * Klick på CPU visar alla kärnor, klick på GPU och RAM visar detaljer och de program som
 * använder mest, klick på Network de adresser som drar mest trafik. Dra för att flytta.
 * Högerklick ger meny.
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ws2ipdef.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <dwmapi.h>
#include <winioctl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <taskschd.h>
#include <wtsapi32.h>
#include <aclapi.h>
#include <sddl.h>
#include <wbemidl.h>
#include <psapi.h>
#include <dwrite.h>
#include <evntrace.h>
#include <evntcons.h>
#include <windns.h>
#include <intrin.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <wchar.h>
#include <stdarg.h>
#include <stdio.h>

#include "util.h"

#define APP_TITLE    L"ResourceMonitor"
#define REG_APP_KEY  L"Software\\ResourceMonitor"
#define REG_RUN_KEY  L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define REG_RUN_NAME L"ResourceMonitor"
#define TASK_NAME    L"ResourceMonitor"
#define OLD_NAME     L"Resursmatare"      /* tidigare namn – autostart flyttas över */
#define ARG_ADMIN    L"--admin"
#define ARG_RUN_KEY  L"--from-run-key"

#define TIMER_TICK   1
#define TICK_MS      500
#define TIMER_WATCH  3               /* värdfönstret: återskapa mätaren om den försvunnit med aktivitetsfältet */
#define WATCH_MS     2000

#define HOST_CLASS   L"ResourceMonitorWnd"   /* värdfönstret behåller det gamla namnet så att close_old_instances hittar det */
#define BAR_CLASS    L"ResourceMonitorBar"   /* själva mätaren */

#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif

#define IDM_AUTOSTART 101
#define IDM_RESETPOS  102
#define IDM_ELEVATE   103
#define IDM_EXIT      104

#define MAX_CORES 64

static int max2(int a, int b) { return a > b ? a : b; }
static int min2(int a, int b) { return a < b ? a : b; }

/* ------------------------------------------------------------------------- */
/* Mätvärden (x10, NOVAL = saknas). Skrivs av mättrådar, läses av fönstertråden. */

static volatile LONG g_cpuLoad    = NOVAL;
static volatile LONG g_cpuTemp    = NOVAL;
static volatile LONG g_gpuLoad    = NOVAL;
static volatile LONG g_gpuTemp    = NOVAL;
static volatile LONG g_ramFree    = NOVAL;   /* GB x10 */
static volatile LONG g_ramUsedPct = NOVAL;   /* % x10 */
static volatile LONG g_diskFree   = NOVAL;   /* GB x10 ledigt på C: */
static volatile LONG g_diskUsedPct = NOVAL;  /* % x10 */
static volatile LONG g_netDown    = NOVAL;   /* Mbit/s x10 */
static volatile LONG g_netUp      = NOVAL;
static volatile LONG g_netDownPct = NOVAL;   /* stapel, % x10 (logaritmisk mot länkhastigheten) */
static volatile LONG g_netUpPct   = NOVAL;
static volatile LONG g_coreCount;
static volatile LONG g_coreLoad[MAX_CORES];  /* % x10 per logisk kärna */
static volatile LONG g_coreTemp[MAX_CORES];  /* °C x10 per logisk kärna (PawnIO) */
static volatile LONG g_tempSource;           /* 0 = ingen, 1 = PawnIO, 2 = LibreHardwareMonitor */

static void put(volatile LONG *dst, double v)
{
    InterlockedExchange(dst, isnan(v) ? NOVAL : (LONG)lround(v * 10.0));
}

static LONG get(volatile LONG *src)
{
    return InterlockedCompareExchange(src, 0, 0);
}

/* ------------------------------------------------------------------------- */
/* Sökvägar och administratörsrättigheter */

static WCHAR g_exePath[MAX_PATH];
static WCHAR g_exeDir[MAX_PATH];
static BOOL  g_elevated;

static void init_paths(void)
{
    DWORD n = GetModuleFileNameW(NULL, g_exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) g_exePath[0] = 0;
    lstrcpynW(g_exeDir, g_exePath, MAX_PATH);
    WCHAR *slash = wcsrchr(g_exeDir, L'\\');
    if (slash) slash[1] = 0;
}

static BOOL file_exists(const WCHAR *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL is_elevated(void)
{
    HANDLE tok = NULL;
    TOKEN_ELEVATION e;
    DWORD sz = 0;
    BOOL r = FALSE;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &e, sizeof e, &sz))
            r = e.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return r;
}

static void module_path(WCHAR *out, const WCHAR *name)
{
    _snwprintf(out, MAX_PATH, L"%ls%ls", g_exeDir, name);
    out[MAX_PATH - 1] = 0;
}

enum TemperatureCpu { CPU_OTHER, CPU_INTEL, CPU_AMD_ZEN, CPU_AMD_UNSUPPORTED };

static enum TemperatureCpu temperature_cpu(void)
{
    int r[4];
    __cpuid(r, 0);
    if (r[1] == 0x756E6547 && r[3] == 0x49656E69 && r[2] == 0x6C65746E) return CPU_INTEL;
    if (r[1] != 0x68747541 || r[3] != 0x69746E65 || r[2] != 0x444D4163) return CPU_OTHER;
    __cpuid(r, 1);
    unsigned int id = (unsigned int)r[0];
    unsigned int family = (id >> 8) & 15;
    if (family == 15) family += (id >> 20) & 255;
    return family == 0x17 || family == 0x19 ? CPU_AMD_ZEN : CPU_AMD_UNSUPPORTED;
}

static const WCHAR *temperature_module(enum TemperatureCpu cpu)
{
    if (cpu == CPU_INTEL) return L"IntelMSR.bin";
    if (cpu == CPU_AMD_ZEN) return L"AMDFamily17.bin";
    return NULL;
}

/* Diagnoslogg bredvid exe-filen (diagnos.txt). Avstängd i vanliga byggen – bygg med -DRM_DIAG
   för att få loggen vid felsökning. */
static void diag(const char *fmt, ...)
{
#ifndef RM_DIAG
    (void)fmt;
    return;
#else
    WCHAR path[MAX_PATH];
    module_path(path, L"diagnos.txt");
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    char line[512];
    SYSTEMTIME st;
    GetLocalTime(&st);
    int n = _snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d  ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    if (n < 0) n = 0;
    va_list ap;
    va_start(ap, fmt);
    int m = _vsnprintf(line + n, sizeof line - (size_t)n - 3, fmt, ap);
    va_end(ap);
    if (m < 0) m = (int)(sizeof line - (size_t)n - 3);
    n += m;
    line[n++] = '\r';
    line[n++] = '\n';
    DWORD wr;
    WriteFile(f, line, (DWORD)n, &wr, NULL);
    CloseHandle(f);
#endif
}

/* Är PawnIO-drivrutinen installerad? (tjänstenyckeln kan läsas utan adminrättigheter) */
static BOOL pawnio_installed(void)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\PawnIO", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegCloseKey(k);
        return TRUE;
    }
    return FALSE;
}

/* Finns allt som behövs för att läsa CPU-temperaturen själva? */
static BOOL pawnio_ready(void)
{
    WCHAR mod[MAX_PATH];
    const WCHAR *module = temperature_module(temperature_cpu());
    if (!module) return FALSE;
    module_path(mod, module);
    return pawnio_installed() && file_exists(mod);
}

/* Kort status för högerklicksmenyn */
static WCHAR g_tempStatus[96] = L"CPU temperature: starting\u2026";
static void set_temp_status(const WCHAR *s) { lstrcpynW(g_tempStatus, s, 96); }

static BOOL relaunch_elevated(void)
{
    SHELLEXECUTEINFOW si;
    ZeroMemory(&si, sizeof si);
    si.cbSize = sizeof si;
    si.fMask = SEE_MASK_NOASYNC;
    si.lpVerb = L"runas";
    si.lpFile = g_exePath;
    si.lpParameters = ARG_ADMIN;
    si.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&si);
}

/* ------------------------------------------------------------------------- */
/* CPU-last och RAM */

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

/* Ledigt utrymme på systemdisken (C:) */
static void disk_sample(void)
{
    WCHAR root[MAX_PATH] = L"C:\\";
    WCHAR win[MAX_PATH];
    if (GetWindowsDirectoryW(win, MAX_PATH) >= 2 && win[1] == L':') {   /* Windows-disken, normalt C: */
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
/* Last per logisk kärna */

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
/* Nätverk: mäter kortet som har standardvägen ut på internet (det som faktiskt används).
   Saknas det (offline) summeras alla fysiska kort som är uppe. */

static NET_IFINDEX g_netIf;
static ULONGLONG   g_netIfCheckedAt;
static ULONG64     g_prevIn, g_prevOut;
static ULONGLONG   g_prevNetTick;
static NET_IFINDEX g_prevNetIf = (NET_IFINDEX)-1;
static BOOL        g_netInit;
static BOOL        g_netLogged;
static ULONGLONG   g_netLogAt;

static NET_IFINDEX net_default_if(void)
{
    struct sockaddr_in a;
    ZeroMemory(&a, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = 0x08080808;          /* 8.8.8.8 – samma i alla byteordningar */
    DWORD idx = 0;
    if (GetBestInterfaceEx((struct sockaddr *)&a, &idx) == NO_ERROR)
        return idx;
    return 0;
}

static void net_sample(void)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_netIfCheckedAt > 10000 || !g_netIfCheckedAt) {
        NET_IFINDEX prevIf = g_netIf;
        g_netIf = net_default_if();
        g_netIfCheckedAt = now;
        if (g_netIf != prevIf || !g_netLogged) {
            MIB_IF_ROW2 r;
            ZeroMemory(&r, sizeof r);
            r.InterfaceIndex = g_netIf;
            if (g_netIf && GetIfEntry2(&r) == NO_ERROR)
                diag("Nätverk: kort %lu \"%ls\" (%ls), typ %lu, in %llu / ut %llu byte, länk %llu Mbit",
                     (unsigned long)g_netIf, r.Alias, r.Description, (unsigned long)r.Type,
                     (unsigned long long)r.InOctets, (unsigned long long)r.OutOctets,
                     (unsigned long long)(r.ReceiveLinkSpeed / 1000000ULL));
            else
                diag("Nätverk: ingen standardväg hittades (index %lu)", (unsigned long)g_netIf);
            g_netLogged = TRUE;
            g_netLogAt = now + 30000;
        }
    }
    if (g_netLogAt && now >= g_netLogAt) {   /* en kontroll 30 s senare: rör sig räknarna? */
        diag("Nätverk efter 30 s: ned %.2f / upp %.2f Mbit/s", get(&g_netDown) / 10.0, get(&g_netUp) / 10.0);
        g_netLogAt = 0;
    }

    ULONG64 in = 0, out = 0;
    double linkIn = 1000, linkOut = 1000;
    BOOL ok = FALSE, viaDefault = FALSE;

    if (g_netIf) {
        MIB_IF_ROW2 row;
        ZeroMemory(&row, sizeof row);
        row.InterfaceIndex = g_netIf;
        if (GetIfEntry2(&row) == NO_ERROR) {
            in = row.InOctets;
            out = row.OutOctets;
            if (row.ReceiveLinkSpeed && row.ReceiveLinkSpeed != (ULONG64)-1) linkIn = (double)row.ReceiveLinkSpeed / 1e6;
            if (row.TransmitLinkSpeed && row.TransmitLinkSpeed != (ULONG64)-1) linkOut = (double)row.TransmitLinkSpeed / 1e6;
            ok = viaDefault = TRUE;
        }
    }
    if (!ok) {
        PMIB_IF_TABLE2 t = NULL;
        if (GetIfTable2(&t) == NO_ERROR && t) {
            for (ULONG i = 0; i < t->NumEntries; i++) {
                const MIB_IF_ROW2 *r = &t->Table[i];
                if (!r->InterfaceAndOperStatusFlags.HardwareInterface || r->InterfaceAndOperStatusFlags.FilterInterface)
                    continue;
                if (r->OperStatus != IfOperStatusUp || r->Type == IF_TYPE_SOFTWARE_LOOPBACK)
                    continue;
                in += r->InOctets;
                out += r->OutOctets;
            }
            FreeMibTable(t);
            ok = TRUE;
        }
    }
    if (!ok) {
        put(&g_netDown, NAN); put(&g_netUp, NAN);
        put(&g_netDownPct, NAN); put(&g_netUpPct, NAN);
        g_netInit = FALSE;
        return;
    }

    NET_IFINDEX cur = viaDefault ? g_netIf : 0;
    if (g_netInit && cur == g_prevNetIf && now > g_prevNetTick && in >= g_prevIn && out >= g_prevOut) {
        double sec = (double)(now - g_prevNetTick) / 1000.0;
        double d = (double)(in - g_prevIn) * 8.0 / 1e6 / sec;
        double u = (double)(out - g_prevOut) * 8.0 / 1e6 / sec;
        put(&g_netDown, d);
        put(&g_netUp, u);
        put(&g_netDownPct, log_bar(d, linkIn));
        put(&g_netUpPct, log_bar(u, linkOut));
    }
    g_prevIn = in;
    g_prevOut = out;
    g_prevNetTick = now;
    g_prevNetIf = cur;
    g_netInit = TRUE;
}

/* ------------------------------------------------------------------------- */
/* GPU via NVML (laddas dynamiskt – saknas den blir GPU-värdena bara "–") */

typedef struct { unsigned int gpu, memory; } nvmlUtilization;
typedef int (*nvmlInit_fn)(void);
typedef int (*nvmlGetHandle_fn)(unsigned int, void **);
typedef int (*nvmlGetUtil_fn)(void *, nvmlUtilization *);
typedef int (*nvmlGetTemp_fn)(void *, int, unsigned int *);
typedef struct { unsigned long long total, free, used; } nvmlMemory;
typedef int (*nvmlName_fn)(void *, char *, unsigned int);
typedef int (*nvmlMem_fn)(void *, nvmlMemory *);
typedef int (*nvmlU2_fn)(void *, unsigned int *, unsigned int *);   /* encoder/decoder: värde, period */
typedef int (*nvmlU1_fn)(void *, unsigned int *);                   /* effekt, effektgräns, fläkt */
typedef int (*nvmlClk_fn)(void *, int, unsigned int *);

static HMODULE          g_nvml;
static nvmlInit_fn      p_nvmlInit;
static nvmlGetHandle_fn p_nvmlGetHandle;
static nvmlGetUtil_fn   p_nvmlGetUtil;
static nvmlGetTemp_fn   p_nvmlGetTemp;
static nvmlName_fn      p_nvmlName;
static nvmlMem_fn       p_nvmlMem;
static nvmlU2_fn        p_nvmlEnc, p_nvmlDec;
static nvmlU1_fn        p_nvmlPower, p_nvmlPowerLimit, p_nvmlFan;
static nvmlClk_fn       p_nvmlClock;
static void            *g_nvDev;
static BOOL             g_nvOk;

#define LOADFN(mod, type, name) ((type)(void (*)(void))GetProcAddress(mod, name))

static BOOL nv_init(void)
{
    if (!g_nvml) {
        g_nvml = LoadLibraryExW(L"nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!g_nvml) {
            WCHAR p[MAX_PATH];
            if (ExpandEnvironmentStringsW(L"%ProgramFiles%\\NVIDIA Corporation\\NVSMI\\nvml.dll", p, MAX_PATH))
                g_nvml = LoadLibraryW(p);
        }
        if (!g_nvml)
            return FALSE;
        p_nvmlInit      = LOADFN(g_nvml, nvmlInit_fn, "nvmlInit_v2");
        p_nvmlGetHandle = LOADFN(g_nvml, nvmlGetHandle_fn, "nvmlDeviceGetHandleByIndex_v2");
        p_nvmlGetUtil   = LOADFN(g_nvml, nvmlGetUtil_fn, "nvmlDeviceGetUtilizationRates");
        p_nvmlGetTemp   = LOADFN(g_nvml, nvmlGetTemp_fn, "nvmlDeviceGetTemperature");
        /* Bara för GPU-rutan – saknas någon visas just den raden inte */
        p_nvmlName       = LOADFN(g_nvml, nvmlName_fn, "nvmlDeviceGetName");
        p_nvmlMem        = LOADFN(g_nvml, nvmlMem_fn, "nvmlDeviceGetMemoryInfo");
        p_nvmlEnc        = LOADFN(g_nvml, nvmlU2_fn, "nvmlDeviceGetEncoderUtilization");
        p_nvmlDec        = LOADFN(g_nvml, nvmlU2_fn, "nvmlDeviceGetDecoderUtilization");
        p_nvmlPower      = LOADFN(g_nvml, nvmlU1_fn, "nvmlDeviceGetPowerUsage");
        p_nvmlPowerLimit = LOADFN(g_nvml, nvmlU1_fn, "nvmlDeviceGetEnforcedPowerLimit");
        p_nvmlFan        = LOADFN(g_nvml, nvmlU1_fn, "nvmlDeviceGetFanSpeed");
        p_nvmlClock      = LOADFN(g_nvml, nvmlClk_fn, "nvmlDeviceGetClockInfo");
    }
    if (!p_nvmlInit || !p_nvmlGetHandle || !p_nvmlGetUtil || !p_nvmlGetTemp)
        return FALSE;
    if (p_nvmlInit() != 0)
        return FALSE;
    if (p_nvmlGetHandle(0, &g_nvDev) != 0)
        return FALSE;
    return TRUE;
}

/* Mättråd för CPU, RAM, GPU, nätverk och kärnor – en gång i sekunden. */
static double gpu_fallback_load(BOOL enabled);

static DWORD WINAPI sampler_thread(LPVOID unused)
{
    (void)unused;
    cpu_init();
    int nvRetry = 0, nvFails = 0, diskTick = 0;

    for (;;) {
        if (diskTick-- <= 0) {           /* disken ändras långsamt – var 10:e sekund räcker */
            disk_sample();
            diskTick = 10;
        }
        Sleep(1000);

        put(&g_cpuLoad, cpu_sample());
        ram_sample();
        net_sample();
        cores_sample();

        if (!g_nvOk) {
            if (nvRetry-- <= 0) {
                g_nvOk = nv_init();
                nvRetry = 30;
                nvFails = 0;
            }
        }
        if (g_nvOk) {
            nvmlUtilization u;
            unsigned int t;
            BOOL okU = p_nvmlGetUtil(g_nvDev, &u) == 0;
            BOOL okT = p_nvmlGetTemp(g_nvDev, 0 /* NVML_TEMPERATURE_GPU */, &t) == 0;
            if (okU) gpu_fallback_load(FALSE);
            put(&g_gpuLoad, okU ? (double)u.gpu : gpu_fallback_load(TRUE));
            put(&g_gpuTemp, okT ? (double)t : NAN);
            if (!okU && !okT && ++nvFails >= 5) {   /* t.ex. efter en drivrutinsomstart */
                g_nvOk = FALSE;
                nvRetry = 5;
            } else if (okU || okT) {
                nvFails = 0;
            }
        } else {
            put(&g_gpuLoad, gpu_fallback_load(TRUE));
            put(&g_gpuTemp, NAN);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Detaljer för GPU- och RAM-rutorna. Mäts bara medan en sådan ruta är öppen, i en egen
   tråd, så att den vanliga mätningen aldrig väntar på processlistan eller PDH. */

#define TOP_N 8
#define GB_D (1024.0 * 1024.0 * 1024.0)

typedef struct { WCHAR name[40]; int count; double value; } TopItem;

typedef struct {
    BOOL    sampled;
    BOOL    nv;                        /* NVML-data finns */
    WCHAR   name[64];
    int     load, memLoad, enc, dec;   /* %, -1 = saknas */
    int     temp, fan;                 /* °C, %, -1 = saknas */
    double  vramUsed, vramTotal;       /* GB, < 0 = saknas */
    int     clkCore, clkMem;           /* MHz, -1 = saknas */
    double  power, powerLimit;         /* W, < 0 = saknas */
    BOOL    topOk;                     /* minst två PDH-mätningar gjorda */
    BOOL    topNA;                     /* räknaren finns inte på den här datorn */
    int     nTop;
    TopItem top[TOP_N];                /* GPU-% per program */
} GpuDetail;

typedef struct {
    BOOL    sampled;
    BOOL    valid;
    double  installed;                 /* GB installerat (32), < 0 = okänt */
    double  total, used, avail;        /* GB som Windows ser */
    double  commit, commitLimit, cached;
    int     nTop;
    TopItem top[TOP_N];                /* GB privat arbetsminne per program */
} RamDetail;

static CRITICAL_SECTION g_detLock;
static GpuDetail        g_gpuDet;
static RamDetail        g_ramDet;
static volatile LONG    g_detWant;     /* 0 = ingen, 1 = GPU, 2 = RAM, 3 = nätverk */
static volatile LONG    g_detSeq;      /* ökar efter varje ny mätning */
static HANDLE           g_detEvent;    /* väcker tråden direkt när en ruta öppnas */

/* Processlistan via NtQuerySystemInformation(SystemProcessInformation): alla processer med
   namn och privat arbetsminne i ett enda anrop, utan att öppna några processer. */
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UStr;
typedef struct {
    ULONG         NextEntryOffset;
    ULONG         NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG         HardFaultCount;
    ULONG         NumberOfThreadsHighWatermark;
    ULONGLONG     CycleTime;
    LARGE_INTEGER CreateTime, UserTime, KernelTime;
    UStr          ImageName;
    LONG          BasePriority;
    HANDLE        UniqueProcessId;
    HANDLE        InheritedFromUniqueProcessId;
    ULONG         HandleCount;
    ULONG         SessionId;
    ULONG_PTR     UniqueProcessKey;
    SIZE_T        PeakVirtualSize, VirtualSize;
    ULONG         PageFaultCount;
    SIZE_T        PeakWorkingSetSize, WorkingSetSize;
} SysProc;

static BYTE  *g_procBuf;
static ULONG  g_procBufLen;

static const SysProc *proc_snapshot(void)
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

static const SysProc *proc_next(const SysProc *p)
{
    return p->NextEntryOffset ? (const SysProc *)((const BYTE *)p + p->NextEntryOffset) : NULL;
}

/* "chrome.exe" → "chrome" */
static void proc_name(const SysProc *p, WCHAR *out, int cap)
{
    int n = p->ImageName.Buffer ? p->ImageName.Length / 2 : 0;
    if (n >= 4 && _wcsnicmp(p->ImageName.Buffer + n - 4, L".exe", 4) == 0) n -= 4;
    if (n > cap - 1) n = cap - 1;
    if (n > 0) memcpy(out, p->ImageName.Buffer, (size_t)n * sizeof(WCHAR));
    out[n > 0 ? n : 0] = 0;
    if (n <= 0) lstrcpynW(out, (ULONG_PTR)p->UniqueProcessId == 4 ? L"System" : L"?", cap);
}

/* Summerar per programnamn och plockar ut de största. */
#define MAX_GROUPS 512
static TopItem g_groups[MAX_GROUPS];

static int group_add(int n, const WCHAR *name, double v)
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

static int group_top(int n, TopItem *out, int max, double minValue)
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
        g_groups[best].count = 0;                   /* tagen */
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
    d->nTop = group_top(n, d->top, TOP_N, 1.0 / 1024.0);   /* minst 1 MB */
}

/* GPU-last per process: samma PDH-räknare som Aktivitetshanteraren ("GPU Engine"). Instanserna
   heter "pid_1234_luid_..._eng_0_engtype_3D"; en process last = dess mest belastade motor. */
typedef struct {
    PDH_HQUERY query;
    PDH_HCOUNTER counter;
    int samples;
    BYTE *buffer;
    DWORD capacity;
} GpuEngineQuery;

static GpuEngineQuery g_detailEngines;  /* owned by detail_thread */

static void gpu_eng_close(GpuEngineQuery *q)
{
    if (q->query) PdhCloseQuery(q->query);
    if (q->buffer) HeapFree(GetProcessHeap(), 0, q->buffer);
    ZeroMemory(q, sizeof *q);
}

static const PDH_FMT_COUNTERVALUE_ITEM_W *gpu_engine_values(GpuEngineQuery *q, DWORD *count)
{
    *count = 0;
    if (!q->query) {
        if (PdhOpenQueryW(NULL, 0, &q->query) != ERROR_SUCCESS) { q->query = NULL; return NULL; }
        if (PdhAddEnglishCounterW(q->query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &q->counter) != ERROR_SUCCESS) {
            gpu_eng_close(q);
            return NULL;
        }
    }
    if (PdhCollectQueryData(q->query) != ERROR_SUCCESS) { gpu_eng_close(q); return NULL; }
    if (q->samples < 2) q->samples++;
    if (q->samples < 2) return NULL;
    DWORD size = q->capacity;
    const DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
    PDH_STATUS status = PdhGetFormattedCounterArrayW(q->counter, format, &size, count,
                                                      (PPDH_FMT_COUNTERVALUE_ITEM_W)q->buffer);
    if (status == (PDH_STATUS)PDH_MORE_DATA && size <= MAXDWORD - 16384) {
        if (q->buffer) HeapFree(GetProcessHeap(), 0, q->buffer);
        q->capacity = size + 16384;
        q->buffer = HeapAlloc(GetProcessHeap(), 0, q->capacity);
        if (!q->buffer) { q->capacity = 0; return NULL; }
        size = q->capacity;
        status = PdhGetFormattedCounterArrayW(q->counter, format, &size, count,
                                              (PPDH_FMT_COUNTERVALUE_ITEM_W)q->buffer);
    }
    return status == ERROR_SUCCESS ? (PPDH_FMT_COUNTERVALUE_ITEM_W)q->buffer : NULL;
}

static double busiest_gpu_engine(const PDH_FMT_COUNTERVALUE_ITEM_W *items, DWORD count)
{
    typedef struct { const WCHAR *key; size_t length; double total; } Engine;
    if (!count) return NAN;
    Engine *engines = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, count * sizeof(*engines));
    if (!engines) return NAN;
    DWORD used = 0;
    double highest = 0;
    for (DWORD i = 0; i < count; i++) {
        const PDH_FMT_COUNTERVALUE *value = &items[i].FmtValue;
        const WCHAR *name = items[i].szName;
        if (!name || (value->CStatus != PDH_CSTATUS_VALID_DATA && value->CStatus != PDH_CSTATUS_NEW_DATA) ||
            !isfinite(value->doubleValue) || value->doubleValue < 0) continue;
        const WCHAR *luid = wcsstr(name, L"_luid_");
        const WCHAR *phys = luid ? wcsstr(luid, L"_phys_") : NULL;
        const WCHAR *engine = phys ? wcsstr(phys, L"_eng_") : NULL;
        const WCHAR *end = engine ? wcsstr(engine, L"_engtype_") : NULL;
        if (!end) continue;
        size_t length = end - luid;
        DWORD k = 0;
        while (k < used && (engines[k].length != length || wcsncmp(engines[k].key, luid, length))) k++;
        if (k == used) {
            engines[k].key = luid;
            engines[k].length = length;
            used++;
        }
        engines[k].total += value->doubleValue;
        if (engines[k].total > highest) highest = engines[k].total;
    }
    HeapFree(GetProcessHeap(), 0, engines);
    return used ? fmin(highest, 100.0) : NAN;
}

static double gpu_fallback_load(BOOL enabled)
{
    static GpuEngineQuery query;  /* owned by sampler_thread */
    if (!enabled) { gpu_eng_close(&query); return NAN; }
    DWORD count;
    const PDH_FMT_COUNTERVALUE_ITEM_W *items = gpu_engine_values(&query, &count);
    return items ? busiest_gpu_engine(items, count) : NAN;
}

typedef struct { DWORD pid; double v; } PidLoad;
#define MAX_PIDS 1024
static PidLoad g_pidLoad[MAX_PIDS];

static void gpu_top_sample(GpuDetail *d)
{
    DWORD count;
    const PDH_FMT_COUNTERVALUE_ITEM_W *it = gpu_engine_values(&g_detailEngines, &count);
    if (!it) { d->topNA = !g_detailEngines.query; return; }
    int np = 0;
    for (DWORD i = 0; i < count; i++) {
        const WCHAR *nm = it[i].szName;
        if (!nm || wcsncmp(nm, L"pid_", 4) != 0) continue;
        if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && it[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
        double v = it[i].FmtValue.doubleValue;
        if (!(v > 0.0)) continue;
        DWORD pid = (DWORD)wcstoul(nm + 4, NULL, 10);
        int k = 0;
        while (k < np && g_pidLoad[k].pid != pid) k++;
        if (k == np) {
            if (np >= MAX_PIDS) continue;
            g_pidLoad[np].pid = pid;
            g_pidLoad[np].v = 0;
            np++;
        }
        if (v > g_pidLoad[k].v) g_pidLoad[k].v = v;
    }

    int n = 0;
    const SysProc *snap = np ? proc_snapshot() : NULL;
    for (int k = 0; k < np; k++) {
        WCHAR name[40];
        lstrcpynW(name, L"?", 40);
        for (const SysProc *p = snap; p; p = proc_next(p))
            if ((DWORD)(ULONG_PTR)p->UniqueProcessId == g_pidLoad[k].pid) { proc_name(p, name, 40); break; }
        if (!snap) _snwprintf(name, 40, L"pid %lu", (unsigned long)g_pidLoad[k].pid), name[39] = 0;
        n = group_add(n, name, g_pidLoad[k].v);
    }
    d->nTop = group_top(n, d->top, 5, 0.5);
    for (int i = 0; i < d->nTop; i++)
        if (d->top[i].value > 100) d->top[i].value = 100;
    d->topOk = TRUE;
}

static void gpu_detail_sample(GpuDetail *d)
{
    ZeroMemory(d, sizeof *d);
    d->sampled = TRUE;
    d->load = d->memLoad = d->enc = d->dec = d->temp = d->fan = d->clkCore = d->clkMem = -1;
    d->vramUsed = d->vramTotal = d->power = d->powerLimit = -1;

    if (g_nvOk && g_nvDev) {
        unsigned int a, b;
        nvmlUtilization u;
        d->nv = TRUE;
        char nm[96];
        if (p_nvmlName && p_nvmlName(g_nvDev, nm, sizeof nm) == 0) {
            nm[95] = 0;
            const char *s = strncmp(nm, "NVIDIA ", 7) == 0 ? nm + 7 : nm;
            MultiByteToWideChar(CP_UTF8, 0, s, -1, d->name, 64);
            d->name[63] = 0;
        }
        if (p_nvmlGetUtil(g_nvDev, &u) == 0) { d->load = (int)u.gpu; d->memLoad = (int)u.memory; }
        if (p_nvmlGetTemp(g_nvDev, 0, &a) == 0) d->temp = (int)a;
        if (p_nvmlEnc && p_nvmlEnc(g_nvDev, &a, &b) == 0) d->enc = (int)a;
        if (p_nvmlDec && p_nvmlDec(g_nvDev, &a, &b) == 0) d->dec = (int)a;
        if (p_nvmlFan && p_nvmlFan(g_nvDev, &a) == 0) d->fan = (int)a;
        if (p_nvmlClock && p_nvmlClock(g_nvDev, 0 /* GRAPHICS */, &a) == 0) d->clkCore = (int)a;
        if (p_nvmlClock && p_nvmlClock(g_nvDev, 2 /* MEM */, &a) == 0) d->clkMem = (int)a;
        if (p_nvmlPower && p_nvmlPower(g_nvDev, &a) == 0) d->power = a / 1000.0;
        if (p_nvmlPowerLimit && p_nvmlPowerLimit(g_nvDev, &a) == 0) d->powerLimit = a / 1000.0;
        nvmlMemory m;
        if (p_nvmlMem && p_nvmlMem(g_nvDev, &m) == 0 && m.total) {
            d->vramUsed = (double)m.used / GB_D;
            d->vramTotal = (double)m.total / GB_D;
        }
    }
    if (!d->nv) {
        LONG load = get(&g_gpuLoad);
        if (load != NOVAL) d->load = (int)((load + 5) / 10);
    }
    gpu_top_sample(d);
#ifdef RM_TEST   /* testbygge: påhittade värden för att se layouten utan NVIDIA-kort */
    static const WCHAR *names[] = { L"dwm", L"chrome", L"RelayBroadcast", L"Code" };
    static const double vals[] = { 23, 11.6, 6.2, 1 };
    d->nv = TRUE; lstrcpynW(d->name, L"GeForce RTX 4070 Ti SUPER", 64);
    d->load = 41; d->memLoad = 18; d->enc = 27; d->dec = 0; d->temp = 58; d->fan = 34;
    d->clkCore = 2610; d->clkMem = 10501; d->power = 142; d->powerLimit = 285;
    d->vramUsed = 7.94; d->vramTotal = 15.99; d->topOk = TRUE; d->topNA = FALSE; d->nTop = 4;
    for (int i = 0; i < 4; i++) { lstrcpynW(d->top[i].name, names[i], 40); d->top[i].value = vals[i]; d->top[i].count = i == 1 ? 3 : 1; }
#endif
}

/* ---- Nätverksrutan: de adresser som drar mest trafik just nu ----
   Windows egen händelselogg för nätverket (ETW, Microsoft-Windows-Kernel-Network) – samma källa som
   Resursövervakaren. Varje skickat och mottaget TCP- och UDP-paket kommer med storlek, motpartens
   adress och process-id. Loggningen körs bara medan rutan är öppen och kräver administratör. */

#define NET_TOP 8
#define NF_CAP  2048                     /* flöden (adress + process) per mätintervall, tvåpotens */
#define NA_MAX  256                      /* adresser som följs mellan intervallen */
#define NN_MAX  512                      /* namncache */
#define ETW_SESSION L"ResourceMonitorNetwork"

typedef struct { WCHAR host[64]; WCHAR app[40]; double down, up; } NetItem;

typedef struct {
    BOOL    sampled;
    int     state;                       /* 0 = mäter, 1 = behöver administratör, 2 = fel */
    DWORD   err;
    BOOL    ready;                       /* minst ett helt intervall mätt */
    WCHAR   adapter[64];
    double  link;                        /* Mbit/s, < 0 = okänd */
    int     nTop;
    NetItem top[NET_TOP];                /* Mbit/s per adress */
} NetDetail;

static NetDetail g_netDet;

typedef struct { BYTE used, v6; BYTE addr[16]; DWORD pid; ULONG64 down, up; } NetFlow;

static SRWLOCK     g_flowLock = SRWLOCK_INIT;
static NetFlow     g_flows[NF_CAP];      /* fylls av ETW-tråden, töms av detaljtråden */
static int         g_flowCount;
static TRACEHANDLE g_etwSession;
static TRACEHANDLE g_etwTrace = INVALID_PROCESSTRACE_HANDLE;
static HANDLE      g_etwThread;
static BOOL        g_etwOn;
static BOOL        g_etwShutdown;        /* programmet avslutas – starta inte igen */
static CRITICAL_SECTION g_etwLock;       /* start/stopp: detaljtråden och avslutet */

static const GUID kKernelNetwork = { 0x7dd42a49, 0x5329, 0x4832, { 0x8d, 0xfd, 0x43, 0xd9, 0x79, 0x15, 0x3a, 0x88 } };

/* Datorns egna adresser – trafik mellan dem räknas inte. Läses när loggningen startar och sedan
   var 10:e sekund (VPN, nya IPv6-adresser). Skyddas av g_flowLock. */
#define NL_MAX 256
static BYTE g_localAddr[NL_MAX][16], g_localV6[NL_MAX];
static int  g_localCount;

static void net_local_load(void)
{
    static BYTE addr[NL_MAX][16], v6[NL_MAX];
    int n = 0;
    PMIB_UNICASTIPADDRESS_TABLE t = NULL;
    if (GetUnicastIpAddressTable(AF_UNSPEC, &t) != NO_ERROR || !t) return;
    for (ULONG i = 0; i < t->NumEntries && n < NL_MAX; i++) {
        const SOCKADDR_INET *a = &t->Table[i].Address;
        ZeroMemory(addr[n], 16);
        if (a->si_family == AF_INET) {
            memcpy(addr[n], &a->Ipv4.sin_addr, 4);
            v6[n++] = 0;
        } else if (a->si_family == AF_INET6) {
            memcpy(addr[n], &a->Ipv6.sin6_addr, 16);
            v6[n++] = 1;
        }
    }
    FreeMibTable(t);
    AcquireSRWLockExclusive(&g_flowLock);
    memcpy(g_localAddr, addr, sizeof addr);
    memcpy(g_localV6, v6, sizeof v6);
    g_localCount = n;
    ReleaseSRWLockExclusive(&g_flowLock);
}

/* Anropas med g_flowLock låst */
static BOOL net_is_local(const BYTE *addr, BYTE v6)
{
    for (int i = 0; i < g_localCount; i++)
        if (g_localV6[i] == v6 && memcmp(g_localAddr[i], addr, 16) == 0) return TRUE;
    return FALSE;
}

/* Händelserna: 10/11 TCP skicka/ta emot IPv4, 26/27 TCP IPv6, 42/43 UDP IPv4, 58/59 UDP IPv6.
   Data: PID (4), storlek (4), daddr, saddr (4 eller 16 vardera), ... – daddr är motparten,
   men är den en av våra egna adresser tas saddr i stället. */
#ifdef RM_DIAG
static volatile LONG g_etwEvents, g_etwUsed;   /* för diagnosloggen */
static volatile LONG g_etwIds[64];
#define ETW_COUNT(x) InterlockedIncrement(&(x))
#else
#define ETW_COUNT(x) ((void)0)
#endif

static VOID WINAPI net_etw_event(PEVENT_RECORD e)
{
    ETW_COUNT(g_etwEvents);
    if (!IsEqualGUID(&e->EventHeader.ProviderId, &kKernelNetwork)) return;
#ifdef RM_DIAG
    if (e->EventHeader.EventDescriptor.Id < 64) ETW_COUNT(g_etwIds[e->EventHeader.EventDescriptor.Id]);
#endif
    BOOL recv, v6;
    switch (e->EventHeader.EventDescriptor.Id) {
    case 10: case 42: recv = FALSE; v6 = FALSE; break;
    case 11: case 43: recv = TRUE;  v6 = FALSE; break;
    case 26: case 58: recv = FALSE; v6 = TRUE;  break;
    case 27: case 59: recv = TRUE;  v6 = TRUE;  break;
    default: return;
    }
    int alen = v6 ? 16 : 4;
    const BYTE *d = (const BYTE *)e->UserData;
    if (!d || e->UserDataLength < 8 + 2 * alen) return;
    DWORD pid, size;
    memcpy(&pid, d, 4);
    memcpy(&size, d + 4, 4);
    BYTE addr[16], a6, src[16], s6;
    if (!net_norm_addr(d + 8, v6, addr, &a6)) return;
    BOOL srcOk = net_norm_addr(d + 8 + alen, v6, src, &s6);

    AcquireSRWLockExclusive(&g_flowLock);
    if (net_is_local(addr, a6)) {
        if (!srcOk || net_is_local(src, s6)) {
            ReleaseSRWLockExclusive(&g_flowLock);
            return;
        }
        memcpy(addr, src, 16);
        a6 = s6;
    }
    DWORD h = 2166136261u;                    /* FNV-1a över adress + pid */
    for (int i = 0; i < 16; i++) h = (h ^ addr[i]) * 16777619u;
    h = (h ^ pid) * 16777619u;
    for (int i = 0; i < NF_CAP; i++) {
        NetFlow *f = &g_flows[(h + (DWORD)i) & (NF_CAP - 1)];
        if (!f->used) {
            if (g_flowCount >= NF_CAP * 3 / 4) break;   /* fullt – ovanligt, tappa paketet */
            f->used = 1;
            f->v6 = a6;
            memcpy(f->addr, addr, 16);
            f->pid = pid;
            g_flowCount++;
        } else if (f->pid != pid || f->v6 != a6 || memcmp(f->addr, addr, 16) != 0) {
            continue;
        }
        if (recv) f->down += size; else f->up += size;
        ETW_COUNT(g_etwUsed);
        break;
    }
    ReleaseSRWLockExclusive(&g_flowLock);
}

static DWORD WINAPI net_etw_thread(LPVOID unused)
{
    (void)unused;
    TRACEHANDLE t = g_etwTrace;
    ProcessTrace(&t, 1, NULL, NULL);          /* returnerar när sessionen stoppas */
    return 0;
}

typedef struct { EVENT_TRACE_PROPERTIES p; WCHAR name[64]; } EtwProps;

static void etw_props(EtwProps *ep)
{
    ZeroMemory(ep, sizeof *ep);
    ep->p.Wnode.BufferSize = sizeof *ep;
    ep->p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    ep->p.Wnode.ClientContext = 1;            /* QueryPerformanceCounter */
    ep->p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    ep->p.BufferSize = 64;                    /* KB */
    ep->p.MinimumBuffers = 4;
    ep->p.MaximumBuffers = 32;
    ep->p.FlushTimer = 1;                     /* sekunder */
    ep->p.LoggerNameOffset = offsetof(EtwProps, name);
}

static void net_etw_stop(void)
{
    EnterCriticalSection(&g_etwLock);
    if (g_etwOn) {
        EtwProps ep;
        etw_props(&ep);
        if (g_etwTrace != INVALID_PROCESSTRACE_HANDLE) CloseTrace(g_etwTrace);
        ControlTraceW(g_etwSession, NULL, &ep.p, EVENT_TRACE_CONTROL_STOP);
        if (g_etwThread) {
            WaitForSingleObject(g_etwThread, 3000);
            CloseHandle(g_etwThread);
        }
        g_etwThread = NULL;
        g_etwTrace = INVALID_PROCESSTRACE_HANDLE;
        g_etwSession = 0;
        g_etwOn = FALSE;
    }
    LeaveCriticalSection(&g_etwLock);
}

/* Stoppar en session som blivit kvar efter en krasch (kräver administratör, annars händer inget) */
static void net_etw_stop_leftover(void)
{
    EtwProps ep;
    etw_props(&ep);
    ControlTraceW(0, ETW_SESSION, &ep.p, EVENT_TRACE_CONTROL_STOP);
}

/* Vid avslut: stoppa och spärra så att detaljtråden inte hinner starta en ny session */
static void net_etw_shutdown(void)
{
    EnterCriticalSection(&g_etwLock);
    g_etwShutdown = TRUE;
    LeaveCriticalSection(&g_etwLock);
    net_etw_stop();
}

/* Startar loggningen. 0 = ok, annars Windows felkod. */
static DWORD net_etw_start(void)
{
    DWORD st = ERROR_SUCCESS;
    EnterCriticalSection(&g_etwLock);
    if (g_etwShutdown) { st = ERROR_CANCELLED; goto done; }
    if (g_etwOn) goto done;

    net_local_load();
    EtwProps ep;
    etw_props(&ep);
    st = StartTraceW(&g_etwSession, ETW_SESSION, &ep.p);
    if (st == ERROR_ALREADY_EXISTS) {         /* kvar efter en krasch – stoppa och börja om */
        etw_props(&ep);
        ControlTraceW(0, ETW_SESSION, &ep.p, EVENT_TRACE_CONTROL_STOP);
        etw_props(&ep);
        st = StartTraceW(&g_etwSession, ETW_SESSION, &ep.p);
    }
    if (st != ERROR_SUCCESS) goto done;

    st = EnableTraceEx2(g_etwSession, &kKernelNetwork, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                        TRACE_LEVEL_INFORMATION, 0x30 /* IPV4 | IPV6 */, 0, 0, NULL);
    if (st == ERROR_SUCCESS) {
        EVENT_TRACE_LOGFILEW lf;
        ZeroMemory(&lf, sizeof lf);
        lf.LoggerName = (LPWSTR)ETW_SESSION;
        lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        lf.EventRecordCallback = net_etw_event;
        g_etwTrace = OpenTraceW(&lf);
        if (g_etwTrace == INVALID_PROCESSTRACE_HANDLE) st = GetLastError() ? GetLastError() : ERROR_GEN_FAILURE;
        else if (!(g_etwThread = CreateThread(NULL, 0, net_etw_thread, NULL, 0, NULL))) st = GetLastError();
    }
    g_etwOn = TRUE;                           /* även vid fel, så att net_etw_stop städar */
    if (st != ERROR_SUCCESS) {
        LeaveCriticalSection(&g_etwLock);
        net_etw_stop();
        return st;
    }
    AcquireSRWLockExclusive(&g_flowLock);
    ZeroMemory(g_flows, sizeof g_flows);
    g_flowCount = 0;
    ReleaseSRWLockExclusive(&g_flowLock);
done:
    LeaveCriticalSection(&g_etwLock);
    return st;
}

/* Namn på adresserna. I första hand det namn programmet själv slog upp (Windows DNS-cache,
   t.ex. "rr4---sn-xxx.googlevideo.com"), annars omvänd DNS, annars bara IP-adressen. */
typedef struct { BYTE used, v6, state, prio, scanned; BYTE addr[16]; WCHAR name[64]; } NameEnt;   /* state: 0 okänt, 1 slås upp, 2 klart */
static NameEnt g_names[NN_MAX];
static int     g_nameCount;
static SRWLOCK g_nameLock = SRWLOCK_INIT;
static volatile LONG g_rdnsBusy;
static BOOL    g_wsaOk;
static ULONGLONG g_dnsScanAt;

typedef struct DnsCacheEntry { struct DnsCacheEntry *next; PWSTR name; USHORT type, len; ULONG flags; } DnsCacheEntry;
typedef BOOL (WINAPI *DnsGetCacheDataTable_fn)(DnsCacheEntry **);
static DnsGetCacheDataTable_fn p_dnsCacheTable;
static BOOL g_dnsCacheTried;

static void addr_str(const BYTE *addr, BOOL v6, WCHAR *out, int cap)
{
    if (!InetNtopW(v6 ? AF_INET6 : AF_INET, (PVOID)addr, out, (size_t)cap)) lstrcpynW(out, L"?", cap);
}

/* Anropas med g_nameLock låst */
static NameEnt *name_find(const BYTE *addr, BOOL v6)
{
    for (int i = 0; i < g_nameCount; i++)
        if (g_names[i].v6 == v6 && memcmp(g_names[i].addr, addr, 16) == 0) return &g_names[i];
    return NULL;
}

static NameEnt *name_add(const BYTE *addr, BOOL v6)
{
    NameEnt *n = name_find(addr, v6);
    if (n) return n;
    if (g_nameCount >= NN_MAX) {
        if (g_rdnsBusy) return NULL;          /* töm inte medan en uppslagning skriver i tabellen */
        g_nameCount = 0;
    }
    n = &g_names[g_nameCount++];
    ZeroMemory(n, sizeof *n);
    n->used = 1;
    n->v6 = (BYTE)v6;
    memcpy(n->addr, addr, 16);
    return n;
}

static void dns_cache_scanned(void);

/* Går igenom DNS-cachen och ger namn åt de adresser som saknar ett. */
static void dns_cache_scan(void)
{
    if (!g_dnsCacheTried) {
        g_dnsCacheTried = TRUE;
        HMODULE m = GetModuleHandleW(L"dnsapi.dll");
        if (m) p_dnsCacheTable = LOADFN(m, DnsGetCacheDataTable_fn, "DnsGetCacheDataTable");
    }
    DnsCacheEntry *list = NULL;
    if (!p_dnsCacheTable || !p_dnsCacheTable(&list)) { dns_cache_scanned(); return; }
    for (DnsCacheEntry *e = list; e; ) {
        WORD types[2] = { 0, 0 };
        if (e->type == DNS_TYPE_A) types[0] = DNS_TYPE_A;
        else if (e->type == DNS_TYPE_AAAA) types[0] = DNS_TYPE_AAAA;
        else if (e->type == DNS_TYPE_CNAME) { types[0] = DNS_TYPE_A; types[1] = DNS_TYPE_AAAA; }
        BYTE prio = e->type == DNS_TYPE_CNAME ? 2 : 1;   /* första namnet i en CNAME-kedja är det programmet bad om */
        for (int t = 0; t < 2 && types[t] && e->name; t++) {
            PDNS_RECORD rec = NULL;
            if (DnsQuery_W(e->name, types[t], DNS_QUERY_NO_WIRE_QUERY | DNS_QUERY_NO_HOSTS_FILE, NULL, &rec, NULL) != 0)
                continue;
            for (PDNS_RECORD r = rec; r; r = r->pNext) {
                BYTE a[16] = { 0 };
                BOOL v6;
                if (r->wType == DNS_TYPE_A) { memcpy(a, &r->Data.A.IpAddress, 4); v6 = FALSE; }
                else if (r->wType == DNS_TYPE_AAAA) { memcpy(a, &r->Data.AAAA.Ip6Address, 16); v6 = TRUE; }
                else continue;
                AcquireSRWLockExclusive(&g_nameLock);
                NameEnt *n = name_find(a, v6);
                if (n && n->state != 1 && prio > n->prio) {
                    lstrcpynW(n->name, e->name, 64);
                    n->prio = prio;
                    n->state = 2;
                }
                ReleaseSRWLockExclusive(&g_nameLock);
            }
            DnsRecordListFree(rec, DnsFreeRecordList);
        }
        DnsCacheEntry *next = e->next;
        if (e->name) DnsFree(e->name, DnsFreeFlat);
        DnsFree(e, DnsFreeFlat);
        e = next;
    }
    dns_cache_scanned();
}

/* Efter en genomgång av DNS-cachen: de som fortfarande saknar namn får prova omvänd DNS */
static void dns_cache_scanned(void)
{
    AcquireSRWLockExclusive(&g_nameLock);
    for (int i = 0; i < g_nameCount; i++)
        if (g_names[i].state == 0) g_names[i].scanned = 1;
    ReleaseSRWLockExclusive(&g_nameLock);
}

typedef struct { BYTE addr[16]; BOOL v6; } RdnsJob;

static DWORD WINAPI rdns_work(LPVOID arg)
{
    RdnsJob *j = (RdnsJob *)arg;
    WCHAR host[NI_MAXHOST];
    host[0] = 0;
    SOCKADDR_STORAGE ss;
    ZeroMemory(&ss, sizeof ss);
    int len;
    if (j->v6) {
        struct sockaddr_in6 *s = (struct sockaddr_in6 *)&ss;
        s->sin6_family = AF_INET6;
        memcpy(&s->sin6_addr, j->addr, 16);
        len = sizeof *s;
    } else {
        struct sockaddr_in *s = (struct sockaddr_in *)&ss;
        s->sin_family = AF_INET;
        memcpy(&s->sin_addr, j->addr, 4);
        len = sizeof *s;
    }
    BOOL ok = GetNameInfoW((SOCKADDR *)&ss, len, host, NI_MAXHOST, NULL, 0, NI_NAMEREQD) == 0 && host[0];
    AcquireSRWLockExclusive(&g_nameLock);
    NameEnt *n = name_find(j->addr, j->v6);
    if (n && n->state == 1) {
        if (ok) lstrcpynW(n->name, host, 64);
        n->state = 2;                             /* tomt namn = visa IP-adressen */
    }
    ReleaseSRWLockExclusive(&g_nameLock);
    InterlockedDecrement(&g_rdnsBusy);
    HeapFree(GetProcessHeap(), 0, j);
    return 0;
}

/* Namnet för en adress (eller IP-adressen tills vidare). Startar uppslagningar vid behov. */
static void net_host(const BYTE *addr, BOOL v6, WCHAR *out, int cap, BOOL *missing)
{
    AcquireSRWLockExclusive(&g_nameLock);
    NameEnt *n = name_add(addr, v6);
    BOOL have = n && n->state == 2 && n->name[0];
    if (have) lstrcpynW(out, n->name, cap);
    if (n && n->state == 0) *missing = TRUE;
    ReleaseSRWLockExclusive(&g_nameLock);
    if (!have) addr_str(addr, v6, out, cap);
}

/* Omvänd DNS för de adresser som DNS-cachen inte kände till (högst fyra åt gången). */
static void net_rdns_start(const BYTE *addr, BOOL v6)
{
    if (!g_wsaOk || g_rdnsBusy >= 4) return;
    AcquireSRWLockExclusive(&g_nameLock);
    NameEnt *n = name_find(addr, v6);
    BOOL go = n && n->state == 0 && n->scanned;
    if (go) n->state = 1;
    ReleaseSRWLockExclusive(&g_nameLock);
    if (!go) return;
    RdnsJob *j = (RdnsJob *)HeapAlloc(GetProcessHeap(), 0, sizeof *j);
    if (j) {
        memcpy(j->addr, addr, 16);
        j->v6 = v6;
        InterlockedIncrement(&g_rdnsBusy);
        if (QueueUserWorkItem(rdns_work, j, WT_EXECUTELONGFUNCTION)) return;
        InterlockedDecrement(&g_rdnsBusy);
        HeapFree(GetProcessHeap(), 0, j);
    }
    AcquireSRWLockExclusive(&g_nameLock);
    if ((n = name_find(addr, v6)) != NULL) n->state = 2;
    ReleaseSRWLockExclusive(&g_nameLock);
}

/* Adresserna mellan intervallen. Hastigheten räknas över ett glidande fönster på några sekunder:
   händelserna levereras i omgångar (ungefär en gång i sekunden) och hamnar inte alltid i rätt
   intervall, så ett enskilt intervall kan visa noll och nästa det dubbla. */
#define NET_WIN 3
typedef struct {
    BYTE    v6;
    BYTE    addr[16];
    DWORD   pid;                         /* det program som drog mest mot adressen senast */
    ULONG64 pidBytes;
    ULONG64 down[NET_WIN], up[NET_WIN];  /* byte per intervall i fönstret */
    double  rDown, rUp;                  /* Mbit/s */
} NetAddr;
static NetAddr   g_addrs[NA_MAX];
static int       g_addrCount;
static NetFlow   g_flowCopy[NF_CAP];
static ULONGLONG g_flowSwapAt;
static int       g_netIntervals;
static double    g_winSec[NET_WIN];

static void net_detail_reset(void)
{
    g_addrCount = 0;
    g_flowSwapAt = 0;
    g_netIntervals = 0;
    ZeroMemory(g_winSec, sizeof g_winSec);
}

static void net_detail_sample(NetDetail *d)
{
    ZeroMemory(d, sizeof *d);
    d->sampled = TRUE;
    d->link = -1;

    NET_IFINDEX idx = g_netIf;
    if (idx) {
        MIB_IF_ROW2 row;
        ZeroMemory(&row, sizeof row);
        row.InterfaceIndex = idx;
        if (GetIfEntry2(&row) == NO_ERROR) {
            lstrcpynW(d->adapter, row.Alias, 64);
            if (row.ReceiveLinkSpeed && row.ReceiveLinkSpeed != (ULONG64)-1) d->link = (double)row.ReceiveLinkSpeed / 1e6;
        }
    }

#ifdef RM_TEST   /* testbygge med RM_FAKE satt: påhittade värden för att se layouten utan administratör */
    if (GetEnvironmentVariableW(L"RM_FAKE", NULL, 0)) {
        static const WCHAR *hosts[] = { L"rr4---sn-a5mekn6d.googlevideo.com", L"a.rtmp.youtube.com",
                                        L"lb-140-82-112-21-iad.github.com", L"2a00:1450:400f:80d::200e" };
        static const WCHAR *apps[] = { L"chrome", L"RelayBroadcast", L"git-remote-https", L"svchost" };
        static const double dn[] = { 41.03, 0.12, 0.4, 0.02 }, upv[] = { 0.31, 6.6, 0.0, 0.01 };
        d->ready = TRUE;
        d->nTop = 4;
        for (int i = 0; i < 4; i++) {
            lstrcpynW(d->top[i].host, hosts[i], 64);
            lstrcpynW(d->top[i].app, apps[i], 40);
            d->top[i].down = dn[i];
            d->top[i].up = upv[i];
        }
        return;
    }
#endif
    if (!g_wsaOk) {
        WSADATA w;
        g_wsaOk = WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }
    DWORD st = net_etw_start();
    if (st != ERROR_SUCCESS) {
        if (!g_netIntervals) diag("Nätverksrutan: loggningen startade inte (fel %lu)", (unsigned long)st);
        d->state = st == ERROR_ACCESS_DENIED ? 1 : 2;
        d->err = st;
        return;
    }

    /* Ta flödena sedan förra gången */
    ULONGLONG now = GetTickCount64();
    if (g_netIntervals % 10 == 9) net_local_load();
    AcquireSRWLockExclusive(&g_flowLock);
    memcpy(g_flowCopy, g_flows, sizeof g_flows);
    ZeroMemory(g_flows, sizeof g_flows);
    g_flowCount = 0;
    ReleaseSRWLockExclusive(&g_flowLock);
    double sec = g_flowSwapAt ? (double)(now - g_flowSwapAt) / 1000.0 : 0;
    g_flowSwapAt = now;
    if (sec <= 0.2) return;                   /* första gången: mätningen har just börjat */

    int slot = g_netIntervals % NET_WIN;
    g_winSec[slot] = sec;
    for (int i = 0; i < g_addrCount; i++) {
        g_addrs[i].down[slot] = g_addrs[i].up[slot] = 0;
        g_addrs[i].pidBytes = 0;
    }
    for (int i = 0; i < NF_CAP; i++) {
        const NetFlow *f = &g_flowCopy[i];
        if (!f->used) continue;
        NetAddr *a = NULL;
        for (int k = 0; k < g_addrCount && !a; k++)
            if (g_addrs[k].v6 == f->v6 && memcmp(g_addrs[k].addr, f->addr, 16) == 0) a = &g_addrs[k];
        if (!a) {
            if (g_addrCount >= NA_MAX) {      /* ersätt den med minst trafik i fönstret */
                int low = 0;
                ULONG64 lowB = (ULONG64)-1;
                for (int k = 0; k < g_addrCount; k++) {
                    ULONG64 b = 0;
                    for (int w = 0; w < NET_WIN; w++) b += g_addrs[k].down[w] + g_addrs[k].up[w];
                    if (b < lowB) { lowB = b; low = k; }
                }
                a = &g_addrs[low];
            } else {
                a = &g_addrs[g_addrCount++];
            }
            ZeroMemory(a, sizeof *a);
            a->v6 = f->v6;
            memcpy(a->addr, f->addr, 16);
        }
        a->down[slot] += f->down;
        a->up[slot] += f->up;
        if (f->down + f->up > a->pidBytes) { a->pidBytes = f->down + f->up; a->pid = f->pid; }
    }

    /* Mbit/s över fönstret; adresser utan trafik i hela fönstret släpps */
    double winSec = 0;
    for (int w = 0; w < NET_WIN; w++) winSec += g_winSec[w];
    int n = 0;
    for (int i = 0; i < g_addrCount; i++) {
        NetAddr *a = &g_addrs[i];
        ULONG64 down = 0, up = 0;
        for (int w = 0; w < NET_WIN; w++) { down += a->down[w]; up += a->up[w]; }
        if (down + up == 0) continue;
        a->rDown = (double)down * 8.0 / 1e6 / winSec;
        a->rUp = (double)up * 8.0 / 1e6 / winSec;
        g_addrs[n++] = *a;
    }
    g_addrCount = n;
    g_netIntervals++;
#ifdef RM_DIAG
    if (g_netIntervals % 5 == 1) {
        char ids[256];
        int o = 0;
        ids[0] = 0;
        for (int i = 0; i < 64 && o < 200; i++)
            if (g_etwIds[i]) o += snprintf(ids + o, sizeof ids - (size_t)o, " %d:%ld", i, (long)g_etwIds[i]);
        diag("Nätverksrutan: %ld händelser, %ld räknade, %d adresser, %d lokala adresser, id:%s",
             (long)g_etwEvents, (long)g_etwUsed, g_addrCount, g_localCount, ids);
        for (int i = 0; i < g_addrCount && i < 5; i++) {
            WCHAR a[64];
            addr_str(g_addrs[i].addr, g_addrs[i].v6, a, 64);
            diag("  %ls pid %lu: ned %.3f / upp %.3f Mbit/s", a, (unsigned long)g_addrs[i].pid, g_addrs[i].rDown, g_addrs[i].rUp);
        }
    }
#endif
    d->ready = TRUE;

    /* De största, minst ~2,5 kB/s */
    int pick[NET_TOP], np = 0;
    while (np < NET_TOP) {
        int best = -1;
        for (int i = 0; i < g_addrCount; i++) {
            double v = g_addrs[i].rDown + g_addrs[i].rUp;
            BOOL taken = FALSE;
            for (int k = 0; k < np; k++) taken |= pick[k] == i;
            if (!taken && v >= 0.02 && (best < 0 || v > g_addrs[best].rDown + g_addrs[best].rUp)) best = i;
        }
        if (best < 0) break;
        pick[np++] = best;
    }

    BOOL missing = FALSE;
    const SysProc *snap = np ? proc_snapshot() : NULL;
    for (int k = 0; k < np; k++) {
        const NetAddr *a = &g_addrs[pick[k]];
        NetItem *it = &d->top[k];
        it->down = a->rDown;
        it->up = a->rUp;
        net_host(a->addr, a->v6, it->host, 64, &missing);
        if (a->pid == 0 || a->pid == 4) lstrcpynW(it->app, L"System", 40);
        else {
            _snwprintf(it->app, 40, L"pid %lu", (unsigned long)a->pid);
            it->app[39] = 0;
            for (const SysProc *p = snap; p; p = proc_next(p))
                if ((DWORD)(ULONG_PTR)p->UniqueProcessId == a->pid) { proc_name(p, it->app, 40); break; }
        }
    }
    d->nTop = np;

    /* Okända namn: först DNS-cachen (högst var 3:e sekund), sedan omvänd DNS */
    if (missing && now - g_dnsScanAt > 3000) {
        g_dnsScanAt = now;
        dns_cache_scan();
        for (int k = 0; k < np; k++) {
            BOOL dummy = FALSE;
            net_host(g_addrs[pick[k]].addr, g_addrs[pick[k]].v6, d->top[k].host, 64, &dummy);
        }
    }
    for (int k = 0; k < np; k++)
        net_rdns_start(g_addrs[pick[k]].addr, g_addrs[pick[k]].v6);
}

static DWORD WINAPI detail_thread(LPVOID unused)
{
    (void)unused;
    DWORD idleWait = INFINITE;
    LONG prevWant = 0;
    for (;;) {
        LONG want = get(&g_detWant);
        if (want == 1 && prevWant != 1)
            g_detailEngines.samples = 0;                         /* ny ruta: mät från nu, inte sedan förra gången */
        if (want != 3 && prevWant == 3)
            net_etw_stop();                           /* nätverksloggningen körs bara medan rutan är öppen */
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
        } else if (idleWait == 0) {          /* släpp PDH-frågan och minnet när rutorna är stängda */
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

/* ------------------------------------------------------------------------- */
/* CPU-temperatur via PawnIO (signerad drivrutin) + IntelMSR-modulen.
   Pratar direkt med drivrutinen (samma anrop som PawnIOLib.dll gör), så ingen DLL behövs. */

#define PIO_DEVICE_TYPE       41394
#define IOCTL_PIO_LOAD_BINARY CTL_CODE(PIO_DEVICE_TYPE, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PIO_EXECUTE_FN  CTL_CODE(PIO_DEVICE_TYPE, 0x841, METHOD_BUFFERED, FILE_ANY_ACCESS)

static HANDLE g_pio = INVALID_HANDLE_VALUE;

#define MSR_IA32_THERM_STATUS         0x19C
#define MSR_IA32_TEMPERATURE_TARGET   0x1A2
#define MSR_IA32_PACKAGE_THERM_STATUS 0x1B1

static BOOL pio_read_sensor(const char *function, ULONG sensor, ULONG64 *val)
{
    BYTE in[32 + 8];
    ZeroMemory(in, sizeof in);
    lstrcpynA((char *)in, function, 32);
    ULONG64 m = sensor;
    memcpy(in + 32, &m, 8);
    ULONG64 out = 0;
    DWORD ret = 0;
    if (!DeviceIoControl(g_pio, IOCTL_PIO_EXECUTE_FN, in, sizeof in, &out, sizeof out, &ret, NULL) || ret < 8)
        return FALSE;
    *val = out;
    return TRUE;
}

static BOOL pio_read_msr(ULONG msr, ULONG64 *val)
{
    return pio_read_sensor("ioctl_read_msr", msr, val);
}

/* Tctl includes SKU-specific cooling offsets on some first-generation parts.
   The reported-temperature register and model corrections are also documented
   by the Linux k10temp driver (drivers/hwmon/k10temp.c). */
static double amd_die_offset(const char *brand)
{
    if (strstr(brand, "Ryzen 5 1600X") || strstr(brand, "Ryzen 7 1700X") ||
        strstr(brand, "Ryzen 7 1800X")) return 20.0;
    if (strstr(brand, "Ryzen 7 2700X")) return 10.0;
    if (strstr(brand, "Ryzen Threadripper 19") || strstr(brand, "Ryzen Threadripper 29")) return 27.0;
    return 0.0;
}

static double amd_temperature(ULONG reg, double offset)
{
    double temperature = (reg >> 21) * 0.125;
    if ((reg & (1u << 19)) || (reg & 0x30000u) == 0x30000u) temperature -= 49.0;
    return temperature - offset;
}

static double amd_cpu_offset(void)
{
    int regs[4];
    char brand[49] = {0};
    __cpuid(regs, 0x80000000u);
    if ((unsigned int)regs[0] >= 0x80000004u) {
        for (int i = 0; i < 3; i++) {
            __cpuid(regs, 0x80000002u + i);
            memcpy(brand + 16 * i, regs, 16);
        }
    }
    return amd_die_offset(brand);
}

static BOOL pawnio_open(enum TemperatureCpu cpu)
{
    WCHAR mod[MAX_PATH];
    const WCHAR *name = temperature_module(cpu);
    if (!name) return FALSE;
    module_path(mod, name);
    if (!pawnio_installed()) { diag("PawnIO: drivrutinen saknas (ingen tjänst PawnIO)"); set_temp_status(L"CPU temperature: PawnIO is not installed"); return FALSE; }
    if (!file_exists(mod)) { diag("PawnIO: %ls is missing", name); set_temp_status(L"CPU temperature: module is missing"); return FALSE; }

    static const WCHAR *paths[] = { L"\\\\?\\GLOBALROOT\\Device\\PawnIO", L"\\\\.\\PawnIO" };
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD err = 0;
    for (int i = 0; i < 2 && h == INVALID_HANDLE_VALUE; i++) {
        h = CreateFileW(paths[i], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            diag("PawnIO: kunde inte öppna %ls (fel %lu)", paths[i], err);
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        set_temp_status(err == ERROR_ACCESS_DENIED ? L"CPU temperature: needs administrator"
                                                   : L"CPU temperature: driver not responding (restart?)");
        return FALSE;
    }

    /* Läs in modulen (signerad av PawnIO:s utvecklare – drivrutinen vägrar annars) */
    HANDLE f = CreateFileW(mod, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { CloseHandle(h); return FALSE; }
    LARGE_INTEGER sz;
    BOOL okSize = GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < 4 * 1024 * 1024;
    BYTE *blob = okSize ? (BYTE *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)sz.QuadPart) : NULL;
    DWORD rd = 0;
    BOOL okRead = blob && ReadFile(f, blob, (DWORD)sz.QuadPart, &rd, NULL) && rd == (DWORD)sz.QuadPart;
    CloseHandle(f);
    if (!okRead) {
        if (blob) HeapFree(GetProcessHeap(), 0, blob);
        CloseHandle(h);
        diag("PawnIO: could not read %ls", name);
        return FALSE;
    }
    DWORD ret = 0;
    BOOL loaded = DeviceIoControl(h, IOCTL_PIO_LOAD_BINARY, blob, rd, NULL, 0, &ret, NULL);
    DWORD lerr = loaded ? 0 : GetLastError();
    HeapFree(GetProcessHeap(), 0, blob);
    if (!loaded) {
        diag("PawnIO: modulen kunde inte laddas (fel %lu)", lerr);
        set_temp_status(L"CPU temperature: module failed to load");
        CloseHandle(h);
        return FALSE;
    }
    diag("PawnIO: loaded %ls", name);
    g_pio = h;
    return TRUE;
}

/* Läser paket- och kärntemperaturer. Kärntemperaturen läses på varje logisk kärna för sig. */
static BOOL pawnio_sample(int tjMax)
{
    ULONG64 v;
    if (!pio_read_msr(MSR_IA32_PACKAGE_THERM_STATUS, &v))
        return FALSE;
    put(&g_cpuTemp, (double)(tjMax - (int)((v >> 16) & 0x7F)));

    int n = (int)GetActiveProcessorCount(0);
    if (n > MAX_CORES) n = MAX_CORES;
    HANDLE th = GetCurrentThread();
    for (int i = 0; i < n; i++) {
        if (!SetThreadAffinityMask(th, (DWORD_PTR)1 << i)) {
            put(&g_coreTemp[i], NAN);
            continue;
        }
        if (pio_read_msr(MSR_IA32_THERM_STATUS, &v) && (v & 0x80000000ULL))
            put(&g_coreTemp[i], (double)(tjMax - (int)((v >> 16) & 0x7F)));
        else
            put(&g_coreTemp[i], NAN);
    }
    DWORD_PTR proc = 0, sys = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc)
        SetThreadAffinityMask(th, proc);
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* Reserv: CPU-temperatur via WMI från LibreHardwareMonitor / OpenHardwareMonitor */

static double wmi_read_cpu_temp(IWbemServices *svc, BOOL *queryOk)
{
    BSTR wql = SysAllocString(L"WQL");
    BSTR q   = SysAllocString(L"SELECT Name, Value, Identifier FROM Sensor WHERE SensorType='Temperature'");
    IEnumWbemClassObject *en = NULL;
    double best = NAN, any = NAN;

    *queryOk = FALSE;
    if (wql && q && SUCCEEDED(IWbemServices_ExecQuery(svc, wql, q,
            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &en))) {
        *queryOk = TRUE;
        IWbemClassObject *o = NULL;
        ULONG n = 0;
        while (IEnumWbemClassObject_Next(en, 3000, 1, &o, &n) == WBEM_S_NO_ERROR && n == 1) {
            VARIANT vId, vName, vVal;
            VariantInit(&vId);
            VariantInit(&vName);
            VariantInit(&vVal);
            if (SUCCEEDED(IWbemClassObject_Get(o, L"Identifier", 0, &vId, NULL, NULL)) &&
                SUCCEEDED(IWbemClassObject_Get(o, L"Name", 0, &vName, NULL, NULL)) &&
                SUCCEEDED(IWbemClassObject_Get(o, L"Value", 0, &vVal, NULL, NULL)) &&
                vId.vt == VT_BSTR && vId.bstrVal && vName.vt == VT_BSTR && vName.bstrVal) {
                double val = NAN;
                if (vVal.vt == VT_R4) val = vVal.fltVal;
                else if (vVal.vt == VT_R8) val = vVal.dblVal;
                if (!isnan(val) && val > 0.0 && val < 150.0 && wcsstr(vId.bstrVal, L"cpu/")) {
                    if (isnan(any) || val > any) any = val;
                    if (wcsstr(vName.bstrVal, L"Tctl") || wcsstr(vName.bstrVal, L"Package")) {
                        if (isnan(best) || val > best) best = val;
                    }
                }
            }
            VariantClear(&vId);
            VariantClear(&vName);
            VariantClear(&vVal);
            IWbemClassObject_Release(o);
            o = NULL;
        }
        IEnumWbemClassObject_Release(en);
    }
    SysFreeString(wql);
    SysFreeString(q);
    return isnan(best) ? any : best;
}

static DWORD WINAPI temp_thread(LPVOID unused)
{
    (void)unused;

    /* 1) Egen mätning via PawnIO om vi är administratör och drivrutin + modul finns */
    enum TemperatureCpu cpu = temperature_cpu();
    if (cpu == CPU_AMD_UNSUPPORTED) { set_temp_status(L"CPU temperature: unavailable"); return 0; }
    diag("Start: admin=%d, CPU sensor=%d, PawnIO installed=%d", g_elevated, cpu, pawnio_installed());
    if (!g_elevated && pawnio_ready())
        set_temp_status(L"CPU temperature: needs administrator");
    BOOL opened = g_elevated && pawnio_open(cpu);
    if (opened && cpu == CPU_AMD_ZEN) {
        double offset = amd_cpu_offset();
        for (int failed = 0; failed < 10; ) {
            ULONG64 raw = 0;
            if (pio_read_sensor("ioctl_read_smn", 0x59800u, &raw) && raw && raw <= UINT32_MAX && raw != UINT32_MAX) {
                put(&g_cpuTemp, amd_temperature((ULONG)raw, offset));
                set_temp_status(offset ? L"CPU temperature: PawnIO (Tdie)" : L"CPU temperature: PawnIO (Tctl/Tdie)");
                InterlockedExchange(&g_tempSource, 3);  /* package sensor only */
                failed = 0;
            } else {
                put(&g_cpuTemp, NAN);
                failed++;
            }
            Sleep(1000);
        }
        CloseHandle(g_pio);
        g_pio = INVALID_HANDLE_VALUE;
        InterlockedExchange(&g_tempSource, 0);
        set_temp_status(L"CPU temperature: module stopped responding");
    }
    if (opened && cpu == CPU_INTEL) {
        ULONG64 v = 0;
        int tjMax = 100;
        if (pio_read_msr(MSR_IA32_TEMPERATURE_TARGET, &v)) {
            int t = (int)((v >> 16) & 0xFF);
            if (t >= 50 && t <= 130) tjMax = t;
            diag("PawnIO: TjMax = %d (MSR 0x1A2 = 0x%llx)", tjMax, (unsigned long long)v);
        } else {
            diag("PawnIO: kunde inte läsa MSR 0x1A2 (fel %lu)", GetLastError());
        }
        if (pio_read_msr(MSR_IA32_PACKAGE_THERM_STATUS, &v))
            diag("PawnIO: paket = %d °C (MSR 0x1B1 = 0x%llx)", tjMax - (int)((v >> 16) & 0x7F), (unsigned long long)v);
        else
            diag("PawnIO: kunde inte läsa MSR 0x1B1 (fel %lu)", GetLastError());
        set_temp_status(L"CPU temperature: PawnIO \u2713");
        InterlockedExchange(&g_tempSource, 1);
        int fails = 0;
        for (;;) {
            if (pawnio_sample(tjMax)) fails = 0;
            else if (++fails > 10) break;          /* drivrutinen försvann – gå över till reserven */
            Sleep(1000);
        }
        InterlockedExchange(&g_tempSource, 0);
        put(&g_cpuTemp, NAN);
        diag("PawnIO: slutade svara – går över till reserven");
        set_temp_status(L"CPU temperature: PawnIO stopped responding");
    }

    /* 2) Reserv: LibreHardwareMonitor via WMI */
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED)))
        return 0;
    CoInitializeSecurity(NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT,
                         RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE, NULL);
    IWbemLocator *loc = NULL;
    if (FAILED(CoCreateInstance(&CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWbemLocator, (void **)&loc)) || !loc) {
        CoUninitialize();
        return 0;
    }
    static const WCHAR *namespaces[] = { L"ROOT\\LibreHardwareMonitor", L"ROOT\\OpenHardwareMonitor" };
    IWbemServices *svc = NULL;
    for (;;) {
        if (!svc) {
            for (int i = 0; i < 2 && !svc; i++) {
                BSTR ns = SysAllocString(namespaces[i]);
                IWbemServices *s = NULL;
                if (ns && SUCCEEDED(IWbemLocator_ConnectServer(loc, ns, NULL, NULL, NULL, 0, NULL, NULL, &s)) && s) {
                    CoSetProxyBlanket((IUnknown *)s, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE);
                    svc = s;
                }
                SysFreeString(ns);
            }
            if (!svc) {
                put(&g_cpuTemp, NAN);
                InterlockedExchange(&g_tempSource, 0);
                Sleep(15000);
                continue;
            }
        }
        BOOL ok = FALSE;
        double t = wmi_read_cpu_temp(svc, &ok);
        put(&g_cpuTemp, t);
        InterlockedExchange(&g_tempSource, isnan(t) ? 0 : 2);
        if (!ok) {
            IWbemServices_Release(svc);
            svc = NULL;
            Sleep(15000);
            continue;
        }
        Sleep(isnan(t) ? 10000 : 2000);
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Autostart: som administratör via Schemaläggaren (inget UAC-fönster vid inloggning),
   annars via HKCU\...\Run. */

/* Fail closed on junctions and custom writable ACLs inside Program Files.
   Only privileged owners and writers may control the path to an elevated image. */
static BOOL privileged_sid(PSID sid, PSID installerSid)
{
    return sid && (IsWellKnownSid(sid, WinBuiltinAdministratorsSid) ||
                   IsWellKnownSid(sid, WinLocalSystemSid) || EqualSid(sid, installerSid));
}

static BOOL protected_component(const WCHAR *path, PSID installerSid)
{
    HANDLE h = CreateFileW(path, READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BY_HANDLE_FILE_INFORMATION info;
    PSID owner = NULL;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    BOOL ok = GetFileInformationByHandle(h, &info) &&
              !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
              GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &owner, NULL, &acl, NULL, &sd) == ERROR_SUCCESS &&
              acl && privileged_sid(owner, installerSid);
    const DWORD unsafe = GENERIC_WRITE | GENERIC_ALL | WRITE_OWNER | WRITE_DAC | DELETE |
                         FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
                         FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD;
    for (DWORD i = 0; ok && i < acl->AceCount; i++) {
        ACE_HEADER *header = NULL;
        if (!GetAce(acl, i, (void **)&header)) { ok = FALSE; break; }
        if (header->AceFlags & INHERIT_ONLY_ACE) continue;
        if (header->AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) { ok = FALSE; break; }
        ACCESS_ALLOWED_ACE *ace = (ACCESS_ALLOWED_ACE *)header;
        if ((ace->Mask & unsafe) && !privileged_sid((PSID)&ace->SidStart, installerSid))
            ok = FALSE;
    }
    LocalFree(sd);
    CloseHandle(h);
    return ok;
}

static BOOL protected_executable(const WCHAR *path)
{
    WCHAR full[MAX_PATH], root[MAX_PATH];
    PWSTR known = NULL;
    if (!path || !*path || PathIsRelativeW(path) || wcsstr(path, L"..") ||
        FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &known))) return FALSE;
    DWORD rootLen = GetFullPathNameW(known, MAX_PATH, root, NULL);
    CoTaskMemFree(known);
    DWORD len = GetFullPathNameW(path, MAX_PATH, full, NULL);
    if (!rootLen || rootLen >= MAX_PATH || !len || len >= MAX_PATH || len <= rootLen ||
        CompareStringOrdinal(full, rootLen, root, rootLen, TRUE) != CSTR_EQUAL ||
        full[rootLen] != L'\\' || !full[rootLen + 1]) return FALSE;
    PSID installerSid = NULL;
    /* NT SERVICE\TrustedInstaller */
    if (!ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
                                &installerSid)) return FALSE;
    BOOL ok = TRUE;
    for (DWORD i = rootLen; ok && i <= len; i++) {
        if (full[i] && full[i] != L'\\') continue;
        WCHAR saved = full[i];
        full[i] = 0;
        ok = protected_component(full, installerSid);
        full[i] = saved;
    }
    LocalFree(installerSid);
    return ok;
}

static BOOL task_starts_this_copy(IRegisteredTask *task)
{
    ITaskDefinition *definition = NULL;
    IActionCollection *actions = NULL;
    IAction *action = NULL;
    IExecAction *exec = NULL;
    BSTR command = NULL;
    LONG count = 0;
    BOOL matches = SUCCEEDED(IRegisteredTask_get_Definition(task, &definition)) &&
        SUCCEEDED(ITaskDefinition_get_Actions(definition, &actions)) &&
        SUCCEEDED(IActionCollection_get_Count(actions, &count)) && count == 1 &&
        SUCCEEDED(IActionCollection_get_Item(actions, 1, &action)) &&
        SUCCEEDED(IAction_QueryInterface(action, &IID_IExecAction, (void **)&exec)) &&
        SUCCEEDED(IExecAction_get_Path(exec, &command)) && command;
    if (matches) {
        PathUnquoteSpacesW(command);
        matches = CompareStringOrdinal(command, -1, g_exePath, -1, TRUE) == CSTR_EQUAL;
    }
    SysFreeString(command);
    if (exec) IExecAction_Release(exec);
    if (action) IAction_Release(action);
    if (actions) IActionCollection_Release(actions);
    if (definition) ITaskDefinition_Release(definition);
    return matches;
}

enum TaskOperation { TASK_QUERY_NAMED, TASK_MATCH_EXEC, TASK_REMOVE_NAMED, TASK_REGISTER_NAMED };

static HRESULT scheduler_task(enum TaskOperation op, const WCHAR *name, const WCHAR *xml)
{
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return init;
    ITaskService *service = NULL;
    ITaskFolder *folder = NULL;
    IRegisteredTask *task = NULL;
    VARIANT empty;
    VariantInit(&empty);
    BSTR root = SysAllocString(L"\\");
    BSTR taskName = SysAllocString(name);
    BSTR definition = xml ? SysAllocString(xml) : NULL;
    HRESULT hr = E_OUTOFMEMORY;
    if (root && taskName && (!xml || definition))
        hr = CoCreateInstance(&CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER,
                              &IID_ITaskService, (void **)&service);
    if (SUCCEEDED(hr)) hr = ITaskService_Connect(service, empty, empty, empty, empty);
    if (SUCCEEDED(hr)) hr = ITaskService_GetFolder(service, root, &folder);
    if (SUCCEEDED(hr)) {
        switch (op) {
        case TASK_QUERY_NAMED: hr = ITaskFolder_GetTask(folder, taskName, &task); break;
        case TASK_MATCH_EXEC:
            hr = ITaskFolder_GetTask(folder, taskName, &task);
            if (SUCCEEDED(hr) && !task_starts_this_copy(task)) hr = S_FALSE;
            break;
        case TASK_REMOVE_NAMED: hr = ITaskFolder_DeleteTask(folder, taskName, 0); break;
        case TASK_REGISTER_NAMED:
            hr = ITaskFolder_RegisterTask(folder, taskName, definition, TASK_CREATE_OR_UPDATE,
                                          empty, empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, &task);
            break;
        }
    }
    if (task) IRegisteredTask_Release(task);
    if (folder) ITaskFolder_Release(folder);
    if (service) ITaskService_Release(service);
    SysFreeString(definition);
    SysFreeString(taskName);
    SysFreeString(root);
    if (SUCCEEDED(init)) CoUninitialize();
    return hr;
}

static BOOL session_account(WCHAR *user, size_t cap)
{
    WCHAR *name = NULL, *domain = NULL;
    DWORD bytes;
    BOOL ok = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                          WTSUserName, &name, &bytes) && name && *name &&
              WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                          WTSDomainName, &domain, &bytes) && domain;
    if (ok) {
        int n = swprintf(user, cap, L"%ls%ls%ls", domain, *domain ? L"\\" : L"", name);
        ok = n > 0 && (size_t)n < cap;
    }
    if (domain) WTSFreeMemory(domain);
    if (name) WTSFreeMemory(name);
    return ok;
}

static BOOL task_create(void)
{
    WCHAR user[512], escapedUser[2560], exe[MAX_PATH * 5], xml[8192];
    if (!session_account(user, 512) || !xml_escape(user, escapedUser, 2560) ||
        !xml_escape(g_exePath, exe, MAX_PATH * 5)) return FALSE;
    int n = swprintf(xml, 8192,
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <RegistrationInfo><Description>ResourceMonitor i aktivitetsfältet</Description></RegistrationInfo>\r\n"
        L"  <Triggers><LogonTrigger><Enabled>true</Enabled><UserId>%ls</UserId><Delay>PT3S</Delay></LogonTrigger></Triggers>\r\n"
        L"  <Principals><Principal id=\"Author\"><UserId>%ls</UserId><LogonType>InteractiveToken</LogonType>"
        L"<RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
        L"  <Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
        L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
        L"<AllowHardTerminate>true</AllowHardTerminate><StartWhenAvailable>false</StartWhenAvailable>"
        L"<RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>"
        L"<IdleSettings><StopOnIdleEnd>false</StopOnIdleEnd><RestartOnIdle>false</RestartOnIdle></IdleSettings>"
        L"<AllowStartOnDemand>true</AllowStartOnDemand><Enabled>true</Enabled><Hidden>false</Hidden>"
        L"<RunOnlyIfIdle>false</RunOnlyIfIdle><WakeToRun>false</WakeToRun>"
        L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>5</Priority></Settings>\r\n"
        L"  <Actions Context=\"Author\"><Exec><Command>\"%ls\"</Command><Arguments>" ARG_ADMIN L"</Arguments></Exec></Actions>\r\n"
        L"</Task>\r\n", escapedUser, escapedUser, exe);
    return n > 0 && n < 8192 && SUCCEEDED(scheduler_task(TASK_REGISTER_NAMED, TASK_NAME, xml));
}

/* Under alternate-credential UAC, HKCU belongs to the administrator. Resolve
   the logged-in session's account just as we do for the scheduled task. */
static LONG session_run_key(REGSAM access, BOOL create, HKEY *key)
{
    WCHAR user[512], domain[256], path[512];
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD sidSize = sizeof sid, domainSize = 256;
    SID_NAME_USE use;
    LPWSTR sidString = NULL;
    if (!session_account(user, 512) ||
        !LookupAccountNameW(NULL, user, sid, &sidSize, domain, &domainSize, &use) ||
        !ConvertSidToStringSidW(sid, &sidString)) return ERROR_NO_SUCH_USER;
    int n = swprintf(path, 512, L"%ls\\" REG_RUN_KEY, sidString);
    LocalFree(sidString);
    if (n <= 0 || n >= 512) return ERROR_INVALID_NAME;
    if (create)
        return RegCreateKeyExW(HKEY_USERS, path, 0, NULL, 0, access, NULL, key, NULL);
    return RegOpenKeyExW(HKEY_USERS, path, 0, access, key);
}

static BOOL run_value_exists(void)
{
    HKEY key;
    if (session_run_key(KEY_QUERY_VALUE, FALSE, &key) != ERROR_SUCCESS) return FALSE;
    LONG rc = RegGetValueW(key, NULL, REG_RUN_NAME, RRF_RT_REG_SZ, NULL, NULL, NULL);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

static BOOL run_starts_this_copy(void)
{
    HKEY key;
    if (session_run_key(KEY_QUERY_VALUE, FALSE, &key) != ERROR_SUCCESS) return FALSE;
    WCHAR command[MAX_PATH + 32];
    DWORD bytes = sizeof command;
    LONG rc = RegGetValueW(key, NULL, REG_RUN_NAME, RRF_RT_REG_SZ, NULL, command, &bytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) return FALSE;
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(command, &argc);
    BOOL same = argv && argc >= 1 && CompareStringOrdinal(argv[0], -1, g_exePath, -1, TRUE) == CSTR_EQUAL;
    LocalFree(argv);
    return same;
}

static BOOL run_value_set(BOOL on)
{
    HKEY key;
    LONG rc = session_run_key(KEY_SET_VALUE, on, &key);
    if (rc != ERROR_SUCCESS) return !on && rc == ERROR_FILE_NOT_FOUND;
    if (on) {
        WCHAR cmd[MAX_PATH + 32];
        int n = swprintf(cmd, MAX_PATH + 32, L"\"%ls\" " ARG_RUN_KEY, g_exePath);
        rc = n > 0 && n < MAX_PATH + 32 ?
             RegSetValueExW(key, REG_RUN_NAME, 0, REG_SZ, (const BYTE *)cmd, (DWORD)((n + 1) * sizeof(WCHAR))) :
             ERROR_INVALID_DATA;
    } else {
        rc = RegDeleteValueW(key, REG_RUN_NAME);
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

static BOOL g_taskExists;

static BOOL autostart_enabled(void)
{
    return g_taskExists || run_value_exists();
}

static BOOL remove_task(void)
{
    HRESULT hr = scheduler_task(TASK_QUERY_NAMED, TASK_NAME, NULL);
    if (SUCCEEDED(hr)) hr = scheduler_task(TASK_REMOVE_NAMED, TASK_NAME, NULL);
    g_taskExists = FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    return !g_taskExists;
}

static BOOL autostart_set(BOOL on)
{
    if (on && g_elevated && protected_executable(g_exePath)) {
        if (!task_create()) return FALSE;
        g_taskExists = TRUE;
        return run_value_set(FALSE);
    }
    /* Remove obsolete elevated tasks before changing the Run entry. */
    BOOL removed = remove_task();
    if (on && !removed) return FALSE;
    return run_value_set(on) && removed;
}

/* ------------------------------------------------------------------------- */
/* Fönster, typsnitt och ritning */

static HWND   g_hwnd;                /* mätaren; barnfönster i aktivitetsfältet när g_embedded */
static HWND   g_host;                /* osynligt fönster på toppnivå: tar emot TaskbarCreated m.m. och äger menyn */
static BOOL   g_embedded;            /* mätaren ligger inbäddad i Shell_TrayWnd och följer med fältet in i band 6 */
static BOOL   g_exiting;             /* vi avslutar själva – annars betyder WM_DESTROY att Utforskaren försvann */
static UINT   g_dpi = 96;
static int    g_w = 1, g_h = 1;
static BOOL   g_light;
static BOOL   g_hidden;
static BOOL   g_dragging;
static BOOL   g_hasPos;
static int    g_hoverBlk = -1;       /* block under musen som går att klicka på (CPU, GPU, RAM) */
static int    g_offRight, g_offBottom;
static UINT   g_msgTaskbarCreated;

static HDC     g_outDC, g_maskDC;
static HBITMAP g_outBmp, g_maskBmp;
static HGDIOBJ g_outOld, g_maskOld;
static DWORD  *g_outBits, *g_maskBits;
static int     g_bufW, g_bufH;

/* Typsnitt: Barlow Condensed (SIL OFL) med tabellsiffror infrusna, omdöpt till "RM Broadcast …".
 * Inbakat i exe-filen och laddat bara för den här processen – inget installeras i Windows. */
#define FONT_CAP L"RM Broadcast SemiBold"
#define FONT_VAL L"RM Broadcast Bold"
#define FONT_SUB L"RM Broadcast Medium"
#define FONT_SANS FONT_CAP
#define FONT_MONO FONT_SUB
#define IDR_FONT_MEDIUM   201
#define IDR_FONT_SEMIBOLD 202
#define IDR_FONT_BOLD     203

static HFONT g_fCap, g_fVal, g_fSub;   /* rubrik (CPU), värde (30), detalj (48°, %, GB) */
static int   g_capAsc, g_capH, g_valAsc, g_track;

/* Fem block: CPU, GPU, RAM, C:, NÄTVERK (ned + upp) */
#define NBLK 5
#define BLK_NET 4
static int g_bx[NBLK], g_bw[NBLK];
static int g_arrW, g_arrH, g_arrGap, g_netGap, g_netValW;
static int g_capBase, g_valBase, g_barY, g_barH, g_padX, g_gap;

static BOOL read_light_theme(void)
{
    DWORD v = 0, sz = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS)
        return v != 0;
    return FALSE;
}

static BOOL taskbar_rects(RECT *tb, RECT *tray)
{
    HWND t = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!t || !GetWindowRect(t, tb) || tb->right <= tb->left)
        return FALSE;
    HWND n = FindWindowExW(t, NULL, L"TrayNotifyWnd", NULL);
    int tbw = tb->right - tb->left;
    if (!n || !GetWindowRect(n, tray) || tray->right - tray->left <= 0 ||
        tray->right - tray->left > tbw / 2 || tray->left < tb->left || tray->right > tb->right) {
        *tray = *tb;
        tray->left = tb->right - MulDiv(280, (int)g_dpi, 96);
    }
    return TRUE;
}

static void load_position(void)
{
    DWORD has = 0, a = 0, b = 0, sz = sizeof(DWORD);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_KEY, L"HasPos", RRF_RT_REG_DWORD, NULL, &has, &sz) == ERROR_SUCCESS && has) {
        sz = sizeof(DWORD);
        if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_KEY, L"OffRight", RRF_RT_REG_DWORD, NULL, &a, &sz) != ERROR_SUCCESS) return;
        sz = sizeof(DWORD);
        if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_KEY, L"OffBottom", RRF_RT_REG_DWORD, NULL, &b, &sz) != ERROR_SUCCESS) return;
        g_offRight = (int)a;
        g_offBottom = (int)b;
        g_hasPos = TRUE;
    }
}

static void save_position(void)
{
    RECT tb, tray, wr;
    if (!taskbar_rects(&tb, &tray) || !GetWindowRect(g_hwnd, &wr))
        return;
    g_offRight = tb.right - wr.left;
    g_offBottom = tb.bottom - wr.top;
    g_hasPos = TRUE;
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS) {
        DWORD one = 1, a = (DWORD)g_offRight, b = (DWORD)g_offBottom;
        RegSetValueExW(k, L"OffRight", 0, REG_DWORD, (const BYTE *)&a, sizeof a);
        RegSetValueExW(k, L"OffBottom", 0, REG_DWORD, (const BYTE *)&b, sizeof b);
        RegSetValueExW(k, L"HasPos", 0, REG_DWORD, (const BYTE *)&one, sizeof one);
        RegCloseKey(k);
    }
}

static void reset_position(void)
{
    g_hasPos = FALSE;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        DWORD zero = 0;
        RegSetValueExW(k, L"HasPos", 0, REG_DWORD, (const BYTE *)&zero, sizeof zero);
        RegCloseKey(k);
    }
}

static void free_buffers(void)
{
    if (g_outDC)  { SelectObject(g_outDC, g_outOld);  DeleteDC(g_outDC);  g_outDC = NULL; }
    if (g_maskDC) { SelectObject(g_maskDC, g_maskOld); DeleteDC(g_maskDC); g_maskDC = NULL; }
    if (g_outBmp)  { DeleteObject(g_outBmp);  g_outBmp = NULL; }
    if (g_maskBmp) { DeleteObject(g_maskBmp); g_maskBmp = NULL; }
    g_outBits = g_maskBits = NULL;
    g_bufW = g_bufH = 0;
}

static BOOL make_dib(int w, int h, HDC *dc, HBITMAP *bmp, HGDIOBJ *old, DWORD **bits)
{
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(NULL);
    *dc = CreateCompatibleDC(screen);
    ReleaseDC(NULL, screen);
    if (!*dc) return FALSE;
    void *p = NULL;
    *bmp = CreateDIBSection(*dc, &bi, DIB_RGB_COLORS, &p, NULL, 0);
    if (!*bmp || !p) return FALSE;
    *old = SelectObject(*dc, *bmp);
    *bits = (DWORD *)p;
    return TRUE;
}

static BOOL ensure_buffers(int w, int h)
{
    if (w == g_bufW && h == g_bufH && g_outBits && g_maskBits)
        return TRUE;
    free_buffers();
    if (!make_dib(w, h, &g_outDC, &g_outBmp, &g_outOld, &g_outBits) ||
        !make_dib(w, h, &g_maskDC, &g_maskBmp, &g_maskOld, &g_maskBits)) {
        free_buffers();
        return FALSE;
    }
    g_bufW = w;
    g_bufH = h;
    return TRUE;
}

static BOOL dw_measure(HFONT f, const WCHAR *s, int extra, int *w);
static void dw_fonts_reset(void);

static void load_embedded_font(int id)
{
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(id), (LPCWSTR)RT_RCDATA);
    if (!r) return;
    HGLOBAL g = LoadResource(NULL, r);
    DWORD size = SizeofResource(NULL, r);
    void *p = g ? LockResource(g) : NULL;
    DWORD count = 0;
    if (p && size)
        AddFontMemResourceEx(p, size, NULL, &count);
}

static HFONT create_font(const WCHAR *face, int tenthsPt, BYTE quality)
{
    HFONT f = CreateFontW(-MulDiv(tenthsPt, (int)g_dpi, 720), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, quality,
                          DEFAULT_PITCH | FF_DONTCARE, face);
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, f);
    WCHAR got[LF_FACESIZE] = L"";
    GetTextFaceW(dc, LF_FACESIZE, got);
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    if (_wcsicmp(got, face) != 0) {      /* typsnittet saknas – Segoe UI hellre än Windows reservval */
        DeleteObject(f);
        f = CreateFontW(-MulDiv(tenthsPt, (int)g_dpi, 720), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, quality,
                        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    }
    return f;
}

static int g_layoutTaskbarH = -1;

static void make_fonts(void)
{
    g_layoutTaskbarH = -1;
    if (g_maskDC) SelectObject(g_maskDC, GetStockObject(SYSTEM_FONT));
    dw_fonts_reset();
    if (g_fCap) DeleteObject(g_fCap);
    if (g_fVal) DeleteObject(g_fVal);
    if (g_fSub) DeleteObject(g_fSub);
    g_fCap = create_font(FONT_CAP, 83, ANTIALIASED_QUALITY);    /* 11 px */
    g_fVal = create_font(FONT_VAL, 143, ANTIALIASED_QUALITY);   /* 19 px */
    g_fSub = create_font(FONT_SUB, 83, ANTIALIASED_QUALITY);    /* 11 px */
}

static int text_w_ex(HDC dc, HFONT f, int extra, const WCHAR *s)
{
    int dw;
    if ((f == g_fCap || f == g_fVal || f == g_fSub) && dw_measure(f, s, extra, &dw))
        return dw;                       /* mätarens text ritas med DirectWrite – mät likadant */
    SIZE sz;
    HGDIOBJ old = SelectObject(dc, f);
    int oldExtra = SetTextCharacterExtra(dc, extra);
    BOOL ok = GetTextExtentPoint32W(dc, s, (int)wcslen(s), &sz);
    SetTextCharacterExtra(dc, oldExtra);
    SelectObject(dc, old);
    return ok ? sz.cx - (extra > 0 ? extra : 0) : 0;   /* sista tecknet behöver ingen spärrning */
}

static int text_w(HDC dc, HFONT f, const WCHAR *s) { return text_w_ex(dc, f, 0, s); }

static const WCHAR *k_capText[NBLK] = { L"CPU", L"GPU", L"RAM", L"System disk", L"Network" };

/* Mallar för fasta blockbredder (så att inget hoppar när siffrorna ändras) */
static void layout(int taskbarH)
{
    if (taskbarH == g_layoutTaskbarH) return;
    HDC dc = GetDC(NULL);
    if (!dc) return;
    TEXTMETRICW tc, tv;
    HGDIOBJ old = SelectObject(dc, g_fCap);
    GetTextMetricsW(dc, &tc);
    SelectObject(dc, g_fVal);
    GetTextMetricsW(dc, &tv);
    SelectObject(dc, old);

    int u = (int)g_dpi;
    g_track = 0;                             /* rubrikerna skrivs i gemener/versaler – ingen spärrning */
    g_capAsc = tc.tmAscent - tc.tmInternalLeading / 2;
    g_capH = g_capAsc + MulDiv(2, u, 96);
    g_valAsc = tv.tmAscent - tv.tmInternalLeading;
    g_barH = max2(2, MulDiv(2, u, 96));

    int gapLabel = MulDiv(8, u, 96);
    int gapSuffix = MulDiv(2, u, 96);
    int subPct = text_w(dc, g_fSub, L"%");
    int subGB = text_w(dc, g_fSub, L"GB");
    int capW[NBLK];
    for (int i = 0; i < NBLK; i++)
        capW[i] = text_w_ex(dc, g_fCap, g_track, k_capText[i]);

    int tempW = text_w(dc, g_fSub, L"100°");
    g_bw[0] = max2(capW[0] + gapLabel + tempW, text_w(dc, g_fVal, L"100") + gapSuffix + subPct);
    g_bw[1] = max2(capW[1] + gapLabel + tempW, text_w(dc, g_fVal, L"100") + gapSuffix + subPct);
    g_bw[2] = max2(capW[2] + gapLabel + text_w(dc, g_fSub, L"free"), text_w(dc, g_fVal, L"99.9") + gapSuffix + subGB);
    /* Nätverk: ▼ 245,3   ▲ 12,1 */
    g_arrW = MulDiv(7, u, 96);
    g_arrH = MulDiv(6, u, 96);
    g_arrGap = MulDiv(4, u, 96);
    g_netGap = MulDiv(18, u, 96);
    g_netValW = text_w(dc, g_fVal, L"999,9");
    int mbW = text_w(dc, g_fSub, L"Mbit/s");
    g_bw[3] = max2(capW[3] + gapLabel + text_w(dc, g_fSub, L"free"), text_w(dc, g_fVal, L"999") + gapSuffix + subGB);
    g_bw[BLK_NET] = max2(capW[BLK_NET] + gapLabel + mbW, 2 * (g_arrW + g_arrGap + g_netValW) + g_netGap);
    ReleaseDC(NULL, dc);

    g_padX = MulDiv(8, u, 96);
    g_gap = MulDiv(16, u, 96);
    g_bx[0] = g_padX;
    for (int i = 1; i < NBLK; i++)
        g_bx[i] = g_bx[i - 1] + g_bw[i - 1] + g_gap;
    g_w = g_bx[NBLK - 1] + g_bw[NBLK - 1] + g_padX;

    /* Vertikalt: rubrikrad, värderad, tunn stapel */
    int gap1 = MulDiv(2, u, 96), gap2 = MulDiv(5, u, 96);   /* som i design B */
    int total = g_capH + gap1 + g_valAsc + gap2 + g_barH;
    g_h = taskbarH > total + MulDiv(8, u, 96) ? taskbarH : total + MulDiv(12, u, 96);
    int top = (g_h - total) / 2;
    g_capBase = top + g_capAsc;
    g_valBase = top + g_capH + gap1 + g_valAsc;
    g_barY = g_valBase + gap2;
    g_layoutTaskbarH = taskbarH;
}

/* ---- Ritning med förmultiplicerad alfa ---- */

static void blend_px(DWORD *px, COLORREF c, int a)
{
    if (a <= 0) return;
    if (a > 255) a = 255;
    DWORD d = *px;
    int inv = 255 - a;
    int oa = a + (int)(d >> 24) * inv / 255;
    int orr = GetRValue(c) * a / 255 + (int)((d >> 16) & 0xFF) * inv / 255;
    int og = GetGValue(c) * a / 255 + (int)((d >> 8) & 0xFF) * inv / 255;
    int ob = GetBValue(c) * a / 255 + (int)(d & 0xFF) * inv / 255;
    *px = ((DWORD)oa << 24) | ((DWORD)orr << 16) | ((DWORD)og << 8) | (DWORD)ob;
}

/* Fylld rektangel med rundade hörn (radie r) – kantutjämnad med 4x4 översampling i hörnen */
static void fill_rrect(int x, int y, int w, int h, int r, COLORREF c, int alpha)
{
    if (w <= 0 || h <= 0) return;
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    for (int py = max2(0, y); py < min2(g_bufH, y + h); py++) {
        for (int px = max2(0, x); px < min2(g_bufW, x + w); px++) {
            int cov = 16;
            int cx = -1, cy = -1;
            if (px < x + r) cx = x + r; else if (px >= x + w - r) cx = x + w - r - 1;
            if (py < y + r) cy = y + r; else if (py >= y + h - r) cy = y + h - r - 1;
            if (r > 0 && cx >= 0 && cy >= 0) {
                cov = 0;
                for (int sy = 0; sy < 4; sy++)
                    for (int sx = 0; sx < 4; sx++) {
                        double fx = px + (sx + 0.5) / 4.0 - (cx + 0.5);
                        double fy = py + (sy + 0.5) / 4.0 - (cy + 0.5);
                        if (fx * fx + fy * fy <= (double)r * r) cov++;
                    }
            }
            blend_px(&g_outBits[py * g_bufW + px], c, alpha * cov / 16);
        }
    }
}

/* Liten triangel (pil) – nedåt eller uppåt – kantutjämnad med 4x4 översampling */
static void fill_tri(int x, int y, int w, int h, BOOL down, COLORREF c)
{
    if (w <= 0 || h <= 0) return;
    double cx = x + w / 2.0;
    for (int py = max2(0, y); py < min2(g_bufH, y + h); py++) {
        for (int px = max2(0, x); px < min2(g_bufW, x + w); px++) {
            int cov = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    double fx = px + (sx + 0.5) / 4.0, fy = py + (sy + 0.5) / 4.0;
                    double t = down ? (fy - y) / h : (y + h - fy) / h;
                    if (t >= 0 && t <= 1 && fabs(fx - cx) <= (w / 2.0) * (1.0 - t)) cov++;
                }
            blend_px(&g_outBits[py * g_bufW + px], c, 255 * cov / 16);
        }
    }
}

/* ---- Text via DirectWrite ----
   Mätaren är ett genomskinligt fönster, så ClearType går inte att använda. DirectWrite ger ändå
   betydligt renare gråskaletext än GDI: bättre konturer och samma kontrastförstärkning som Windows
   egen text. Texten ritas i en mask med rätt polaritet för temat (ljus text på mörkt eller mörk
   text på ljust), och masken blir alfa. Saknas DirectWrite används GDI med en kontrastkurva. */

static IDWriteFactory            *g_dwf;
static IDWriteGdiInterop         *g_dwi;
static IDWriteRenderingParams    *g_dwrp;
static IDWriteBitmapRenderTarget *g_dwrt;
static DWORD                     *g_dwBits;
static int                        g_dwW, g_dwH, g_dwStride;
static BOOL                       g_dwTopDown;
static BOOL                       g_dwTried;

typedef struct { HFONT h; IDWriteFontFace *face; float em; } DwFont;
static DwFont g_dwFonts[4];
static BYTE   g_gdiLut[256];

typedef HRESULT (WINAPI *DWriteCreateFactory_fn)(DWRITE_FACTORY_TYPE, REFIID, IUnknown **);
static const GUID kIID_IDWriteFactory = { 0xb859ee5a, 0xd838, 0x4b5b, { 0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48 } };

static void gdi_lut_init(void)
{
    /* GDI:s gråskaletäckning används annars rakt av som alfa – tunt och grått mot mörk bakgrund.
       Kurvan ger fastare kanter, ungefär som Windows kontrastförstärkning. */
    for (int i = 0; i < 256; i++)
        g_gdiLut[i] = (BYTE)lround(255.0 * pow(i / 255.0, 1.0 / 1.45));
}

static BOOL dw_init(void)
{
    if (g_dwTried) return g_dwf != NULL;
    g_dwTried = TRUE;
    gdi_lut_init();
#ifdef RM_GDI_TEXT
    return FALSE;
#endif
    HMODULE m = LoadLibraryExW(L"dwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    DWriteCreateFactory_fn create = m ? (DWriteCreateFactory_fn)(void (*)(void))GetProcAddress(m, "DWriteCreateFactory") : NULL;
    if (!create || FAILED(create(DWRITE_FACTORY_TYPE_SHARED, &kIID_IDWriteFactory, (IUnknown **)&g_dwf)) || !g_dwf) {
        g_dwf = NULL;
        diag("DirectWrite saknas – GDI-text");
        return FALSE;
    }
    if (FAILED(IDWriteFactory_GetGdiInterop(g_dwf, &g_dwi)) ||
        FAILED(IDWriteFactory_CreateCustomRenderingParams(g_dwf, 1.8f, 1.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                          DWRITE_RENDERING_MODE_DEFAULT, &g_dwrp))) {
        if (g_dwi) IDWriteGdiInterop_Release(g_dwi);
        IDWriteFactory_Release(g_dwf);
        g_dwi = NULL;
        g_dwf = NULL;
        diag("DirectWrite kunde inte startas – GDI-text");
        return FALSE;
    }
    return TRUE;
}

static void dw_fonts_reset(void)
{
    for (int i = 0; i < 4; i++) {
        if (g_dwFonts[i].face) IDWriteFontFace_Release(g_dwFonts[i].face);
        g_dwFonts[i].face = NULL;
        g_dwFonts[i].h = NULL;
    }
}

/* DirectWrite-typsnittet för en GDI-font (samma inbäddade Barlow). NULL = använd GDI. */
static DwFont *dw_font(HFONT f)
{
    if (!f || !dw_init()) return NULL;
    int freeSlot = -1;
    for (int i = 0; i < 4; i++) {
        if (g_dwFonts[i].h == f) return g_dwFonts[i].face ? &g_dwFonts[i] : NULL;
        if (!g_dwFonts[i].h && freeSlot < 0) freeSlot = i;
    }
    if (freeSlot < 0) return NULL;
    DwFont *d = &g_dwFonts[freeSlot];
    d->h = f;
    d->face = NULL;
    LOGFONTW lf;
    if (!GetObjectW(f, sizeof lf, &lf)) return NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HGDIOBJ old = SelectObject(dc, f);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    if (FAILED(IDWriteGdiInterop_CreateFontFaceFromHdc(g_dwi, dc, &d->face)))
        d->face = NULL;
    SelectObject(dc, old);
    DeleteDC(dc);
    d->em = lf.lfHeight < 0 ? (float)-lf.lfHeight : (float)(tm.tmHeight - tm.tmInternalLeading);
    if (!d->face) diag("DirectWrite kunde inte använda typsnittet – GDI-text");
    return d->face ? d : NULL;
}

#define DW_MAXG 64

/* Glyfer och avancemang (GDI-kompatibla heltal – håller tecknen i pixelrutnätet) */
static int dw_glyphs(const DwFont *d, const WCHAR *s, int extra, UINT16 *gi, FLOAT *adv, float *width)
{
    UINT32 cp[DW_MAXG];
    int n = 0;
    for (; s[n] && n < DW_MAXG; n++) cp[n] = s[n];
    *width = 0;
    if (!n) return 0;
    if (FAILED(IDWriteFontFace_GetGlyphIndices(d->face, cp, (UINT32)n, gi))) return -1;
    DWRITE_FONT_METRICS fm;
    IDWriteFontFace_GetMetrics(d->face, &fm);
    DWRITE_GLYPH_METRICS gm[DW_MAXG];
    if (FAILED(IDWriteFontFace_GetGdiCompatibleGlyphMetrics(d->face, d->em, 1.0f, NULL, TRUE, gi, (UINT32)n, gm, FALSE)))
        return -1;
    for (int i = 0; i < n; i++) {
        adv[i] = (FLOAT)lround((double)gm[i].advanceWidth * d->em / fm.designUnitsPerEm) + (i < n - 1 ? (FLOAT)extra : 0.0f);
        *width += adv[i];
    }
    return n;
}

/* Bredd med DirectWrite; FALSE = mät med GDI */
static BOOL dw_measure(HFONT f, const WCHAR *s, int extra, int *w)
{
    DwFont *d = dw_font(f);
    if (!d) return FALSE;
    UINT16 gi[DW_MAXG];
    FLOAT adv[DW_MAXG];
    float width;
    if (dw_glyphs(d, s, extra, gi, adv, &width) < 0) return FALSE;
    *w = (int)ceilf(width);
    return TRUE;
}

static BOOL dw_target(int w, int h)
{
    if (g_dwrt && (g_dwW != w || g_dwH != h)) {
        if (FAILED(IDWriteBitmapRenderTarget_Resize(g_dwrt, (UINT32)w, (UINT32)h))) {
            IDWriteBitmapRenderTarget_Release(g_dwrt);
            g_dwrt = NULL;
        }
        g_dwBits = NULL;
    }
    if (!g_dwrt) {
        if (FAILED(IDWriteGdiInterop_CreateBitmapRenderTarget(g_dwi, NULL, (UINT32)w, (UINT32)h, &g_dwrt)))
            return FALSE;
        IDWriteBitmapRenderTarget_SetPixelsPerDip(g_dwrt, 1.0f);
        g_dwBits = NULL;
    }
    g_dwW = w;
    g_dwH = h;
    if (!g_dwBits) {
        DIBSECTION ds;
        HDC dc = IDWriteBitmapRenderTarget_GetMemoryDC(g_dwrt);
        HGDIOBJ bmp = GetCurrentObject(dc, OBJ_BITMAP);
        if (!bmp || GetObjectW(bmp, sizeof ds, &ds) != sizeof ds || !ds.dsBm.bmBits || ds.dsBm.bmBitsPixel != 32)
            return FALSE;
        g_dwBits = (DWORD *)ds.dsBm.bmBits;
        g_dwStride = ds.dsBm.bmWidthBytes / 4;
        /* Radordningen provas i stället för att läsas ur biHeight (GetObject rapporterar den olika) */
        RECT all = { 0, 0, w, h };
        FillRect(dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetPixelV(dc, 0, 0, RGB(255, 255, 255));
        GdiFlush();
        g_dwTopDown = (g_dwBits[0] & 0xFFFFFF) != 0;
    }
    return TRUE;
}

/* Ritar texten med DirectWrite och lägger den i utbufferten. FALSE = rita med GDI i stället. */
static BOOL dw_draw(const WCHAR *s, HFONT f, int extra, int x, int y, UINT align, COLORREF c, int alpha)
{
    DwFont *d = dw_font(f);
    if (!d || !dw_target(g_bufW, g_bufH)) return FALSE;
    UINT16 gi[DW_MAXG];
    FLOAT adv[DW_MAXG];
    float width;
    int n = dw_glyphs(d, s, extra, gi, adv, &width);
    if (n < 0) return FALSE;
    if (n == 0) return TRUE;

    HDC dc = IDWriteBitmapRenderTarget_GetMemoryDC(g_dwrt);
    RECT all = { 0, 0, g_bufW, g_bufH };
    FillRect(dc, &all, (HBRUSH)GetStockObject(g_light ? WHITE_BRUSH : BLACK_BRUSH));

    DWRITE_GLYPH_RUN run;
    ZeroMemory(&run, sizeof run);
    run.fontFace = d->face;
    run.fontEmSize = d->em;
    run.glyphCount = (UINT32)n;
    run.glyphIndices = gi;
    run.glyphAdvances = adv;
    float ox = (float)x;
    if ((align & (TA_RIGHT | TA_CENTER)) == TA_RIGHT) ox -= (float)ceilf(width);
    else if ((align & (TA_RIGHT | TA_CENTER)) == TA_CENTER) ox -= width / 2.0f;
    RECT box;
    if (FAILED(IDWriteBitmapRenderTarget_DrawGlyphRun(g_dwrt, ox, (float)y, DWRITE_MEASURING_MODE_GDI_NATURAL, &run, g_dwrp,
                                                      g_light ? RGB(0, 0, 0) : RGB(255, 255, 255), &box)))
        return FALSE;
    GdiFlush();

    int x0 = 0, x1 = g_bufW, y0 = 0, y1 = g_bufH;     /* hela ytan – billigt och oberoende av blackbox */
    (void)box;
    for (int py = y0; py < y1; py++) {
        const DWORD *row = g_dwBits + (size_t)(g_dwTopDown ? py : g_dwH - 1 - py) * (size_t)g_dwStride;
        DWORD *out = g_outBits + (size_t)py * (size_t)g_bufW;
        for (int px = x0; px < x1; px++) {
            int v = (int)((row[px] >> 8) & 0xFF);          /* grön kanal = täckning */
            int m = g_light ? 255 - v : v;
            if (m) blend_px(&out[px], c, m * alpha / 255);
        }
    }
    return TRUE;
}

typedef struct { const WCHAR *s; int x, y; UINT align; HFONT font; int extra; COLORREF c; } Text;

/* Kantutjämnad text: ritas vit i en mask och färgas sedan in i utbufferten. */
static void draw_text(const Text *t, int dx, int dy, COLORREF c, int alpha)
{
    if (dw_draw(t->s, t->font, t->extra, t->x + dx, t->y + dy, t->align, c, alpha))
        return;
    RECT all = { 0, 0, g_bufW, g_bufH };
    FillRect(g_maskDC, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SelectObject(g_maskDC, t->font);
    SetTextCharacterExtra(g_maskDC, t->extra);
    SetTextAlign(g_maskDC, t->align | TA_BASELINE | TA_NOUPDATECP);
    TextOutW(g_maskDC, t->x + dx, t->y + dy, t->s, (int)wcslen(t->s));
    SetTextCharacterExtra(g_maskDC, 0);
    GdiFlush();
    int n = g_bufW * g_bufH;
    for (int i = 0; i < n; i++) {
        int m = g_gdiLut[(g_maskBits[i] >> 8) & 0xFF];
        if (m) blend_px(&g_outBits[i], c, m * alpha / 255);
    }
}

typedef struct {
    COLORREF cap, value, sub, track, accent, warn, hot, warnText, hotText, hover, shadow;
    int trackA, hoverA, shadowA;
} Palette;

static Palette palette(void)
{
    Palette p;
    if (g_light) {
        p.cap = RGB(0x5F, 0x66, 0x70);  p.value = RGB(0x14, 0x17, 0x1C);  p.sub = RGB(0x5F, 0x66, 0x70);
        p.track = RGB(0, 0, 0);          p.trackA = 30;
        p.accent = RGB(0x3B, 0x82, 0xF6); p.warn = RGB(0xC4, 0x92, 0x2A); p.hot = RGB(0xC4, 0x2F, 0x28);
        p.warnText = RGB(0x9A, 0x6A, 0x00); p.hotText = RGB(0xC4, 0x2F, 0x28);
        p.hover = RGB(0, 0, 0); p.hoverA = 18;
        p.shadow = RGB(0xFF, 0xFF, 0xFF); p.shadowA = 0;
    } else {
        p.cap = RGB(0x9C, 0xA3, 0xAE);  p.value = RGB(0xEE, 0xF1, 0xF5);  p.sub = RGB(0x8E, 0x95, 0xA0);
        p.track = RGB(0xFF, 0xFF, 0xFF); p.trackA = 34;
        p.accent = RGB(0x5B, 0x9D, 0xFF); p.warn = RGB(0xE8, 0xAB, 0x2F); p.hot = RGB(0xE8, 0x43, 0x3D);
        p.warnText = RGB(0xF0, 0xC0, 0x60); p.hotText = RGB(0xFF, 0x8A, 0x84);
        p.hover = RGB(0xFF, 0xFF, 0xFF); p.hoverA = 20;
        p.shadow = RGB(0, 0, 0); p.shadowA = 110;
    }
    return p;
}

static COLORREF level_color(const Palette *p, LONG v, int warn, int hot)
{
    if (v != NOVAL && v >= hot * 10) return p->hot;
    if (v != NOVAL && v >= warn * 10) return p->warn;
    return p->accent;
}

static COLORREF temp_text_color(const Palette *p, LONG v, int warn, int hot)
{
    if (v == NOVAL) return p->sub;
    if (v >= hot * 10) return p->hotText;
    if (v >= warn * 10) return p->warnText;
    return p->sub;
}

static void render(void)
{
    if (!g_hwnd || !ensure_buffers(g_w, g_h))
        return;

    int n = g_bufW * g_bufH;
    for (int i = 0; i < n; i++)
        g_outBits[i] = 0x01000000;          /* alfa 1: osynligt men klickbart */

    SetBkMode(g_maskDC, TRANSPARENT);
    SetTextColor(g_maskDC, RGB(255, 255, 255));
    Palette p = palette();

    LONG cpu = get(&g_cpuLoad), cpuT = get(&g_cpuTemp);
    LONG gpu = get(&g_gpuLoad), gpuT = get(&g_gpuTemp);
    LONG ram = get(&g_ramFree), ramPct = get(&g_ramUsedPct);
    LONG disk = get(&g_diskFree), diskPct = get(&g_diskUsedPct);
    LONG down = get(&g_netDown), up = get(&g_netUp);
    LONG downPct = get(&g_netDownPct), upPct = get(&g_netUpPct);

    /* Hover på CPU-, GPU-, RAM- och nätverksblocken visar att det går att klicka */
    if (g_hoverBlk >= 0) {
        int m = MulDiv(5, (int)g_dpi, 96);
        int vy = MulDiv(4, (int)g_dpi, 96);
        fill_rrect(g_bx[g_hoverBlk] - m, vy, g_bw[g_hoverBlk] + 2 * m, g_h - 2 * vy, MulDiv(5, (int)g_dpi, 96), p.hover, p.hoverA);
    }

    WCHAR vCpu[16], vGpu[16], vRam[16], vDisk[16], vDown[16], vUp[16], tCpu[16], tGpu[16];
    const WCHAR *diskUnit = L"GB";
    if (disk == NOVAL) lstrcpynW(vDisk, L"\u2013", 16);
    else if (disk < 10000) _snwprintf(vDisk, 16, L"%ld", (long)((disk + 5) / 10));          /* 412 GB */
    else { LONG tb = (disk + 512) / 1024; _snwprintf(vDisk, 16, L"%ld.%ld", (long)(tb / 10), (long)(tb % 10)); diskUnit = L"TB"; }
    vDisk[15] = 0;
    fmt_int(vCpu, ARRAYSIZE(vCpu), cpu);
    fmt_int(vGpu, ARRAYSIZE(vGpu), gpu);
    fmt_dec(vRam, ARRAYSIZE(vRam), ram);
    fmt_dec(vDown, ARRAYSIZE(vDown), down);
    fmt_dec(vUp, ARRAYSIZE(vUp), up);
    fmt_temp(tCpu, ARRAYSIZE(tCpu), cpuT);
    fmt_temp(tGpu, ARRAYSIZE(tGpu), gpuT);

    HDC dc = g_maskDC;
    int sfx = MulDiv(2, (int)g_dpi, 96);
    COLORREF upCol = g_light ? RGB(0x5F, 0x66, 0x70) : RGB(0x9C, 0xA3, 0xAE);

    /* CPU, GPU, RAM, C:: rubrik + detalj, värde + enhet */
    const WCHAR *values[4] = { vCpu, vGpu, vRam, vDisk };
    const WCHAR *suffix[4] = { L"%", L"%", L"GB", diskUnit };
    const WCHAR *right[4]  = { tCpu, tGpu, L"free", L"free" };
    COLORREF rightCol[4]   = { temp_text_color(&p, cpuT, 80, 90), temp_text_color(&p, gpuT, 78, 86), p.sub, p.sub };
    LONG bars[4]           = { cpu, gpu, ramPct, diskPct };
    COLORREF barCol[4]     = { level_color(&p, cpu, 70, 90), level_color(&p, gpu, 70, 90),
                               level_color(&p, ramPct, 85, 95), level_color(&p, diskPct, 85, 95) };

    Text texts[24];
    int k = 0;
    for (int i = 0; i < 4; i++) {
        int x = g_bx[i], r = g_bx[i] + g_bw[i];
        texts[k++] = (Text){ k_capText[i], x, g_capBase, TA_LEFT, g_fCap, g_track, p.cap };
        texts[k++] = (Text){ right[i], r, g_capBase, TA_RIGHT, g_fSub, 0, rightCol[i] };
        texts[k++] = (Text){ values[i], x, g_valBase, TA_LEFT, g_fVal, 0, p.value };
        texts[k++] = (Text){ suffix[i], x + text_w(dc, g_fVal, values[i]) + sfx, g_valBase, TA_LEFT, g_fSub, 0, p.sub };
    }

    /* NÄTVERK: ▼ ned   ▲ upp, med var sin stapel */
    int nx = g_bx[BLK_NET], nr = g_bx[BLK_NET] + g_bw[BLK_NET];
    int halfW = (g_bw[BLK_NET] - g_netGap) / 2;
    int ux = nx + halfW + g_netGap;
    texts[k++] = (Text){ k_capText[BLK_NET], nx, g_capBase, TA_LEFT, g_fCap, g_track, p.cap };
    texts[k++] = (Text){ L"Mbit/s", nr, g_capBase, TA_RIGHT, g_fSub, 0, p.sub };
    texts[k++] = (Text){ vDown, nx + g_arrW + g_arrGap, g_valBase, TA_LEFT, g_fVal, 0, p.value };
    texts[k++] = (Text){ vUp, ux + g_arrW + g_arrGap, g_valBase, TA_LEFT, g_fVal, 0, p.value };

    if (p.shadowA)
        for (int i = 0; i < k; i++)
            draw_text(&texts[i], 0, 1, p.shadow, p.shadowA);
    for (int i = 0; i < k; i++)
        draw_text(&texts[i], 0, 0, texts[i].c, 255);

    int arrY = g_valBase - g_valAsc / 2 - g_arrH / 2;
    fill_tri(nx, arrY, g_arrW, g_arrH, TRUE, p.accent);
    fill_tri(ux, arrY, g_arrW, g_arrH, FALSE, upCol);

    /* Tunna staplar under värdena */
    for (int i = 0; i < 4; i++) {
        fill_rrect(g_bx[i], g_barY, g_bw[i], g_barH, g_barH / 2, p.track, p.trackA);
        if (bars[i] != NOVAL && bars[i] > 0) {
            int fw = (int)((LONGLONG)g_bw[i] * bars[i] / 1000);
            fill_rrect(g_bx[i], g_barY, max2(fw, g_barH), g_barH, g_barH / 2, barCol[i], 255);
        }
    }
    int nbx[2] = { nx, ux }, nbw[2] = { halfW, nr - ux };
    LONG nb[2] = { downPct, upPct };
    COLORREF nc[2] = { p.accent, upCol };
    for (int i = 0; i < 2; i++) {
        fill_rrect(nbx[i], g_barY, nbw[i], g_barH, g_barH / 2, p.track, p.trackA);
        if (nb[i] != NOVAL && nb[i] > 0) {
            int fw = (int)((LONGLONG)nbw[i] * nb[i] / 1000);
            fill_rrect(nbx[i], g_barY, max2(fw, g_barH), g_barH, g_barH / 2, nc[i], 255);
        }
    }

    POINT src = { 0, 0 };
    SIZE size = { g_w, g_h };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_hwnd, NULL, NULL, &size, g_outDC, &src, 0, &bf, ULW_ALPHA);
}

/* Ligger aktivitetsfältet ovanför oss i z-ordningen? */
static BOOL taskbar_above_us(void)
{
    HWND tray = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tray) return FALSE;
    int guard = 0;
    for (HWND w = GetWindow(g_hwnd, GW_HWNDPREV); w && guard < 4096; w = GetWindow(w, GW_HWNDPREV), guard++)
        if (w == tray) return TRUE;
    return FALSE;
}

/* När Sök eller Start öppnas flyttar Windows aktivitetsfältet till fönsterlager (band) 6 och låter det ligga kvar där
   så länge fältet är aktivt. Ett vanligt fönster i band 1 kan aldrig läggas ovanför det, hur TOPMOST det än är.
   Som barnfönster i Shell_TrayWnd har mätaren inget eget band – den ritas som en del av fältet och följer med. */
static BOOL embed_in_taskbar(HWND w)
{
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tb) return FALSE;
    SetWindowLongW(w, GWL_STYLE, (GetWindowLongW(w, GWL_STYLE) & ~WS_POPUP) | WS_CHILD);
    SetWindowLongW(w, GWL_EXSTYLE, GetWindowLongW(w, GWL_EXSTYLE) & ~WS_EX_TOPMOST);
    SetParent(w, tb);
    BOOL ok = GetAncestor(w, GA_PARENT) == tb;
    if (!ok) {                       /* gick inte: tillbaka till ett vanligt fönster överst */
        SetParent(w, NULL);
        SetWindowLongW(w, GWL_STYLE, (GetWindowLongW(w, GWL_STYLE) & ~WS_CHILD) | WS_POPUP);
        SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    diag("Inbäddning i aktivitetsfältet: %s (admin=%d)", ok ? "ja" : "nej", g_elevated);
    return ok;
}

/* Ligger ett syskon i aktivitetsfältet ovanför den inbäddade mätaren? */
static BOOL sibling_above_us(void)
{
    return GetWindow(g_hwnd, GW_HWNDPREV) != NULL;
}

static void place(void)
{
    if (g_dragging || !g_hwnd)
        return;
    RECT tb, tray;
    if (!taskbar_rects(&tb, &tray)) {
        MONITORINFO pm;
        pm.cbSize = sizeof pm;
        POINT origin = { 0, 0 };
        if (!GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &pm))
            return;
        tb = pm.rcMonitor;
        tb.top = tb.bottom - MulDiv(48, (int)g_dpi, 96);
        tray = tb;
        tray.left = tb.right - MulDiv(280, (int)g_dpi, 96);
    }

    int tbh = tb.bottom - tb.top;
    int oldW = g_w, oldH = g_h;
    layout(tbh);
    if (g_w != oldW || g_h != oldH)
        render();

    int x, y;
    if (g_hasPos) {
        x = tb.right - g_offRight;
        y = tb.bottom - g_offBottom;
    } else {
        x = tray.left - g_w - MulDiv(8, (int)g_dpi, 96);
        y = tb.top + (tbh - g_h) / 2;
    }

    HMONITOR mon = MonitorFromRect(&tb, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(mon, &mi)) {
        if (x + g_w > mi.rcMonitor.right) x = mi.rcMonitor.right - g_w;
        if (x < mi.rcMonitor.left) x = mi.rcMonitor.left;
        if (y + g_h > mi.rcMonitor.bottom) y = mi.rcMonitor.bottom - g_h;
        if (y < mi.rcMonitor.top) y = mi.rcMonitor.top;
    }

    RECT wr;
    GetWindowRect(g_hwnd, &wr);

    if (g_embedded) {
        /* Ett barnfönster syns bara inom föräldern: håll mätaren inom aktivitetsfältet, även om ett sparat läge
           från tiden som vanligt fönster ligger utanför. Barnfönster placeras relativt fältet. */
        if (x + g_w > tb.right) x = tb.right - g_w;
        if (x < tb.left) x = tb.left;
        if (y + g_h > tb.bottom) y = tb.bottom - g_h;
        if (y < tb.top) y = tb.top;
        BOOL moved = wr.left != x || wr.top != y;
        BOOL raise = sibling_above_us();
        if (moved || raise)
            SetWindowPos(g_hwnd, raise ? HWND_TOP : NULL, x - tb.left, y - tb.top, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | (raise ? 0 : SWP_NOZORDER) | (moved ? 0 : SWP_NOMOVE));
        return;
    }

    BOOL moved = wr.left != x || wr.top != y;
    BOOL raise = taskbar_above_us();
    if (moved || raise)
        SetWindowPos(g_hwnd, raise ? HWND_TOPMOST : NULL, x, y, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | (raise ? 0 : SWP_NOZORDER) | (moved ? 0 : SWP_NOMOVE));
}

static BOOL fullscreen_active(void)
{
    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hwnd || fg == GetDesktopWindow() || fg == GetShellWindow())
        return FALSE;
    WCHAR cls[64];
    if (GetClassNameW(fg, cls, 64)) {
        if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"#32769") ||
            !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd"))
            return FALSE;
    }
    HMONITOR m = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
    if (!m || m != MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST))
        return FALSE;
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    RECT r;
    if (!GetMonitorInfoW(m, &mi) || !GetWindowRect(fg, &r))
        return FALSE;
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top &&
           r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
}

/* ------------------------------------------------------------------------- */
/* Kärnvy: klicka på CPU så visas last (och temperatur) per logisk kärna. */

#define POP_CLASS  L"ResourceMonitorCores"
#define TIMER_POP  2

static HWND      g_pop;
static int       g_popKind;          /* 0 = CPU-kärnor, 1 = GPU, 2 = RAM, 3 = nätverk */
static LONG      g_popSeq;
static ULONGLONG g_popClosedAt;
static HFONT     g_popTitle, g_popMono, g_popBody;
static int       g_popTitleAsc, g_popBodyH, g_popHeadH, g_popW, g_popH, g_popLines;
static int       g_popCols, g_popRows, g_popCellW, g_popRowH, g_popPad, g_popTitleH, g_popBarW;
static int       g_popLabelW, g_popValW, g_popTempW, g_popColGap, g_popMonoH, g_popTick, g_popNetRowH;
static BOOL      g_popTemps;

/* RelayBroadcasts färger */
#define RB_PANEL       RGB(0x11, 0x13, 0x18)
#define RB_LINE        RGB(0x1D, 0x21, 0x29)
#define RB_LINE_STRONG RGB(0x28, 0x2E, 0x38)
#define RB_TEXT_STRONG RGB(0xEE, 0xF1, 0xF5)
#define RB_TEXT_2      RGB(0x7D, 0x83, 0x8D)
#define RB_ACCENT      RGB(0x3B, 0x82, 0xF6)
#define RB_WARN        RGB(0xE8, 0xAB, 0x2F)
#define RB_ERROR       RGB(0xE8, 0x43, 0x3D)
#define RB_WARN_TEXT   RGB(0xF0, 0xC0, 0x60)
#define RB_ERROR_TEXT  RGB(0xFF, 0x8A, 0x84)

static COLORREF pop_col(int which)
{
    if (!g_light) {
        switch (which) {
        case 0: return RB_PANEL;
        case 1: return RB_LINE;
        case 2: return RB_TEXT_STRONG;
        case 3: return RB_TEXT_2;
        default: return RB_LINE_STRONG;
        }
    }
    switch (which) {
    case 0: return RGB(0xF6, 0xF7, 0xF9);
    case 1: return RGB(0xE2, 0xE5, 0xEA);
    case 2: return RGB(0x14, 0x17, 0x1C);
    case 3: return RGB(0x5F, 0x66, 0x70);
    default: return RGB(0xD0, 0xD5, 0xDC);
    }
}

static COLORREF load_color(LONG v)
{
    if (v >= 900) return RB_ERROR;
    if (v >= 700) return RB_WARN;
    return RB_ACCENT;
}

static void pop_layout_detail(void);

static void pop_layout(void)
{
    if (g_popTitle) DeleteObject(g_popTitle);
    if (g_popMono) DeleteObject(g_popMono);
    if (g_popBody) DeleteObject(g_popBody);
    g_popTitle = create_font(FONT_SANS, 100, CLEARTYPE_QUALITY);
    g_popMono = create_font(FONT_MONO, 90, CLEARTYPE_QUALITY);
    g_popBody = create_font(FONT_MONO, 95, CLEARTYPE_QUALITY);   /* programnamn */
    if (g_popKind) {
        pop_layout_detail();
        return;
    }

    int n = (int)get(&g_coreCount);
    if (n <= 0) n = 1;
    g_popTemps = get(&g_tempSource) == 1;
    g_popCols = n <= 8 ? 1 : n <= 24 ? 2 : n <= 48 ? 3 : 4;
    g_popRows = (n + g_popCols - 1) / g_popCols;

    HDC dc = GetDC(NULL);
    g_popLabelW = text_w(dc, g_popMono, L"00");
    g_popValW = text_w(dc, g_popMono, L"100%");
    g_popTempW = g_popTemps ? text_w(dc, g_popMono, L"100°") : 0;
    TEXTMETRICW tm, tmm;
    HGDIOBJ old = SelectObject(dc, g_popTitle);
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, g_popMono);
    GetTextMetricsW(dc, &tmm);
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    g_popMonoH = tmm.tmAscent + tmm.tmDescent;

    int u = (int)g_dpi;
    g_popPad = MulDiv(14, u, 96);
    g_popTitleH = tm.tmHeight + MulDiv(10, u, 96);
    g_popRowH = MulDiv(20, u, 96);
    g_popBarW = MulDiv(96, u, 96);
    g_popColGap = MulDiv(22, u, 96);
    g_popCellW = g_popLabelW + MulDiv(8, u, 96) + g_popBarW + MulDiv(8, u, 96) + g_popValW +
                 (g_popTemps ? MulDiv(10, u, 96) + g_popTempW : 0);
}

static void pop_size(int *w, int *h)
{
    if (g_popKind) {
        *w = g_popW;
        *h = g_popH;
        return;
    }
    *w = g_popPad * 2 + g_popCols * g_popCellW + (g_popCols - 1) * g_popColGap;
    *h = g_popPad + g_popTitleH + g_popRows * g_popRowH + g_popPad - MulDiv(4, (int)g_dpi, 96);
}

static void gdi_round(HDC dc, int l, int t, int r, int b, int rad, COLORREF c)
{
    if (r <= l) return;
    HBRUSH br = CreateSolidBrush(c);
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
    RoundRect(dc, l, t, r + 1, b + 1, rad, rad);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(br);
}

static void text_at(HDC dc, HFONT f, const WCHAR *s, int x, int y, UINT align, COLORREF c)
{
    SelectObject(dc, f);
    SetTextColor(dc, c);
    SetTextAlign(dc, align | TA_NOUPDATECP);
    TextOutW(dc, x, y, s, (int)wcslen(s));
}

static COLORREF core_temp_color(LONG v)
{
    if (v == NOVAL) return pop_col(3);
    if (v >= 900) return g_light ? RGB(0xC4, 0x2F, 0x28) : RB_ERROR_TEXT;
    if (v >= 800) return g_light ? RGB(0x9A, 0x6A, 0x00) : RB_WARN_TEXT;
    return pop_col(3);
}

/* ---- GPU-, RAM- och nätverksrutorna: en lista med rader ---- */

enum { LN_BAR, LN_KV, LN_HEAD, LN_ITEM, LN_NOTE, LN_NETHEAD, LN_NET };
typedef struct {
    int   type;
    WCHAR label[64];       /* LN_NET: värdnamn eller IP-adress */
    WCHAR value[32];       /* LN_NET: ned */
    WCHAR right[16];       /* LN_HEAD: text till höger; LN_ITEM: antal processer; LN_NET: upp */
    WCHAR sub[40];         /* LN_NET: programmet */
    LONG  pct;             /* LN_BAR: % x10, < 0 = saknas */
} PopLine;
#define MAX_POP_LINES 24

static PopLine g_lines[MAX_POP_LINES];
static WCHAR   g_lnTitle[64], g_lnSub[48];

static PopLine *ln_add(int *n, int type, const WCHAR *label)
{
    static PopLine spill;
    PopLine *l = *n < MAX_POP_LINES ? &g_lines[(*n)++] : &spill;
    ZeroMemory(l, sizeof *l);
    l->type = type;
    l->pct = -1;
    lstrcpynW(l->label, label, 64);
    return l;
}

static void ln_bar(int *n, const WCHAR *label, int pct)
{
    PopLine *l = ln_add(n, LN_BAR, label);
    if (pct < 0) {
        lstrcpynW(l->value, L"–", 32);
        return;
    }
    l->pct = pct * 10;
    _snwprintf(l->value, 32, L"%d%%", pct);
    l->value[31] = 0;
}

static void ln_kv(int *n, const WCHAR *label, const WCHAR *value)
{
    PopLine *l = ln_add(n, LN_KV, label);
    lstrcpynW(l->value, value, 32);
}

static void ln_items(int *n, const TopItem *top, int count, BOOL gpu)
{
    for (int i = 0; i < count; i++) {
        PopLine *l = ln_add(n, LN_ITEM, top[i].name);
        if (top[i].count > 1) _snwprintf(l->right, 16, L"×%d", top[i].count), l->right[15] = 0;
        if (gpu) _snwprintf(l->value, 32, L"%.0f%%", top[i].value < 1.0 ? 1.0 : top[i].value), l->value[31] = 0;
        else fmt_gb(l->value, 32, top[i].value);
    }
}

static void ln_net_bar(int *n, const WCHAR *label, LONG mbit, LONG pct)
{
    PopLine *l = ln_add(n, LN_BAR, label);
    if (mbit == NOVAL) {
        lstrcpynW(l->value, L"–", 32);
        return;
    }
    WCHAR v[16];
    fmt_dec(v, ARRAYSIZE(v), mbit);
    _snwprintf(l->value, 32, L"%ls Mbit/s", v);
    l->value[31] = 0;
    l->pct = pct == NOVAL ? 0 : pct;
}

/* Bygger raderna från senaste mätningen. Returnerar antalet. */
static int build_lines(void)
{
    int n = 0;
    WCHAR b[48];
    g_lnTitle[0] = g_lnSub[0] = 0;

    if (g_popKind == 1) {
        static GpuDetail d;
        EnterCriticalSection(&g_detLock);
        d = g_gpuDet;
        LeaveCriticalSection(&g_detLock);

        lstrcpynW(g_lnTitle, d.nv && d.name[0] ? d.name : L"GPU", 64);
        if (!d.sampled) {
            ln_add(&n, LN_NOTE, L"Measuring…");
            return n;
        }
        if (d.load >= 0 && d.temp >= 0) _snwprintf(g_lnSub, 48, L"%d%% · %d°C", d.load, d.temp);
        else if (d.load >= 0) _snwprintf(g_lnSub, 48, L"%d%%", d.load);
        g_lnSub[47] = 0;

        if (d.nv) {
            ln_bar(&n, L"Core", d.load);
            ln_bar(&n, L"Memory bus", d.memLoad);
            ln_bar(&n, L"Video encode", d.enc);
            ln_bar(&n, L"Video decode", d.dec);
            if (d.vramTotal > 0) {
                PopLine *l = ln_add(&n, LN_BAR, L"VRAM");
                l->pct = (LONG)(1000.0 * d.vramUsed / d.vramTotal + 0.5);
                _snwprintf(l->value, 32, L"%.1f / %.1f GB", d.vramUsed, d.vramTotal);
                l->value[31] = 0;
            }
            if (d.clkCore >= 0) { _snwprintf(b, 48, L"%d MHz", d.clkCore); b[47] = 0; ln_kv(&n, L"Core clock", b); }
            if (d.clkMem >= 0) { _snwprintf(b, 48, L"%d MHz", d.clkMem); b[47] = 0; ln_kv(&n, L"Memory clock", b); }
            if (d.power >= 0) {
                if (d.powerLimit > 0) _snwprintf(b, 48, L"%.0f / %.0f W", d.power, d.powerLimit);
                else _snwprintf(b, 48, L"%.0f W", d.power);
                b[47] = 0;
                ln_kv(&n, L"Power", b);
            }
            if (d.fan >= 0) { _snwprintf(b, 48, L"%d%%", d.fan); b[47] = 0; ln_kv(&n, L"Fan", b); }
        } else {
            ln_bar(&n, L"Busiest engine", d.load);
            ln_add(&n, LN_NOTE, L"Temperature and VRAM unavailable");
        }

        PopLine *h = ln_add(&n, LN_HEAD, L"Top apps");
        lstrcpynW(h->right, L"GPU", 16);
        if (d.topNA) ln_add(&n, LN_NOTE, L"Per-app GPU usage is not available");
        else if (!d.topOk) ln_add(&n, LN_NOTE, L"Measuring…");
        else if (d.nTop == 0) ln_add(&n, LN_NOTE, L"No app is using the GPU right now");
        else ln_items(&n, d.top, d.nTop, TRUE);
    } else if (g_popKind == 2) {
        static RamDetail d;
        EnterCriticalSection(&g_detLock);
        d = g_ramDet;
        LeaveCriticalSection(&g_detLock);

        lstrcpynW(g_lnTitle, L"Memory", 64);
        if (!d.sampled) {
            ln_add(&n, LN_NOTE, L"Measuring…");
            return n;
        }
        if (d.installed > 0) _snwprintf(g_lnSub, 48, L"%.0f GB installed", d.installed);
        else if (d.valid) _snwprintf(g_lnSub, 48, L"%.1f GB", d.total);
        g_lnSub[47] = 0;

        PopLine *l = ln_add(&n, LN_BAR, L"In use");
        if (d.valid) {
            l->pct = (LONG)(1000.0 * d.used / d.total + 0.5);
            fmt_gb(l->value, 32, d.used);
        } else {
            lstrcpynW(l->value, L"–", 32);
        }
        fmt_gb(b, 48, d.valid ? d.avail : -1);
        ln_kv(&n, L"Available", b);
        fmt_gb(b, 48, d.cached);
        ln_kv(&n, L"Cached", b);
        if (d.commitLimit > 0) {
            _snwprintf(b, 48, L"%.1f / %.1f GB", d.commit, d.commitLimit);
            b[47] = 0;
            ln_kv(&n, L"Committed", b);
        }
        PopLine *h = ln_add(&n, LN_HEAD, L"Top apps");
        lstrcpynW(h->right, L"Memory", 16);
        if (!d.valid) ln_add(&n, LN_NOTE, L"Measuring…");
        else if (d.nTop == 0) ln_add(&n, LN_NOTE, L"No per-app data");
        else ln_items(&n, d.top, d.nTop, FALSE);
    } else {
        static NetDetail d;
        EnterCriticalSection(&g_detLock);
        d = g_netDet;
        LeaveCriticalSection(&g_detLock);

        LONG down = get(&g_netDown), up = get(&g_netUp);
        lstrcpynW(g_lnTitle, L"Network", 64);
        if (down != NOVAL && up != NOVAL) {
            WCHAR a[16], c[16];
            fmt_dec(a, ARRAYSIZE(a), down);
            fmt_dec(c, ARRAYSIZE(c), up);
            _snwprintf(g_lnSub, 48, L"%ls down · %ls up", a, c);
            g_lnSub[47] = 0;
        }

        ln_net_bar(&n, L"Download", down, get(&g_netDownPct));
        ln_net_bar(&n, L"Upload", up, get(&g_netUpPct));
        if (d.adapter[0]) ln_kv(&n, L"Adapter", d.adapter);
        if (d.link > 0) {
            if (d.link >= 1000) _snwprintf(b, 48, L"%.4g Gbit/s", d.link / 1000.0);
            else _snwprintf(b, 48, L"%.0f Mbit/s", d.link);
            b[47] = 0;
            ln_kv(&n, L"Link", b);
        }

        PopLine *h = ln_add(&n, LN_NETHEAD, L"Top addresses");
        lstrcpynW(h->value, L"Down", 32);
        lstrcpynW(h->right, L"Up", 16);
        if (d.state == 1) {
            ln_add(&n, LN_NOTE, L"Needs administrator rights");
        } else if (d.state == 2) {
            _snwprintf(b, 48, L"Not available (error %lu)", (unsigned long)d.err);
            b[47] = 0;
            ln_add(&n, LN_NOTE, b);
        } else if (!d.ready) {
            ln_add(&n, LN_NOTE, L"Measuring…");
        } else if (d.nTop == 0) {
            ln_add(&n, LN_NOTE, L"No traffic right now");
        } else {
            for (int i = 0; i < d.nTop; i++) {
                PopLine *l = ln_add(&n, LN_NET, d.top[i].host);
                lstrcpynW(l->sub, d.top[i].app, 40);
                fmt_mbit(l->value, 32, d.top[i].down);
                fmt_mbit(l->right, 16, d.top[i].up);
            }
        }
    }
    return n;
}

static int line_h(int type)
{
    return type == LN_HEAD || type == LN_NETHEAD ? g_popHeadH : type == LN_NET ? g_popNetRowH : g_popRowH;
}

static void refresh_detail_lines(void)
{
    g_popLines = build_lines();
    int rowsH = 0;
    for (int i = 0; i < g_popLines; i++)
        rowsH += line_h(g_lines[i].type);
    g_popH = 2 * g_popPad + g_popTitleH + MulDiv(2, (int)g_dpi, 96) + rowsH - MulDiv(4, (int)g_dpi, 96);
}

static void pop_layout_detail(void)
{
    int u = (int)g_dpi;
    HDC dc = GetDC(NULL);
    TEXTMETRICW tm, tmm, tmb;
    HGDIOBJ old = SelectObject(dc, g_popTitle);
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, g_popMono);
    GetTextMetricsW(dc, &tmm);
    SelectObject(dc, g_popBody);
    GetTextMetricsW(dc, &tmb);
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);

    g_popMonoH = tmm.tmAscent + tmm.tmDescent;
    g_popBodyH = tmb.tmAscent + tmb.tmDescent;
    g_popTitleAsc = tm.tmAscent;
    g_popPad = MulDiv(14, u, 96);
    g_popTitleH = tm.tmHeight + MulDiv(10, u, 96);
    g_popRowH = MulDiv(21, u, 96);
    g_popHeadH = g_popRowH + MulDiv(10, u, 96);
    g_popNetRowH = g_popBodyH + g_popMonoH + MulDiv(8, u, 96);   /* adress + program under */
    g_popW = MulDiv(g_popKind == 3 ? 400 : 320, u, 96);          /* plats för långa värdnamn */

    refresh_detail_lines();
}

static void hline(HDC dc, int l, int r, int y, COLORREF c)
{
    RECT ln = { l, y, r, y + 1 };
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &ln, b);
    DeleteObject(b);
}

static void text_clip(HDC dc, HFONT f, const WCHAR *s, int x, int y, int maxW, int h, COLORREF c)
{
    if (maxW <= 0) return;
    RECT r = { x, y, x + maxW, y + h };
    SelectObject(dc, f);
    SetTextColor(dc, c);
    SetTextAlign(dc, TA_LEFT | TA_TOP | TA_NOUPDATECP);
    DrawTextW(dc, s, -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
}

static void pop_paint_detail(HDC dc, int w)
{
    int u = (int)g_dpi;
    int n = g_popLines;
    int barH = MulDiv(6, u, 96);
    int right = w - g_popPad;

    /* Rubrik: namn till vänster (kortas med … vid behov), sammanfattning till höger */
    int subW = g_lnSub[0] ? text_w(dc, g_popMono, g_lnSub) : 0;
    int base = g_popPad + g_popTitleH - MulDiv(12, u, 96);
    text_clip(dc, g_popTitle, g_lnTitle, g_popPad, base - g_popTitleAsc,
              right - g_popPad - subW - (subW ? MulDiv(12, u, 96) : 0), g_popTitleH, pop_col(2));
    if (subW)
        text_at(dc, g_popMono, g_lnSub, right, base, TA_BASELINE | TA_RIGHT, pop_col(3));
    hline(dc, g_popPad, right, g_popPad + g_popTitleH - MulDiv(4, u, 96), pop_col(1));

    /* Kolumnbredder från innehållet */
    int labelW = 0, valW = 0, itemValW = 0;
    int netColW = text_w(dc, g_popMono, L"999.9");
    for (int i = 0; i < n; i++) {
        const PopLine *l = &g_lines[i];
        if (l->type == LN_BAR) {
            labelW = max2(labelW, text_w(dc, g_popMono, l->label));
            valW = max2(valW, text_w(dc, g_popMono, l->value));
        } else if (l->type == LN_ITEM) {
            itemValW = max2(itemValW, text_w(dc, g_popMono, l->value));
        } else if (l->type == LN_NET || l->type == LN_NETHEAD) {
            netColW = max2(netColW, max2(text_w(dc, g_popMono, l->value), text_w(dc, g_popMono, l->right)));
        }
    }
    int netDownR = right - netColW - MulDiv(14, u, 96);           /* högerkant för ned; upp längst till höger */

    int y = g_popPad + g_popTitleH + MulDiv(2, u, 96);
    for (int i = 0; i < n; i++) {
        const PopLine *l = &g_lines[i];
        int rowTop = y;
        if (l->type == LN_HEAD || l->type == LN_NETHEAD) {
            hline(dc, g_popPad, right, y + MulDiv(5, u, 96), pop_col(1));
            rowTop = y + g_popHeadH - g_popRowH;
        }
        int yMid = rowTop + g_popRowH / 2;
        int ty = yMid - g_popMonoH / 2;
        int tyb = yMid - g_popBodyH / 2;

        switch (l->type) {
        case LN_BAR: {
            text_at(dc, g_popMono, l->label, g_popPad, ty, TA_LEFT | TA_TOP, pop_col(3));
            text_at(dc, g_popMono, l->value, right, ty, TA_RIGHT | TA_TOP, l->pct >= 900 ? RB_ERROR : pop_col(2));
            int bx = g_popPad + labelW + MulDiv(12, u, 96);
            int bw = right - valW - MulDiv(12, u, 96) - bx;
            if (bw > barH) {
                gdi_round(dc, bx, yMid - barH / 2, bx + bw, yMid - barH / 2 + barH, barH, pop_col(1));
                if (l->pct > 0) {
                    int fw = (int)((LONGLONG)bw * min2((int)l->pct, 1000) / 1000);
                    gdi_round(dc, bx, yMid - barH / 2, bx + max2(fw, barH), yMid - barH / 2 + barH, barH, load_color(l->pct));
                }
            }
            break;
        }
        case LN_KV:
            text_at(dc, g_popMono, l->label, g_popPad, ty, TA_LEFT | TA_TOP, pop_col(3));
            text_at(dc, g_popMono, l->value, right, ty, TA_RIGHT | TA_TOP, pop_col(2));
            break;
        case LN_HEAD:
            text_at(dc, g_popMono, l->label, g_popPad, ty, TA_LEFT | TA_TOP, pop_col(3));
            if (l->right[0])
                text_at(dc, g_popMono, l->right, right, ty, TA_RIGHT | TA_TOP, pop_col(3));
            break;
        case LN_ITEM: {
            text_at(dc, g_popMono, l->value, right, ty, TA_RIGHT | TA_TOP, pop_col(2));
            int cntW = l->right[0] ? text_w(dc, g_popMono, l->right) + MulDiv(6, u, 96) : 0;
            int avail = right - itemValW - MulDiv(14, u, 96) - g_popPad - cntW;
            int nameW = min2(text_w(dc, g_popBody, l->label), avail);
            text_clip(dc, g_popBody, l->label, g_popPad, tyb, avail, g_popRowH, pop_col(2));
            if (cntW)
                text_at(dc, g_popMono, l->right, g_popPad + nameW + MulDiv(6, u, 96), ty, TA_LEFT | TA_TOP, pop_col(3));
            break;
        }
        case LN_NETHEAD:
            text_at(dc, g_popMono, l->label, g_popPad, ty, TA_LEFT | TA_TOP, pop_col(3));
            text_at(dc, g_popMono, l->value, netDownR, ty, TA_RIGHT | TA_TOP, pop_col(3));
            text_at(dc, g_popMono, l->right, right, ty, TA_RIGHT | TA_TOP, pop_col(3));
            break;
        case LN_NET: {
            int hy = rowTop + MulDiv(3, u, 96);                    /* värdnamn överst, program under */
            int vy = hy + (g_popBodyH - g_popMonoH) / 2;
            int avail = netDownR - netColW - MulDiv(14, u, 96) - g_popPad;
            text_clip(dc, g_popBody, l->label, g_popPad, hy, avail, g_popBodyH, pop_col(2));
            text_clip(dc, g_popMono, l->sub, g_popPad, hy + g_popBodyH, avail, g_popMonoH, pop_col(3));
            text_at(dc, g_popMono, l->value, netDownR, vy, TA_RIGHT | TA_TOP, pop_col(2));
            text_at(dc, g_popMono, l->right, right, vy, TA_RIGHT | TA_TOP, pop_col(2));
            break;
        }
        default:
            text_clip(dc, g_popBody, l->label, g_popPad, tyb, right - g_popPad, g_popRowH, pop_col(3));
            break;
        }
        y += line_h(l->type);
    }
}

static void pop_paint(HWND h, HDC target)
{
    RECT rc;
    GetClientRect(h, &rc);
    int w = rc.right, ht = rc.bottom;
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bmp = CreateCompatibleBitmap(target, w, ht);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    HBRUSH bg = CreateSolidBrush(pop_col(0));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);

    if (g_popKind) {
        pop_paint_detail(dc, w);
        BitBlt(target, 0, 0, w, ht, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(dc);
        return;
    }

    int n = (int)get(&g_coreCount);
    WCHAR buf[64];

    int base = g_popPad + g_popTitleH - MulDiv(12, (int)g_dpi, 96);
    text_at(dc, g_popTitle, L"CPU cores", g_popPad, base, TA_BASELINE | TA_LEFT, pop_col(2));
    LONG tot = get(&g_cpuLoad), t = get(&g_cpuTemp);
    WCHAR p[16], tt[16];
    fmt_int(p, ARRAYSIZE(p), tot);
    fmt_temp(tt, ARRAYSIZE(tt), t);
    if (t == NOVAL) _snwprintf(buf, 64, L"%d threads · %ls%%", n, p);
    else _snwprintf(buf, 64, L"%d threads · %ls%% · %lsC", n, p, tt);
    buf[63] = 0;
    text_at(dc, g_popMono, buf, w - g_popPad, base, TA_BASELINE | TA_RIGHT, pop_col(3));

    int lineY = g_popPad + g_popTitleH - MulDiv(4, (int)g_dpi, 96);
    RECT ln = { g_popPad, lineY, w - g_popPad, lineY + 1 };
    HBRUSH lb = CreateSolidBrush(pop_col(1));
    FillRect(dc, &ln, lb);
    DeleteObject(lb);

    int barH = MulDiv(6, (int)g_dpi, 96);
    int gap8 = MulDiv(8, (int)g_dpi, 96);
    for (int i = 0; i < n && i < MAX_CORES; i++) {
        int col = i / g_popRows, row = i % g_popRows;
        int x = g_popPad + col * (g_popCellW + g_popColGap);
        int yTop = g_popPad + g_popTitleH + row * g_popRowH + MulDiv(2, (int)g_dpi, 96);
        int yMid = yTop + g_popRowH / 2;
        int ty = yMid - g_popMonoH / 2;
        LONG v = get(&g_coreLoad[i]);
        if (v == NOVAL) v = 0;

        _snwprintf(buf, 64, L"%02d", i);
        buf[63] = 0;
        text_at(dc, g_popMono, buf, x, ty, TA_LEFT | TA_TOP, pop_col(3));
        int bx = x + g_popLabelW + gap8;
        gdi_round(dc, bx, yMid - barH / 2, bx + g_popBarW, yMid - barH / 2 + barH, barH, pop_col(1));
        int fw = (int)((LONGLONG)g_popBarW * v / 1000);
        if (fw > 0)
            gdi_round(dc, bx, yMid - barH / 2, bx + max2(fw, barH), yMid - barH / 2 + barH, barH, load_color(v));
        int vx = bx + g_popBarW + gap8 + g_popValW;
        _snwprintf(buf, 64, L"%ld%%", (long)((v + 5) / 10));
        buf[63] = 0;
        text_at(dc, g_popMono, buf, vx, ty, TA_RIGHT | TA_TOP, v >= 900 ? RB_ERROR : pop_col(2));
        if (g_popTemps) {
            LONG ct = get(&g_coreTemp[i]);
            fmt_temp(buf, ARRAYSIZE(buf), ct);
            text_at(dc, g_popMono, buf, x + g_popCellW, ty, TA_RIGHT | TA_TOP, core_temp_color(ct));
        }
    }

    BitBlt(target, 0, 0, w, ht, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

static void pop_close(void)
{
    if (g_pop) DestroyWindow(g_pop);
}

static void pop_resize(HWND h)
{
    int w, ht;
    pop_size(&w, &ht);
    RECT wr;
    GetWindowRect(h, &wr);
    if (wr.right - wr.left != w || wr.bottom - wr.top != ht)
        SetWindowPos(h, NULL, wr.left, wr.bottom - ht, w, ht, SWP_NOZORDER | SWP_NOACTIVATE);
}

static LRESULT CALLBACK pop_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        pop_paint(h, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        if (wp == TIMER_POP) {
            if ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON)) & 0x8000) {
                POINT pt;
                RECT pr, mr = { 0, 0, 0, 0 };
                GetCursorPos(&pt);
                GetWindowRect(h, &pr);
                if (g_hwnd) GetWindowRect(g_hwnd, &mr);   /* mätaren kan vara borta en stund när Utforskaren startas om */
                if (!PtInRect(&pr, pt) && !PtInRect(&mr, pt)) {
                    pop_close();
                    return 0;
                }
            }
            if (g_popKind) {
                LONG seq = get(&g_detSeq);
                if (seq != g_popSeq) {                 /* ny mätning från detaljtråden */
                    g_popSeq = seq;
                    int oldH = g_popH;
                    refresh_detail_lines();
                    if (g_popH != oldH) pop_resize(h);
                    InvalidateRect(h, NULL, FALSE);
                }
            } else if (++g_popTick % 10 == 0) {
                int n = (int)get(&g_coreCount);
                BOOL temps = get(&g_tempSource) == 1;
                if ((n > 0 && (g_popRows * g_popCols < n || (g_popRows - 1) * g_popCols >= n)) || temps != g_popTemps) {
                    pop_layout();
                    pop_resize(h);
                }
                InvalidateRect(h, NULL, FALSE);
            }
        }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE)
            PostMessageW(h, WM_CLOSE, 0, 0);
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) pop_close();
        return 0;
    case WM_DESTROY:
        KillTimer(h, TIMER_POP);
        if (g_popKind) {
            InterlockedExchange(&g_detWant, 0);
            SetEvent(g_detEvent);
        }
        if (g_popKind == 3) {                  /* nästa gång: börja om, visa inte den gamla listan */
            EnterCriticalSection(&g_detLock);
            ZeroMemory(&g_netDet, sizeof g_netDet);
            LeaveCriticalSection(&g_detLock);
        }
        g_pop = NULL;
        g_popClosedAt = GetTickCount64();
        return 0;
    default:
        return DefWindowProcW(h, msg, wp, lp);
    }
}

/* kind: 0 = CPU-kärnor, 1 = GPU, 2 = RAM, 3 = nätverk. Klick på samma block stänger, på ett annat byter ruta. */
static void pop_toggle(int kind)
{
    if (kind < 0 || kind > 3) return;
    if (g_pop) {
        BOOL same = g_popKind == kind;
        pop_close();
        if (same) return;
    } else if (GetTickCount64() - g_popClosedAt < 250) {
        return;
    }

    g_popKind = kind;
    if (kind) {
        g_popSeq = get(&g_detSeq);
        InterlockedExchange(&g_detWant, kind);
        SetEvent(g_detEvent);
    }

    pop_layout();
    int w, h;
    pop_size(&w, &h);

    RECT mr;
    GetWindowRect(g_hwnd, &mr);
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    int margin = MulDiv(10, (int)g_dpi, 96);
    int x = mr.left + g_bx[kind == 3 ? BLK_NET : kind] - MulDiv(6, (int)g_dpi, 96);
    if (x + w > mi.rcWork.right - margin) x = mi.rcWork.right - margin - w;
    if (x < mi.rcWork.left + margin) x = mi.rcWork.left + margin;
    int y = (mr.top < mi.rcWork.bottom ? mr.top : mi.rcWork.bottom) - h - margin;
    if (y < mi.rcWork.top + margin) y = mi.rcWork.top + margin;

    g_pop = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, POP_CLASS,
                            kind == 1 ? L"GPU" : kind == 2 ? L"Memory" : kind == 3 ? L"Network" : L"CPU cores", WS_POPUP,
                            x, y, w, h, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_pop) {
        InterlockedExchange(&g_detWant, 0);
        SetEvent(g_detEvent);
        return;
    }

    DWORD corner = 2;                                           /* DWMWCP_ROUND */
    DwmSetWindowAttribute(g_pop, 33, &corner, sizeof corner);
    COLORREF border = pop_col(4);
    DwmSetWindowAttribute(g_pop, 34, &border, sizeof border);   /* DWMWA_BORDER_COLOR */

    g_popTick = 0;
    ShowWindow(g_pop, SW_SHOW);
    SetForegroundWindow(g_pop);
    SetTimer(g_pop, TIMER_POP, 100, NULL);
}

/* ------------------------------------------------------------------------- */

/* Lyft mätaren direkt när aktivitetsfältet hamnar ovanpå den (klick på fältet, stängd meny, byte av
   förgrundsfönster) – annars syns ett kort blink tills nästa timerkontroll. */
static void raise_if_covered(void)
{
    static ULONGLONG windowStart;
    static int raises;
    if (!g_hwnd || g_hidden || g_dragging || !(g_embedded ? sibling_above_us() : taskbar_above_us()))
        return;
    /* Spärr mot pingpong om något annat fönster också envisas med att ligga överst */
    ULONGLONG now = GetTickCount64();
    if (now - windowStart > 1000) { windowStart = now; raises = 0; }
    if (++raises > 8)
        return;
    if (g_embedded)                  /* inbäddad: överst bland syskonen i aktivitetsfältet */
        SetWindowPos(g_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    else
        SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

/* Avsluta på riktigt: mätaren och värdfönstret stängs, och värdfönstrets WM_DESTROY avslutar meddelandeloopen. */
static void exit_app(void)
{
    g_exiting = TRUE;
    if (g_hwnd) DestroyWindow(g_hwnd);
    if (g_host) DestroyWindow(g_host);
    else PostQuitMessage(0);
}

static void CALLBACK zorder_event(HWINEVENTHOOK hook, DWORD ev, HWND hwnd, LONG idObject, LONG idChild,
                                  DWORD thread, DWORD time)
{
    (void)hook; (void)ev; (void)hwnd; (void)idObject; (void)idChild; (void)thread; (void)time;
    raise_if_covered();
}

static void show_menu(void)
{
    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, g_tempStatus);
    if (!g_elevated && !protected_executable(g_exePath))
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"CPU temperature: install ResourceMonitor or run as administrator");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (autostart_enabled() ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_STRING | (g_hasPos ? 0 : MF_GRAYED), IDM_RESETPOS, L"Reset position");
    if (!g_elevated && pawnio_ready())
        AppendMenuW(m, MF_STRING, IDM_ELEVATE, L"Restart as administrator (CPU temperature)");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    RECT wr;
    GetWindowRect(g_hwnd, &wr);
    TPMPARAMS tp;
    tp.cbSize = sizeof tp;
    tp.rcExclude = wr;
    /* Menyn ägs av värdfönstret: ett barnfönster kan inte bli förgrundsfönster, och utan det stängs menyn inte
       när man klickar utanför. */
    HWND owner = g_host ? g_host : g_hwnd;
    SetForegroundWindow(owner);
    int cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN | TPM_VERTICAL,
                               pt.x, wr.top, owner, &tp);
    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyMenu(m);
    raise_if_covered();

    switch (cmd) {
    case IDM_AUTOSTART:
        if (!autostart_set(!autostart_enabled()))
            MessageBoxW(owner, L"Could not update autostart. Run ResourceMonitor as administrator to change an existing elevated task.",
                        APP_TITLE, MB_ICONWARNING | MB_OK);
        break;
    case IDM_RESETPOS:  reset_position(); place(); break;
    case IDM_ELEVATE:   PostMessageW(owner, WM_APP + 1, 0, 0); break;
    case IDM_EXIT:      exit_app(); break;
    default: break;
    }
}

/* Block som går att klicka på: CPU, GPU, RAM och nätverk (inte systemdisken) */
static int over_block(LPARAM lp)
{
    int x = (short)LOWORD(lp);
    for (int i = 0; i < NBLK; i++)
        if (i != 3 && x >= g_bx[i] - g_gap / 2 && x < g_bx[i] + g_bw[i] + g_gap / 2)
            return i;
    return -1;
}

static HANDLE g_mutex;
static BOOL   g_restartElevated;

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static int tick;

    /* TaskbarCreated hanteras av värdfönstret (hostproc), som tar emot det även när mätaren är ett barnfönster. */
    switch (msg) {
    case WM_TIMER:
        if (wp == TIMER_TICK) {
            BOOL fs = fullscreen_active();
            if (fs && !g_hidden) {
                ShowWindow(h, SW_HIDE);
                g_hidden = TRUE;
            } else if (!fs && g_hidden) {
                ShowWindow(h, SW_SHOWNOACTIVATE);
                g_hidden = FALSE;
            }
            if (!g_hidden) {
                if (++tick % 20 == 0)
                    g_light = read_light_theme();
                if (tick % 2 == 0)
                    render();
                place();
            }
        }
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_MOUSEMOVE: {
        int hov = over_block(lp);
        if (hov != g_hoverBlk) {
            g_hoverBlk = hov;
            render();
        }
        TRACKMOUSEEVENT tme = { sizeof tme, TME_LEAVE, h, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        if (g_hoverBlk >= 0) {
            g_hoverBlk = -1;
            render();
        }
        return 0;

    case WM_SETCURSOR: {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        if (over_block(MAKELPARAM(pt.x, pt.y)) >= 0) {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            return TRUE;
        }
        break;
    }

    case WM_LBUTTONDOWN: {
        POINT spt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        ClientToScreen(h, &spt);
        if (!DragDetect(h, spt)) {
            int blk = over_block(lp);
            if (blk >= 0)
                pop_toggle(blk == BLK_NET ? 3 : blk);
            return 0;
        }
        g_dragging = TRUE;
        ReleaseCapture();
        SendMessageW(h, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, 0);   /* returnerar när dragningen är klar */
        g_dragging = FALSE;
        save_position();
        place();
        return 0;
    }

    case WM_RBUTTONUP:
        show_menu();
        return 0;

#ifdef RM_TEST
    case WM_APP + 9:
        pop_toggle((int)wp);
        return 0;
#endif
    case WM_APP + 1:                    /* starta om som administratör */
        g_restartElevated = TRUE;
        exit_app();
        return 0;

    case WM_CLOSE:
        exit_app();
        return 0;

    case WM_ENDSESSION:                 /* utloggning/avstängning: processen avslutas utan WM_DESTROY */
        if (wp) net_etw_shutdown();
        return 0;

    case WM_DPICHANGED:
        g_dpi = HIWORD(wp);
        make_fonts();
        place();
        render();
        return 0;

    case WM_DPICHANGED_AFTERPARENT:     /* inbäddad: barnfönster får inte WM_DPICHANGED */
        g_dpi = GetDpiForWindow(h);
        if (!g_dpi) g_dpi = 96;
        make_fonts();
        place();
        render();
        return 0;

    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        g_layoutTaskbarH = -1;
        g_light = read_light_theme();
        place();
        render();
        return 0;

    case WM_DESTROY:
        /* Avslutar inte programmet: inbäddad förstörs mätaren också när Utforskaren startas om, och då
           återskapar värdfönstret den. Avslut sker via exit_app() och värdfönstrets WM_DESTROY. */
        KillTimer(h, TIMER_TICK);
        pop_close();
        if (g_hwnd == h) g_hwnd = NULL;
        if (!g_host) PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Skapar mätaren, bäddar in den i aktivitetsfältet om det går, och visar den. Används vid start och när
   Utforskaren har startats om. */
static BOOL create_bar(void)
{
    g_hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                             BAR_CLASS, APP_TITLE, WS_POPUP, 0, 0, 1, 1, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_hwnd)
        return FALSE;
    g_embedded = embed_in_taskbar(g_hwnd);
    g_dpi = GetDpiForWindow(g_hwnd);
    if (!g_dpi) g_dpi = 96;
    g_hidden = FALSE;
    g_hoverBlk = -1;
    make_fonts();
    place();
    render();
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    place();
    SetTimer(g_hwnd, TIMER_TICK, TICK_MS, NULL);
    return TRUE;
}

static void recreate_bar(void)
{
    if (g_exiting)
        return;
    if (g_hwnd && IsWindow(g_hwnd))
        DestroyWindow(g_hwnd);       /* WM_DESTROY nollställer g_hwnd */
    g_hwnd = NULL;
    diag("Återskapar mätaren (aktivitetsfältet har skapats på nytt)");
    create_bar();
}

/* Är den inbäddade mätaren borta, eller sitter den kvar i ett aktivitetsfält som inte längre finns? */
static BOOL bar_lost(void)
{
    if (!g_hwnd || !IsWindow(g_hwnd))
        return TRUE;
    if (!g_embedded)
        return FALSE;
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    return tb && GetAncestor(g_hwnd, GA_PARENT) != tb;
}

/* Osynligt fönster på toppnivå. Tar emot det som bara skickas till fönster på toppnivå (TaskbarCreated,
   WM_SETTINGCHANGE, WM_DISPLAYCHANGE, WM_ENDSESSION, WM_CLOSE från en ny version) och äger högerklicksmenyn. */
static LRESULT CALLBACK hostproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_msgTaskbarCreated && g_msgTaskbarCreated) {
        if (g_embedded || bar_lost())
            recreate_bar();
        else
            place();
        return 0;
    }

    switch (msg) {
    case WM_TIMER:
        if (wp == TIMER_WATCH && !g_exiting && FindWindowW(L"Shell_TrayWnd", NULL) && bar_lost())
            recreate_bar();
        return 0;

    case WM_APP + 1:                    /* starta om som administratör (från menyn) */
        g_restartElevated = TRUE;
        exit_app();
        return 0;

    case WM_CLOSE:                      /* en ny version tar över, eller installationsprogrammet (--quit) */
        exit_app();
        return 0;

    case WM_ENDSESSION:
        if (wp) net_etw_shutdown();
        return 0;

    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:              /* barnfönster får inte de här, så skicka vidare till den inbäddade mätaren */
        if (g_hwnd && g_embedded)
            SendMessageW(g_hwnd, msg, wp, lp);
        return 0;

    case WM_DESTROY:
        KillTimer(h, TIMER_WATCH);
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Stäng mätare som redan körs (även den gamla "Resursmätare") – den nya tar över. */
static void close_old_instances(void)
{
    static const WCHAR *classes[] = { L"ResourceMonitorWnd", L"ResursmatareWnd" };
    for (int round = 0; round < 30; round++) {
        BOOL any = FALSE;
        for (int i = 0; i < 2; i++) {
            HWND w = NULL;
            while ((w = FindWindowExW(NULL, w, classes[i], NULL)) != NULL) {
                PostMessageW(w, WM_CLOSE, 0, 0);
                any = TRUE;
            }
        }
        if (!any) {
            if (round > 0) diag("Tidigare mätare stängd");
            return;
        }
        Sleep(100);
    }
    diag("Kunde inte stänga en mätare som redan körs");
}

/* Autostart under det gamla namnet (Resursmatare) flyttas till ResourceMonitor */
static void migrate_old_autostart(void)
{
    HKEY key = NULL;
    BOOL oldRun = session_run_key(KEY_QUERY_VALUE | KEY_SET_VALUE, FALSE, &key) == ERROR_SUCCESS &&
        RegGetValueW(key, NULL, OLD_NAME, RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
    BOOL oldTask = g_elevated && SUCCEEDED(scheduler_task(TASK_QUERY_NAMED, OLD_NAME, NULL));
    if ((oldRun || oldTask) && autostart_set(TRUE)) {
        if (oldRun) RegDeleteValueW(key, OLD_NAME);
        if (oldTask) scheduler_task(TASK_REMOVE_NAMED, OLD_NAME, NULL);
        diag("Autostart flyttad från det gamla namnet");
    }
    if (key) RegCloseKey(key);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdLine, int show)
{
    (void)prev; (void)show;
    init_paths();
    g_elevated = is_elevated();
    BOOL askedForAdmin = cmdLine && wcsstr(cmdLine, ARG_ADMIN) != NULL;

    /* Har drivrutinen och modulen installerats men vi körs utan adminrättigheter:
       starta om som administratör (ett UAC-fönster) så att CPU-temperaturen kan läsas. */
    diag("Startar ResourceMonitor (admin=%d, %s)", g_elevated, askedForAdmin ? "startad som admin" : "vanlig start");

    /* Kommandon för installationsprogrammet */
    if (cmdLine && wcsstr(cmdLine, L"--quit")) {               /* stäng en mätare som körs */
        close_old_instances();
        return 0;
    }
    if (cmdLine && wcsstr(cmdLine, L"--autostart on")) {       /* installatören körs som admin */
        return autostart_set(TRUE) ? 0 : 1;
    }
    if (cmdLine && wcsstr(cmdLine, L"--autostart off"))
        return autostart_set(FALSE) ? 0 : 1;
    if (!g_elevated && !askedForAdmin && (!cmdLine || wcscmp(cmdLine, ARG_RUN_KEY)) && pawnio_ready()) {
        if (relaunch_elevated())
            return 0;
        diag("UAC nekades – kör vidare utan CPU-temperatur");
    }

    /* En mätare som redan körs (ny eller gammal version) stängs – den här tar över */
    close_old_instances();
    g_mutex = CreateMutexW(NULL, TRUE, L"Local\\ResourceMonitor_SingleInstance");
    if (g_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        DWORD w = WaitForSingleObject(g_mutex, 3000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            diag("En annan instans släpper inte – avslutar");
            return 0;
        }
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = BAR_CLASS;
    if (!RegisterClassExW(&wc))
        return 1;

    WNDCLASSEXW hc;
    ZeroMemory(&hc, sizeof hc);
    hc.cbSize = sizeof hc;
    hc.lpfnWndProc = hostproc;
    hc.hInstance = inst;
    hc.hIcon = wc.hIcon;
    hc.lpszClassName = HOST_CLASS;
    if (!RegisterClassExW(&hc))
        return 1;

    WNDCLASSEXW pc;
    ZeroMemory(&pc, sizeof pc);
    pc.cbSize = sizeof pc;
    pc.lpfnWndProc = pop_proc;
    pc.hInstance = inst;
    pc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    pc.lpszClassName = POP_CLASS;
    RegisterClassExW(&pc);

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    /* Låt Utforskaren (vanlig behörighet) skicka TaskbarCreated till oss även när vi är administratör */
    ChangeWindowMessageFilter(g_msgTaskbarCreated, MSGFLT_ADD);
    ChangeWindowMessageFilter(WM_CLOSE, MSGFLT_ADD);   /* så att en ny version kan ta över även utan adminrättigheter */

    /* Värdfönstret visas aldrig. Det är inget meddelandefönster (HWND_MESSAGE), eftersom sådana inte får TaskbarCreated. */
    g_host = CreateWindowExW(WS_EX_TOOLWINDOW, HOST_CLASS, APP_TITLE, WS_POPUP, 0, 0, 0, 0, NULL, NULL, inst, NULL);

    g_light = read_light_theme();
    load_position();
    load_embedded_font(IDR_FONT_MEDIUM);
    load_embedded_font(IDR_FONT_SEMIBOLD);
    load_embedded_font(IDR_FONT_BOLD);
    if (!create_bar())
        return 1;
    if (g_host)
        SetTimer(g_host, TIMER_WATCH, WATCH_MS, NULL);

    HANDLE t1 = CreateThread(NULL, 0, sampler_thread, NULL, 0, NULL);
    HANDLE t2 = CreateThread(NULL, 0, temp_thread, NULL, 0, NULL);
    InitializeCriticalSection(&g_detLock);
    InitializeCriticalSection(&g_etwLock);
    if (g_elevated) net_etw_stop_leftover();
    g_detEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE t3 = g_detEvent ? CreateThread(NULL, 0, detail_thread, NULL, 0, NULL) : NULL;
    if (t1) CloseHandle(t1);
    if (t2) CloseHandle(t2);
    if (t3) CloseHandle(t3);

#ifdef RM_TEST
    { WCHAR e[8]; if (GetEnvironmentVariableW(L"RM_POP", e, 8)) PostMessageW(g_hwnd, WM_APP + 9, (WPARAM)_wtoi(e), 0); }
#endif
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, zorder_event, 0, 0, WINEVENT_OUTOFCONTEXT);
    SetWinEventHook(EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER, NULL, zorder_event, 0, 0, WINEVENT_OUTOFCONTEXT);
    SetWinEventHook(EVENT_SYSTEM_MENUPOPUPEND, EVENT_SYSTEM_MENUPOPUPEND, NULL, zorder_event, 0, 0, WINEVENT_OUTOFCONTEXT);

    /* Autostartstatus (läses efter att mätaren syns).
       Har autostart redan valts utan adminrättigheter och vi nu är admin: flytta den till Schemaläggaren. */
    g_taskExists = SUCCEEDED(scheduler_task(TASK_QUERY_NAMED, TASK_NAME, NULL));
    if (g_elevated && ((!g_taskExists && run_starts_this_copy()) || (g_taskExists && !protected_executable(g_exePath) &&
                        scheduler_task(TASK_MATCH_EXEC, TASK_NAME, NULL) == S_OK)))
        autostart_set(TRUE);
    migrate_old_autostart();

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    net_etw_shutdown();                 /* ETW-sessioner lever kvar efter processen om de inte stoppas */
    free_buffers();
    if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); g_mutex = NULL; }
    if (g_restartElevated)
        relaunch_elevated();
    ExitProcess(0);
    return 0;
}
