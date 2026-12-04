#include "../src/util.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static void address_tests(void)
{
    BYTE result[16], v6 = 1;
    const BYTE mapped[16] = {0,0,0,0,0,0,0,0,0,0,255,255,192,0,2,1};
    const BYTE addr[16] = {192,0,2,1};
    const BYTE loop4[4] = {127,0,0,1};
    const BYTE zero[16] = {0};
    const BYTE addr6[16] = {0x20,1,0x0d,0xb8,0,0,0,0,0,0,0,0,0,0,0,1};
    assert(net_norm_addr(mapped, TRUE, result, &v6) && !v6 && !memcmp(addr, result, 16));
    assert(net_norm_addr(addr6, TRUE, result, &v6) && v6 && !memcmp(addr6, result, 16));
    assert(!net_norm_addr(zero, TRUE, result, &v6));
    assert(!net_norm_addr(loop4, FALSE, result, &v6));
}

static void format_tests(void)
{
    WCHAR b[32] = L"x";
    assert(xml_escape(L"", b, 1) && !*b);
    assert(xml_escape(L"<&>", b, 14) && !wcscmp(b, L"&lt;&amp;&gt;"));
    assert(!xml_escape(L"<&>", b, 13) && !*b);
    b[0] = L'x';
    assert(!xml_escape(L"", b, 0) && b[0] == L'x');

    fmt_int(b, 3, 95); assert(!wcscmp(b, L"10"));
    fmt_temp(b, 32, NOVAL); assert(!wcscmp(b, L"–°"));
    fmt_temp(b, 32, 155); assert(!wcscmp(b, L"16°"));
    fmt_dec(b, 32, 137); assert(!wcscmp(b, L"13.7"));
    fmt_dec(b, 32, 10005); assert(!wcscmp(b, L"1001"));
    fmt_int(b, 32, LONG_MAX); assert(!wcscmp(b, L"214748365"));
    fmt_gb(b, 32, 0.5); assert(!wcscmp(b, L"512 MB"));
    fmt_gb(b, 32, 1.5); assert(!wcscmp(b, L"1.5 GB"));
    fmt_mbit(b, 32, 0.01); assert(!wcscmp(b, L"<0.1"));
    fmt_mbit(b, 32, 100); assert(!wcscmp(b, L"100"));
    wcscpy(b, L"XXXXX");
    fmt_gb(b, 3, 0.5);
    assert(!wcscmp(b, L"51") && b[3] == L'X');
    b[0] = L'x';
    fmt_gb(b, 0, 0.5);
    assert(b[0] == L'x');
}

int main(void)
{
    address_tests();
    format_tests();
    assert(log_bar(-3, 1000) == 0 && log_bar(0, 0) == 0);
    assert(fabs(log_bar(9, 99) - 50) < 1e-8 && log_bar(100, 0) == 100);
    assert(core_load_percent(25, 50, 50) == 75);
    assert(core_load_percent(0, 0, 0) == 0);
    assert(core_load_percent(101, 100, 0) == 0 && core_load_percent(-1, 100, 0) == 100);
    puts("PASS: address normalization, escaping, formatting and load calculations");
    return 0;
}
