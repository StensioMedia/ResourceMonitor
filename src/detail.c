#include "rm.h"

/* ------------------------------------------------------------------------- */
/* Click CPU to show load and temperature per logical processor. */

#define TIMER_POP  2

static HWND      g_pop;
static int       g_popKind;          /* 0 = CPU cores, 1 = GPU, 2 = RAM, 3 = network. */
static LONG      g_popSeq;
static ULONGLONG g_popClosedAt;
static HFONT     g_popTitle, g_popMono, g_popBody;
static int       g_popTitleAsc, g_popBodyH, g_popHeadH, g_popW, g_popH, g_popLines;
static int       g_popCols, g_popRows, g_popCellW, g_popRowH, g_popPad, g_popTitleH, g_popBarW;
static int       g_popLabelW, g_popValW, g_popTempW, g_popColGap, g_popMonoH, g_popTick, g_popNetRowH;
static BOOL      g_popTemps;

/* RelayBroadcast colors. */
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
    g_popBody = create_font(FONT_MONO, 95, CLEARTYPE_QUALITY);   /* Application name. */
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

/* GPU, RAM and network panels each display a list of rows. */

enum { LN_BAR, LN_KV, LN_HEAD, LN_ITEM, LN_NOTE, LN_NETHEAD, LN_NET };
typedef struct {
    int   type;
    WCHAR label[64];       /* LN_NET: host name or IP address. */
    WCHAR value[32];       /* LN_NET: download. */
    WCHAR right[16];       /* LN_HEAD: right-hand text. LN_ITEM: process count. LN_NET: upload. */
    WCHAR sub[40];         /* LN_NET: application name. */
    LONG  pct;             /* LN_BAR: percent in tenths. A negative value means unavailable. */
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

/* Build rows from the latest sample and return the count. */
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
    g_popNetRowH = g_popBodyH + g_popMonoH + MulDiv(8, u, 96);   /* Address with the application underneath. */
    g_popW = MulDiv(g_popKind == 3 ? 400 : 320, u, 96);          /* Leave room for long host names. */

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

    /* Heading: name on the left, shortened with an ellipsis if needed, and summary on the right. */
    int subW = g_lnSub[0] ? text_w(dc, g_popMono, g_lnSub) : 0;
    int base = g_popPad + g_popTitleH - MulDiv(12, u, 96);
    text_clip(dc, g_popTitle, g_lnTitle, g_popPad, base - g_popTitleAsc,
              right - g_popPad - subW - (subW ? MulDiv(12, u, 96) : 0), g_popTitleH, pop_col(2));
    if (subW)
        text_at(dc, g_popMono, g_lnSub, right, base, TA_BASELINE | TA_RIGHT, pop_col(3));
    hline(dc, g_popPad, right, g_popPad + g_popTitleH - MulDiv(4, u, 96), pop_col(1));

    /* Derive column widths from their contents. */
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
    int netDownR = right - netColW - MulDiv(14, u, 96);           /* Right edge of the download column. Upload is at the far right. */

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
            int hy = rowTop + MulDiv(3, u, 96);                    /* Host name on top, application underneath. */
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

void pop_close(void)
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

LRESULT CALLBACK pop_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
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
                if (g_hwnd) GetWindowRect(g_hwnd, &mr);   /* The meter may briefly disappear when Explorer restarts. */
                if (!PtInRect(&pr, pt) && !PtInRect(&mr, pt)) {
                    pop_close();
                    return 0;
                }
            }
            if (g_popKind) {
                LONG seq = get(&g_detSeq);
                if (seq != g_popSeq) {                 /* New sample from the detail thread. */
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
        if (g_popKind == 3) {                  /* Start over next time so the old list is not displayed. */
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

/* Only the UI thread requests panels. The worker reads g_detWant before its first wait,
   so publish the initial request before starting it and signal only on subsequent requests. */
static BOOL request_detail(int kind)
{
    if (g_detEvent) {
        InterlockedExchange(&g_detWant, kind);
        SetEvent(g_detEvent);
        return TRUE;
    }
    g_detEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_detEvent) return FALSE;
    InterlockedExchange(&g_detWant, kind);
    HANDLE worker = CreateThread(NULL, 0, detail_thread, NULL, 0, NULL);
    if (!worker) {
        InterlockedExchange(&g_detWant, 0);
        CloseHandle(g_detEvent);
        g_detEvent = NULL;
        return FALSE;
    }
    CloseHandle(worker);
    return TRUE;
}

/* Kinds: 0 = CPU cores, 1 = GPU, 2 = RAM, 3 = network. Clicking the same block closes its panel.
   Clicking another block switches panels. */
void pop_toggle(int kind)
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
        if (!request_detail(kind)) return;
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
        if (kind) SetEvent(g_detEvent);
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
