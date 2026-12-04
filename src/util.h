#ifndef RM_UTIL_H
#define RM_UTIL_H

#include <windows.h>
#include <limits.h>
#include <stddef.h>

#define NOVAL LONG_MIN

BOOL net_norm_addr(const BYTE *src, BOOL v6, BYTE *out, BYTE *outV6);
BOOL xml_escape(const WCHAR *in, WCHAR *out, size_t cap);
double log_bar(double mbit, double linkMbit);
void fmt_int(WCHAR *b, int cap, LONG v);
void fmt_temp(WCHAR *b, int cap, LONG v);
void fmt_dec(WCHAR *b, int cap, LONG v);
void fmt_gb(WCHAR *b, int cap, double gb);
void fmt_mbit(WCHAR *b, int cap, double v);
double core_load_percent(LONGLONG idle, LONGLONG kernel, LONGLONG user);

#endif
