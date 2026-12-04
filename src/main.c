/*
 * ResourceMonitor displays CPU, GPU, temperature, RAM and network readings in the taskbar.
 *
 * The application uses C and Win32 with only Windows system DLLs required.
 *   CPU load: PDH Processor Information / % Processor Utility, as in Task Manager.
 *   Per-core load: NtQuerySystemInformation(SystemProcessorPerformanceInformation).
 *   RAM: GlobalMemoryStatusEx.
 *   GPU load and temperature: NVML on NVIDIA. Windows GPU Engine counters supply fallback load.
 *   Network: GetIfEntry2 for the adapter with the default Internet route.
 *   Addresses: Microsoft-Windows-Kernel-Network ETW events while the network panel is open
 *              (requires administrator privileges).
 *   CPU temperature: PawnIO with IntelMSR or AMDFamily17 while elevated, or LibreHardwareMonitor
 *                    through WMI when available.
 *
 * Background threads collect readings. The UI displays completed samples without waiting
 * for drivers, WMI or the network. Click CPU for individual cores, GPU or RAM for details
 * and top applications, or Network for the busiest addresses. Drag to move the meter or
 * right-click to open the menu.
 */
#include "rm.h"
/* ------------------------------------------------------------------------- */
/* Paths and administrator privileges */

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


/* Diagnostic log (diagnos.txt) next to the executable. Define RM_DIAG to enable it in troubleshooting
   builds. */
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

/* Raise the meter when the taskbar covers it after a click, a menu closes or the foreground window
   changes. Waiting for the next timer tick causes a brief flicker. */
static void raise_if_covered(void)
{
    static ULONGLONG windowStart;
    static int raises;
    if (!g_hwnd || g_hidden || g_dragging || !(g_embedded ? sibling_above_us() : taskbar_above_us()))
        return;
    /* Avoid repeatedly fighting another window for the topmost position. */
    ULONGLONG now = GetTickCount64();
    if (now - windowStart > 1000) { windowStart = now; raises = 0; }
    if (++raises > 8)
        return;
    if (g_embedded)                  /* Keep the embedded meter above its taskbar siblings. */
        SetWindowPos(g_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    else
        SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

/* Close the meter and host to exit. WM_DESTROY on the host ends the message loop. */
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
    /* The host owns the menu. A child cannot become the foreground window, which the menu needs to
       dismiss itself on an outside click. */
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

/* CPU, GPU, RAM and network blocks accept clicks. The system drive does not. */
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

    /* The host receives TaskbarCreated even when the meter is a child. See hostproc. */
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
        SendMessageW(h, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, 0);   /* Returns when dragging ends. */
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
    case WM_APP + 1:                    /* Restart as administrator. */
        g_restartElevated = TRUE;
        exit_app();
        return 0;

    case WM_CLOSE:
        exit_app();
        return 0;

    case WM_ENDSESSION:                 /* On sign-out or shutdown the process exits without receiving WM_DESTROY. */
        if (wp) net_etw_shutdown();
        return 0;

    case WM_DPICHANGED:
        g_dpi = HIWORD(wp);
        make_fonts();
        place();
        render();
        return 0;

    case WM_DPICHANGED_AFTERPARENT:     /* Child windows do not receive WM_DPICHANGED when embedded. */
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
        /* Explorer also destroys embedded meters on restart. The host recreates the meter in that
           case. Application shutdown goes through exit_app() and the host's WM_DESTROY. */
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

/* Create the meter, embed it in the taskbar if possible, and show it. Used at startup and after
   Explorer restarts. */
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
        DestroyWindow(g_hwnd);       /* WM_DESTROY clears g_hwnd. */
    g_hwnd = NULL;
    diag("Återskapar mätaren (aktivitetsfältet har skapats på nytt)");
    create_bar();
}

/* Is the meter missing or attached to a taskbar that no longer exists? */
static BOOL bar_lost(void)
{
    if (!g_hwnd || !IsWindow(g_hwnd))
        return TRUE;
    if (!g_embedded)
        return FALSE;
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    return tb && GetAncestor(g_hwnd, GA_PARENT) != tb;
}

/* Invisible top-level window. It owns the context menu and receives top-level broadcasts
   (TaskbarCreated, WM_SETTINGCHANGE, WM_DISPLAYCHANGE and WM_ENDSESSION) and WM_CLOSE from a newer
   instance. */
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

    case WM_APP + 1:                    /* Restart as administrator from the menu. */
        g_restartElevated = TRUE;
        exit_app();
        return 0;

    case WM_CLOSE:                      /* A newer version takes over, or the installer requested --quit. */
        exit_app();
        return 0;

    case WM_ENDSESSION:
        if (wp) net_etw_shutdown();
        return 0;

    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:              /* Forward these messages to the embedded meter because child windows do not receive them. */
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

/* Close any running meters, including the legacy Resursmätare, before taking over. */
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

    /* When the driver and module are present, request elevation to read the CPU temperature. */
    diag("Startar ResourceMonitor (admin=%d, %s)", g_elevated, askedForAdmin ? "startad som admin" : "vanlig start");

    /* Installer commands */
    if (cmdLine && wcsstr(cmdLine, L"--quit")) {               /* Close the running meter. */
        close_old_instances();
        return 0;
    }
    if (cmdLine && wcsstr(cmdLine, L"--autostart on")) {       /* The installer runs as administrator. */
        return autostart_set(TRUE) ? 0 : 1;
    }
    if (cmdLine && wcsstr(cmdLine, L"--autostart off"))
        return autostart_set(FALSE) ? 0 : 1;
    if (!g_elevated && !askedForAdmin && (!cmdLine || wcscmp(cmdLine, ARG_RUN_KEY)) && pawnio_ready()) {
        if (relaunch_elevated())
            return 0;
        diag("UAC nekades – kör vidare utan CPU-temperatur");
    }

    /* Close the previous instance so this one can take over, including upgrades from older versions. */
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
    /* Allow Explorer at normal integrity to send TaskbarCreated even when the meter is elevated. */
    ChangeWindowMessageFilter(g_msgTaskbarCreated, MSGFLT_ADD);
    ChangeWindowMessageFilter(WM_CLOSE, MSGFLT_ADD);   /* Allow a newer version to take over without administrator privileges. */

    /* The host stays hidden. It must be a top-level window because message-only windows do not receive
       TaskbarCreated. */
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

    autostart_init();

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    net_etw_shutdown();                 /* ETW sessions can outlive their process unless explicitly stopped. */
    free_buffers();
    if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); g_mutex = NULL; }
    if (g_restartElevated)
        relaunch_elevated();
    ExitProcess(0);
    return 0;
}
