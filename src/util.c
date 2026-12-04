#include "util.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static long rounded_tenths(LONG value)
{
    return (long)(((LONGLONG)value + 5) / 10);
}

double core_load_percent(LONGLONG idle, LONGLONG kernel, LONGLONG user)
{
    double total = (double)kernel + (double)user;
    if (total <= 0) return 0;
    double load = 100.0 * (total - (double)idle) / total;
    return load < 0 ? 0 : load > 100 ? 100 : load;
}

BOOL net_norm_addr(const BYTE *src, BOOL v6, BYTE *out, BYTE *outV6)
{
    static const BYTE mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    ZeroMemory(out, 16);
    if (v6 && memcmp(src, mapped, 12) == 0) { src += 12; v6 = FALSE; }
    if (v6) {
        static const BYTE loop6[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
        static const BYTE zero6[16];
        if (memcmp(src, loop6, 16) == 0 || memcmp(src, zero6, 16) == 0) return FALSE;
        memcpy(out, src, 16);
    } else {
        if (src[0] == 127 || (src[0] | src[1] | src[2] | src[3]) == 0) return FALSE;   /* loopback, 0.0.0.0 */
        memcpy(out, src, 4);
    }
    *outV6 = (BYTE)v6;
    return TRUE;
}

BOOL xml_escape(const WCHAR *in, WCHAR *out, size_t cap)
{
    size_t n = 0;
    if (!cap) return FALSE;
    for (; *in; in++) {
        const WCHAR *entity = *in == L'&' ? L"&amp;" : *in == L'<' ? L"&lt;" :
                              *in == L'>' ? L"&gt;" : NULL;
        size_t count = entity ? wcslen(entity) : 1;
        if (count >= cap - n) { out[0] = 0; return FALSE; }
        if (entity) wmemcpy(out + n, entity, count);
        else out[n] = *in;
        n += count;
    }
    out[n] = 0;
    return TRUE;
}

double log_bar(double mbit, double linkMbit)
{
    if (mbit <= 0) return 0;
    if (linkMbit < 10) linkMbit = 10;
    double p = 100.0 * log10(1.0 + mbit) / log10(1.0 + linkMbit);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}

void fmt_int(WCHAR *b, int cap, LONG v)
{
    if (cap <= 0) return;
    if (v == NOVAL) lstrcpynW(b, L"–", cap);
    else _snwprintf(b, cap, L"%ld", rounded_tenths(v));
    b[cap - 1] = 0;
}

void fmt_temp(WCHAR *b, int cap, LONG v)
{
    if (cap <= 0) return;
    if (v == NOVAL) lstrcpynW(b, L"–°", cap);
    else _snwprintf(b, cap, L"%ld°", rounded_tenths(v));
    b[cap - 1] = 0;
}

void fmt_dec(WCHAR *b, int cap, LONG v)
{
    if (cap <= 0) return;
    if (v == NOVAL) lstrcpynW(b, L"–", cap);
    else if (v > -10000 && v < 10000) {
        long magnitude = labs(v);
        _snwprintf(b, cap, L"%ls%ld.%ld", v < 0 ? L"-" : L"", magnitude / 10, magnitude % 10);
    } else _snwprintf(b, cap, L"%ld", rounded_tenths(v));
    b[cap - 1] = 0;
}

void fmt_gb(WCHAR *b, int cap, double gb)
{
    if (cap <= 0) return;
    if (gb < 0) lstrcpynW(b, L"–", cap);
    else if (gb < 1.0) _snwprintf(b, cap, L"%d MB", (int)(gb * 1024.0 + 0.5));
    else if (gb < 100.0) _snwprintf(b, cap, L"%.1f GB", gb);
    else _snwprintf(b, cap, L"%.0f GB", gb);
    b[cap - 1] = 0;
}

void fmt_mbit(WCHAR *b, int cap, double v)
{
    if (cap <= 0) return;
    if (v >= 0.0005 && v < 0.05) lstrcpynW(b, L"<0.1", cap);       /* Keep a little traffic visually distinct from no traffic. */
    else _snwprintf(b, cap, v < 99.95 ? L"%.1f" : L"%.0f", v < 0 ? 0.0 : v);
    b[cap - 1] = 0;
}
