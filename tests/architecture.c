/* Exercise the same Win32 layout and detail-window code as the meter, on a private desktop. */
/* Keep private layout and sampling helpers available to this white-box test. */
#include "../src/sample.c"
#include "../src/net.c"
#include "../src/gpu.c"
#include "../src/temp.c"
#include "../src/autostart.c"
#include "../src/draw.c"
#include "../src/detail.c"
#include "../src/main.c"
#include <assert.h>

static double layout_time(BOOL invalidate)
{
    LARGE_INTEGER start, end, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (int i = 0; i < 2000; i++) {
        if (invalidate) g_layoutTaskbarH = -1;
        layout(48);
    }
    QueryPerformanceCounter(&end);
    return 1000.0 * (end.QuadPart - start.QuadPart) / frequency.QuadPart;
}

int wmain(void)
{
    assert(amd_temperature(400u << 21, 0) == 50);
    assert(amd_temperature((800u << 21) | (1u << 19), 0) == 51);
    assert(amd_temperature((800u << 21) | 0x30000u, 10) == 41);
    assert(amd_die_offset("AMD Ryzen 7 2700X Eight-Core Processor") == 10);
    PDH_FMT_COUNTERVALUE_ITEM_W counters[] = {
        {L"pid_1_luid_0x0_0x1_phys_0_eng_0_engtype_3D", {0}},
        {L"pid_2_luid_0x0_0x1_phys_0_eng_0_engtype_3D", {0}},
        {L"pid_2_luid_0x0_0x1_phys_0_eng_1_engtype_3D", {0}},
        {L"pid_2_luid_0x0_0x2_phys_0_eng_0_engtype_3D", {0}},
    };
    counters[0].FmtValue.doubleValue = 15;
    counters[1].FmtValue.doubleValue = 25;
    counters[2].FmtValue.doubleValue = 16;
    counters[3].FmtValue.doubleValue = 20;
    assert(busiest_gpu_engine(counters, 4) == 40);
    counters[0].FmtValue.CStatus = PDH_CSTATUS_INVALID_DATA;
    assert(busiest_gpu_engine(counters, 4) == 25);
    assert(isnan(busiest_gpu_engine(NULL, 0)));
    WCHAR name[64];
    swprintf(name, 64, L"ResourceMonitorTest-%lu", GetCurrentProcessId());
    HDESK desktop = CreateDesktopW(name, NULL, NULL, 0, GENERIC_ALL, NULL);
    assert(desktop && SetThreadDesktop(desktop));
    load_embedded_font(IDR_FONT_MEDIUM);
    load_embedded_font(IDR_FONT_SEMIBOLD);
    load_embedded_font(IDR_FONT_BOLD);
    make_fonts();
    layout(48);
    int width = g_w;
    double measured = layout_time(TRUE), cached = layout_time(FALSE);
    assert(g_w == width);
    layout(96);
    assert(g_h == 96);
    g_dpi = 144;
    make_fonts();
    layout(96);
    assert(g_w > width);
    printf("2000 layout calls: forced measurement %.3f ms, cached %.3f ms\n", measured, cached);

    InitializeCriticalSection(&g_detLock);
    g_detEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    assert(g_detEvent);
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = pop_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = POP_CLASS;
    assert(RegisterClassW(&wc));
    g_hwnd = CreateWindowW(L"STATIC", L"", WS_POPUP, 10, 10, 200, 48, NULL, NULL, wc.hInstance, NULL);
    assert(g_hwnd);
    /* No collector is running. The view must appear and paint a pending sample. */
    pop_toggle(2);
    assert(g_pop && g_popLines == 1 && g_lines[0].type == LN_NOTE);
    assert(get(&g_detWant) == 2 && WaitForSingleObject(g_detEvent, 0) == WAIT_OBJECT_0);
    const int pendingH = g_popH;
    g_ramDet.sampled = TRUE;
    g_ramDet.valid = TRUE;
    g_ramDet.total = 8.0;
    g_ramDet.used = 4.0;
    InterlockedIncrement(&g_detSeq);
    SendMessageW(g_pop, WM_TIMER, TIMER_POP, 0);
    assert(g_popH > pendingH && g_popLines > 1);
    /* Repainting must use the last published rows, even if the worker has new data. */
    g_ramDet.sampled = FALSE;
    RedrawWindow(g_pop, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW);
    assert(g_lines[0].type == LN_BAR);
    pop_close();
    assert(!g_pop && get(&g_detWant) == 0 && WaitForSingleObject(g_detEvent, 0) == WAIT_OBJECT_0);
    /* With no simulated collector, only the first non-CPU panel needs a worker. */
    CloseHandle(g_detEvent);
    g_detEvent = NULL;
    g_popClosedAt = 0;
    pop_toggle(0);
    assert(g_pop && !g_detEvent);
    pop_close();
    g_popClosedAt = 0;
    LONG before = get(&g_detSeq);
    pop_toggle(2);
    assert(g_pop && g_detEvent);
    HANDLE event = g_detEvent;
    for (int i = 0; i < 100 && get(&g_detSeq) == before; ++i) Sleep(50);
    assert(get(&g_detSeq) != before);
    pop_close();
    g_popClosedAt = 0;
    pop_toggle(2);
    assert(g_pop && g_detEvent == event);
    pop_close();
    puts("PASS: lazy detail worker startup and reuse");
    puts("PASS: layout invalidation, asynchronous detail view, repaint snapshot and collector wakeup");
    return 0;
}
