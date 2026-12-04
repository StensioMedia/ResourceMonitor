#include "rm.h"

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

DWORD WINAPI sampler_thread(LPVOID unused)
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

/* GPU-last per process: samma PDH-räknare som Aktivitetshanteraren ("GPU Engine"). Instanserna
   heter "pid_1234_luid_..._eng_0_engtype_3D"; en process last = dess mest belastade motor. */

GpuEngineQuery g_detailEngines;  /* owned by detail_thread */

void gpu_eng_close(GpuEngineQuery *q)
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

void gpu_detail_sample(GpuDetail *d)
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
