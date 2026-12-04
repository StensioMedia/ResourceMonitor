#include "rm.h"

/* ------------------------------------------------------------------------- */
/* Fönster, typsnitt och ritning */

HWND   g_hwnd;                /* mätaren; barnfönster i aktivitetsfältet när g_embedded */
HWND   g_host;                /* osynligt fönster på toppnivå: tar emot TaskbarCreated m.m. och äger menyn */
BOOL   g_embedded;            /* mätaren ligger inbäddad i Shell_TrayWnd och följer med fältet in i band 6 */
BOOL   g_exiting;             /* vi avslutar själva – annars betyder WM_DESTROY att Utforskaren försvann */
UINT   g_dpi = 96;
static int    g_w = 1, g_h = 1;
BOOL   g_light;
BOOL   g_hidden;
BOOL   g_dragging;
BOOL   g_hasPos;
int    g_hoverBlk = -1;       /* block under musen som går att klicka på (CPU, GPU, RAM) */
static int    g_offRight, g_offBottom;
UINT   g_msgTaskbarCreated;

static HDC     g_outDC, g_maskDC;
static HBITMAP g_outBmp, g_maskBmp;
static HGDIOBJ g_outOld, g_maskOld;
static DWORD  *g_outBits, *g_maskBits;
static int     g_bufW, g_bufH;

/* Typsnitt: Barlow Condensed (SIL OFL) med tabellsiffror infrusna, omdöpt till "RM Broadcast …".
 * Inbakat i exe-filen och laddat bara för den här processen – inget installeras i Windows. */
#define FONT_VAL L"RM Broadcast Bold"

static HFONT g_fCap, g_fVal, g_fSub;   /* rubrik (CPU), värde (30), detalj (48°, %, GB) */
static int   g_capAsc, g_capH, g_valAsc, g_track;

/* Fem block: CPU, GPU, RAM, C:, NÄTVERK (ned + upp) */
int g_bx[NBLK], g_bw[NBLK];
static int g_arrW, g_arrH, g_arrGap, g_netGap, g_netValW;
int g_capBase, g_valBase, g_barY, g_barH, g_padX, g_gap;

BOOL read_light_theme(void)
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

void load_position(void)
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

void save_position(void)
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

void reset_position(void)
{
    g_hasPos = FALSE;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        DWORD zero = 0;
        RegSetValueExW(k, L"HasPos", 0, REG_DWORD, (const BYTE *)&zero, sizeof zero);
        RegCloseKey(k);
    }
}

void free_buffers(void)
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

void load_embedded_font(int id)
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

HFONT create_font(const WCHAR *face, int tenthsPt, BYTE quality)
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

int g_layoutTaskbarH = -1;

void make_fonts(void)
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

int text_w(HDC dc, HFONT f, const WCHAR *s) { return text_w_ex(dc, f, 0, s); }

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

void render(void)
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
BOOL taskbar_above_us(void)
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
BOOL embed_in_taskbar(HWND w)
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
BOOL sibling_above_us(void)
{
    return GetWindow(g_hwnd, GW_HWNDPREV) != NULL;
}

void place(void)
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

BOOL fullscreen_active(void)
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
