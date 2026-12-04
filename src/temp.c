#include "rm.h"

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
BOOL pawnio_ready(void)
{
    WCHAR mod[MAX_PATH];
    const WCHAR *module = temperature_module(temperature_cpu());
    if (!module) return FALSE;
    module_path(mod, module);
    return pawnio_installed() && file_exists(mod);
}

/* Kort status för högerklicksmenyn */
WCHAR g_tempStatus[96] = L"CPU temperature: starting\u2026";
static void set_temp_status(const WCHAR *s) { lstrcpynW(g_tempStatus, s, 96); }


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

DWORD WINAPI temp_thread(LPVOID unused)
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
