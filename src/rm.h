#ifndef RESOURCE_MONITOR_H
#define RESOURCE_MONITOR_H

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

/* Shared types and constants */
enum TemperatureCpu { CPU_OTHER, CPU_INTEL, CPU_AMD_ZEN, CPU_AMD_UNSUPPORTED };
#define LOADFN(mod, type, name) ((type)(void (*)(void))GetProcAddress(mod, name))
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
typedef struct {
    PDH_HQUERY query;
    PDH_HCOUNTER counter;
    int samples;
    BYTE *buffer;
    DWORD capacity;
} GpuEngineQuery;
#define NET_TOP 8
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
enum TaskOperation { TASK_QUERY_NAMED, TASK_MATCH_EXEC, TASK_REMOVE_NAMED, TASK_REGISTER_NAMED };
#define FONT_CAP L"RM Broadcast SemiBold"
#define FONT_SUB L"RM Broadcast Medium"
#define FONT_SANS FONT_CAP
#define FONT_MONO FONT_SUB
#define IDR_FONT_MEDIUM   201
#define IDR_FONT_SEMIBOLD 202
#define IDR_FONT_BOLD     203
#define NBLK 5
#define BLK_NET 4
#define POP_CLASS  L"ResourceMonitorCores"

/* Shared state */
extern volatile LONG g_cpuLoad;
extern volatile LONG g_cpuTemp;
extern volatile LONG g_gpuLoad;
extern volatile LONG g_gpuTemp;
extern volatile LONG g_ramFree;
extern volatile LONG g_ramUsedPct;
extern volatile LONG g_diskFree;
extern volatile LONG g_diskUsedPct;
extern volatile LONG g_netDown;
extern volatile LONG g_netUp;
extern volatile LONG g_netDownPct;
extern volatile LONG g_netUpPct;
extern volatile LONG g_coreCount;
extern volatile LONG g_coreLoad[MAX_CORES];
extern volatile LONG g_coreTemp[MAX_CORES];
extern volatile LONG g_tempSource;
extern WCHAR g_exePath[MAX_PATH];
extern BOOL  g_elevated;
extern CRITICAL_SECTION g_detLock;
extern GpuDetail        g_gpuDet;
extern RamDetail        g_ramDet;
extern volatile LONG    g_detWant;
extern volatile LONG    g_detSeq;
extern HANDLE           g_detEvent;
extern GpuEngineQuery g_detailEngines;
extern NetDetail g_netDet;
extern CRITICAL_SECTION g_etwLock;
extern BOOL g_taskExists;
extern HWND   g_hwnd;
extern HWND   g_host;
extern BOOL   g_embedded;
extern BOOL   g_exiting;
extern UINT   g_dpi;
extern BOOL   g_light;
extern BOOL   g_hidden;
extern BOOL   g_dragging;
extern BOOL   g_hasPos;
extern int    g_hoverBlk;
extern UINT   g_msgTaskbarCreated;
extern int g_bx[NBLK], g_bw[NBLK];
extern int g_capBase, g_valBase, g_barY, g_barH, g_padX, g_gap;
extern int g_layoutTaskbarH;

/* Module entry points */
int max2(int a, int b);
int min2(int a, int b);
void put(volatile LONG *dst, double v);
LONG get(volatile LONG *src);
BOOL file_exists(const WCHAR *p);
void module_path(WCHAR *out, const WCHAR *name);
enum TemperatureCpu temperature_cpu(void);
const WCHAR *temperature_module(enum TemperatureCpu cpu);
void diag(const char *fmt, ...);
BOOL pawnio_installed(void);
BOOL pawnio_ready(void);
void set_temp_status(const WCHAR *s);
void cpu_init(void);
double cpu_sample(void);
void ram_sample(void);
void disk_sample(void);
void cores_sample(void);
void net_sample(void);
DWORD WINAPI sampler_thread(LPVOID unused);
const SysProc *proc_snapshot(void);
const SysProc *proc_next(const SysProc *p);
void proc_name(const SysProc *p, WCHAR *out, int cap);
int group_add(int n, const WCHAR *name, double v);
int group_top(int n, TopItem *out, int max, double minValue);
void gpu_eng_close(GpuEngineQuery *q);
void gpu_detail_sample(GpuDetail *d);
void net_etw_stop(void);
void net_etw_stop_leftover(void);
void net_etw_shutdown(void);
void net_detail_reset(void);
void net_detail_sample(NetDetail *d);
DWORD WINAPI detail_thread(LPVOID unused);
DWORD WINAPI temp_thread(LPVOID unused);
BOOL protected_executable(const WCHAR *path);
HRESULT scheduler_task(enum TaskOperation op, const WCHAR *name, const WCHAR *xml);
BOOL run_starts_this_copy(void);
BOOL autostart_enabled(void);
BOOL autostart_set(BOOL on);
BOOL read_light_theme(void);
void load_position(void);
void save_position(void);
void reset_position(void);
void free_buffers(void);
void load_embedded_font(int id);
HFONT create_font(const WCHAR *face, int tenthsPt, BYTE quality);
void make_fonts(void);
int text_w(HDC dc, HFONT f, const WCHAR *s);
void render(void);
BOOL taskbar_above_us(void);
BOOL embed_in_taskbar(HWND w);
BOOL sibling_above_us(void);
void place(void);
BOOL fullscreen_active(void);
void pop_close(void);
LRESULT CALLBACK pop_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
void pop_toggle(int kind);
void migrate_old_autostart(void);

#endif
