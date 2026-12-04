/* Exercise the same Win32 layout and detail-window code as the meter, on a private desktop. */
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
    puts("PASS: layout invalidation, asynchronous detail view, repaint snapshot and collector wakeup");
    return 0;
}
