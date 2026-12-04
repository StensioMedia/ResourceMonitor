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
#include "rm.h"
/* ------------------------------------------------------------------------- */
/* Sökvägar och administratörsrättigheter */

WCHAR g_exePath[MAX_PATH];
static WCHAR g_exeDir[MAX_PATH];
BOOL  g_elevated;

static void init_paths(void)
{
    DWORD n = GetModuleFileNameW(NULL, g_exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) g_exePath[0] = 0;
    lstrcpynW(g_exeDir, g_exePath, MAX_PATH);
    WCHAR *slash = wcsrchr(g_exeDir, L'\\');
    if (slash) slash[1] = 0;
}

BOOL file_exists(const WCHAR *p)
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

void module_path(WCHAR *out, const WCHAR *name)
{
    _snwprintf(out, MAX_PATH, L"%ls%ls", g_exeDir, name);
    out[MAX_PATH - 1] = 0;
}


enum TemperatureCpu temperature_cpu(void)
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

const WCHAR *temperature_module(enum TemperatureCpu cpu)
{
    if (cpu == CPU_INTEL) return L"IntelMSR.bin";
    if (cpu == CPU_AMD_ZEN) return L"AMDFamily17.bin";
    return NULL;
}

/* Diagnoslogg bredvid exe-filen (diagnos.txt). Avstängd i vanliga byggen – bygg med -DRM_DIAG
   för att få loggen vid felsökning. */
void diag(const char *fmt, ...)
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
BOOL pawnio_installed(void)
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
static WCHAR g_tempStatus[96] = L"CPU temperature: starting\u2026";
void set_temp_status(const WCHAR *s) { lstrcpynW(g_tempStatus, s, 96); }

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
