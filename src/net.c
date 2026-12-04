#include "rm.h"

/* ------------------------------------------------------------------------- */
/* Use the adapter with the default Internet route. When offline, add up the traffic on all active
   physical adapters. */

static NET_IFINDEX g_netIf;
static ULONGLONG   g_netIfCheckedAt;
static ULONG64     g_prevIn, g_prevOut;
static ULONGLONG   g_prevNetTick;
static NET_IFINDEX g_prevNetIf = (NET_IFINDEX)-1;
static BOOL        g_netInit;
static BOOL        g_netLogged;
static ULONGLONG   g_netLogAt;

static NET_IFINDEX net_default_if(void)
{
    struct sockaddr_in a;
    ZeroMemory(&a, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = 0x08080808;          /* 8.8.8.8 has the same representation in either byte order. */
    DWORD idx = 0;
    if (GetBestInterfaceEx((struct sockaddr *)&a, &idx) == NO_ERROR)
        return idx;
    return 0;
}

void net_sample(void)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_netIfCheckedAt > 10000 || !g_netIfCheckedAt) {
        NET_IFINDEX prevIf = g_netIf;
        g_netIf = net_default_if();
        g_netIfCheckedAt = now;
        if (g_netIf != prevIf || !g_netLogged) {
            MIB_IF_ROW2 r;
            ZeroMemory(&r, sizeof r);
            r.InterfaceIndex = g_netIf;
            if (g_netIf && GetIfEntry2(&r) == NO_ERROR)
                diag("Nätverk: kort %lu \"%ls\" (%ls), typ %lu, in %llu / ut %llu byte, länk %llu Mbit",
                     (unsigned long)g_netIf, r.Alias, r.Description, (unsigned long)r.Type,
                     (unsigned long long)r.InOctets, (unsigned long long)r.OutOctets,
                     (unsigned long long)(r.ReceiveLinkSpeed / 1000000ULL));
            else
                diag("Nätverk: ingen standardväg hittades (index %lu)", (unsigned long)g_netIf);
            g_netLogged = TRUE;
            g_netLogAt = now + 30000;
        }
    }
    if (g_netLogAt && now >= g_netLogAt) {   /* Check 30 seconds later whether the counters have advanced. */
        diag("Nätverk efter 30 s: ned %.2f / upp %.2f Mbit/s", get(&g_netDown) / 10.0, get(&g_netUp) / 10.0);
        g_netLogAt = 0;
    }

    ULONG64 in = 0, out = 0;
    double linkIn = 1000, linkOut = 1000;
    BOOL ok = FALSE, viaDefault = FALSE;

    if (g_netIf) {
        MIB_IF_ROW2 row;
        ZeroMemory(&row, sizeof row);
        row.InterfaceIndex = g_netIf;
        if (GetIfEntry2(&row) == NO_ERROR) {
            in = row.InOctets;
            out = row.OutOctets;
            if (row.ReceiveLinkSpeed && row.ReceiveLinkSpeed != (ULONG64)-1) linkIn = (double)row.ReceiveLinkSpeed / 1e6;
            if (row.TransmitLinkSpeed && row.TransmitLinkSpeed != (ULONG64)-1) linkOut = (double)row.TransmitLinkSpeed / 1e6;
            ok = viaDefault = TRUE;
        }
    }
    if (!ok) {
        PMIB_IF_TABLE2 t = NULL;
        if (GetIfTable2(&t) == NO_ERROR && t) {
            for (ULONG i = 0; i < t->NumEntries; i++) {
                const MIB_IF_ROW2 *r = &t->Table[i];
                if (!r->InterfaceAndOperStatusFlags.HardwareInterface || r->InterfaceAndOperStatusFlags.FilterInterface)
                    continue;
                if (r->OperStatus != IfOperStatusUp || r->Type == IF_TYPE_SOFTWARE_LOOPBACK)
                    continue;
                in += r->InOctets;
                out += r->OutOctets;
            }
            FreeMibTable(t);
            ok = TRUE;
        }
    }
    if (!ok) {
        put(&g_netDown, NAN); put(&g_netUp, NAN);
        put(&g_netDownPct, NAN); put(&g_netUpPct, NAN);
        g_netInit = FALSE;
        return;
    }

    NET_IFINDEX cur = viaDefault ? g_netIf : 0;
    if (g_netInit && cur == g_prevNetIf && now > g_prevNetTick && in >= g_prevIn && out >= g_prevOut) {
        double sec = (double)(now - g_prevNetTick) / 1000.0;
        double d = (double)(in - g_prevIn) * 8.0 / 1e6 / sec;
        double u = (double)(out - g_prevOut) * 8.0 / 1e6 / sec;
        put(&g_netDown, d);
        put(&g_netUp, u);
        put(&g_netDownPct, log_bar(d, linkIn));
        put(&g_netUpPct, log_bar(u, linkOut));
    }
    g_prevIn = in;
    g_prevOut = out;
    g_prevNetTick = now;
    g_prevNetIf = cur;
    g_netInit = TRUE;
}

/* Network panel. Show the remote addresses with the most traffic. Windows Resource Monitor uses the
   same ETW provider, Microsoft-Windows-Kernel-Network. Each TCP or UDP send or receive event includes
   the byte count, remote address and process ID. Tracing requires administrator privileges and runs
   only while the panel is open. */

#define NF_CAP  2048                     /* Flows (address and process) per sample interval. The table size must be a power of two. */
#define NA_MAX  256                      /* Addresses tracked across intervals. */
#define NN_MAX  512                      /* Name cache. */
#define ETW_SESSION L"ResourceMonitorNetwork"


NetDetail g_netDet;

typedef struct { BYTE used, v6; BYTE addr[16]; DWORD pid; ULONG64 down, up; } NetFlow;

static SRWLOCK     g_flowLock = SRWLOCK_INIT;
static NetFlow     g_flows[NF_CAP];      /* Filled by the ETW thread and drained by the detail thread. */
static int         g_flowCount;
static TRACEHANDLE g_etwSession;
static TRACEHANDLE g_etwTrace = INVALID_PROCESSTRACE_HANDLE;
static HANDLE      g_etwThread;
static BOOL        g_etwOn;
static BOOL        g_etwShutdown;        /* Shutdown in progress. Do not start a new session. */
CRITICAL_SECTION g_etwLock;       /* Coordinates start and stop between the detail thread and shutdown. */

static const GUID kKernelNetwork = { 0x7dd42a49, 0x5329, 0x4832, { 0x8d, 0xfd, 0x43, 0xd9, 0x79, 0x15, 0x3a, 0x88 } };

/* Exclude traffic between this computer's own addresses. Refresh the list when tracing starts and
   every ten seconds to pick up VPNs and new IPv6 addresses. Protected by g_flowLock. */
#define NL_MAX 256
static BYTE g_localAddr[NL_MAX][16], g_localV6[NL_MAX];
static int  g_localCount;

static void net_local_load(void)
{
    static BYTE addr[NL_MAX][16], v6[NL_MAX];
    int n = 0;
    PMIB_UNICASTIPADDRESS_TABLE t = NULL;
    if (GetUnicastIpAddressTable(AF_UNSPEC, &t) != NO_ERROR || !t) return;
    for (ULONG i = 0; i < t->NumEntries && n < NL_MAX; i++) {
        const SOCKADDR_INET *a = &t->Table[i].Address;
        ZeroMemory(addr[n], 16);
        if (a->si_family == AF_INET) {
            memcpy(addr[n], &a->Ipv4.sin_addr, 4);
            v6[n++] = 0;
        } else if (a->si_family == AF_INET6) {
            memcpy(addr[n], &a->Ipv6.sin6_addr, 16);
            v6[n++] = 1;
        }
    }
    FreeMibTable(t);
    AcquireSRWLockExclusive(&g_flowLock);
    memcpy(g_localAddr, addr, sizeof addr);
    memcpy(g_localV6, v6, sizeof v6);
    g_localCount = n;
    ReleaseSRWLockExclusive(&g_flowLock);
}

/* Caller holds g_flowLock. */
static BOOL net_is_local(const BYTE *addr, BYTE v6)
{
    for (int i = 0; i < g_localCount; i++)
        if (g_localV6[i] == v6 && memcmp(g_localAddr[i], addr, 16) == 0) return TRUE;
    return FALSE;
}

/* Send/receive event IDs are 10/11 for TCP IPv4, 26/27 for TCP IPv6, 42/43 for UDP IPv4 and 58/59 for
   UDP IPv6. The payload starts with PID and size (4 bytes each), then daddr and saddr (4 or 16 bytes
   each). Use daddr for the peer unless it is a local address, in which case use saddr. */
#ifdef RM_DIAG
static volatile LONG g_etwEvents, g_etwUsed;   /* For the diagnostic log. */
static volatile LONG g_etwIds[64];
#define ETW_COUNT(x) InterlockedIncrement(&(x))
#else
#define ETW_COUNT(x) ((void)0)
#endif

static VOID WINAPI net_etw_event(PEVENT_RECORD e)
{
    ETW_COUNT(g_etwEvents);
    if (!IsEqualGUID(&e->EventHeader.ProviderId, &kKernelNetwork)) return;
#ifdef RM_DIAG
    if (e->EventHeader.EventDescriptor.Id < 64) ETW_COUNT(g_etwIds[e->EventHeader.EventDescriptor.Id]);
#endif
    BOOL recv, v6;
    switch (e->EventHeader.EventDescriptor.Id) {
    case 10: case 42: recv = FALSE; v6 = FALSE; break;
    case 11: case 43: recv = TRUE;  v6 = FALSE; break;
    case 26: case 58: recv = FALSE; v6 = TRUE;  break;
    case 27: case 59: recv = TRUE;  v6 = TRUE;  break;
    default: return;
    }
    int alen = v6 ? 16 : 4;
    const BYTE *d = (const BYTE *)e->UserData;
    if (!d || e->UserDataLength < 8 + 2 * alen) return;
    DWORD pid, size;
    memcpy(&pid, d, 4);
    memcpy(&size, d + 4, 4);
    BYTE addr[16], a6, src[16], s6;
    if (!net_norm_addr(d + 8, v6, addr, &a6)) return;
    BOOL srcOk = net_norm_addr(d + 8 + alen, v6, src, &s6);

    AcquireSRWLockExclusive(&g_flowLock);
    if (net_is_local(addr, a6)) {
        if (!srcOk || net_is_local(src, s6)) {
            ReleaseSRWLockExclusive(&g_flowLock);
            return;
        }
        memcpy(addr, src, 16);
        a6 = s6;
    }
    DWORD h = 2166136261u;                    /* FNV-1a hash of address and PID. */
    for (int i = 0; i < 16; i++) h = (h ^ addr[i]) * 16777619u;
    h = (h ^ pid) * 16777619u;
    for (int i = 0; i < NF_CAP; i++) {
        NetFlow *f = &g_flows[(h + (DWORD)i) & (NF_CAP - 1)];
        if (!f->used) {
            if (g_flowCount >= NF_CAP * 3 / 4) break;   /* Table full. Drop this packet. */
            f->used = 1;
            f->v6 = a6;
            memcpy(f->addr, addr, 16);
            f->pid = pid;
            g_flowCount++;
        } else if (f->pid != pid || f->v6 != a6 || memcmp(f->addr, addr, 16) != 0) {
            continue;
        }
        if (recv) f->down += size; else f->up += size;
        ETW_COUNT(g_etwUsed);
        break;
    }
    ReleaseSRWLockExclusive(&g_flowLock);
}

static DWORD WINAPI net_etw_thread(LPVOID unused)
{
    (void)unused;
    TRACEHANDLE t = g_etwTrace;
    ProcessTrace(&t, 1, NULL, NULL);          /* Returns when the session stops. */
    return 0;
}

typedef struct { EVENT_TRACE_PROPERTIES p; WCHAR name[64]; } EtwProps;

static void etw_props(EtwProps *ep)
{
    ZeroMemory(ep, sizeof *ep);
    ep->p.Wnode.BufferSize = sizeof *ep;
    ep->p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    ep->p.Wnode.ClientContext = 1;            /* QueryPerformanceCounter */
    ep->p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    ep->p.BufferSize = 64;                    /* KB */
    ep->p.MinimumBuffers = 4;
    ep->p.MaximumBuffers = 32;
    ep->p.FlushTimer = 1;                     /* Seconds. */
    ep->p.LoggerNameOffset = offsetof(EtwProps, name);
}

void net_etw_stop(void)
{
    EnterCriticalSection(&g_etwLock);
    if (g_etwOn) {
        EtwProps ep;
        etw_props(&ep);
        if (g_etwTrace != INVALID_PROCESSTRACE_HANDLE) CloseTrace(g_etwTrace);
        ControlTraceW(g_etwSession, NULL, &ep.p, EVENT_TRACE_CONTROL_STOP);
        if (g_etwThread) {
            WaitForSingleObject(g_etwThread, 3000);
            CloseHandle(g_etwThread);
        }
        g_etwThread = NULL;
        g_etwTrace = INVALID_PROCESSTRACE_HANDLE;
        g_etwSession = 0;
        g_etwOn = FALSE;
    }
    LeaveCriticalSection(&g_etwLock);
}

/* Stop a session left by a crash. Without administrator privileges the call has no effect. */
void net_etw_stop_leftover(void)
{
    EtwProps ep;
    etw_props(&ep);
    ControlTraceW(0, ETW_SESSION, &ep.p, EVENT_TRACE_CONTROL_STOP);
}

/* Stop tracing on exit and prevent the detail thread from starting another session. */
void net_etw_shutdown(void)
{
    EnterCriticalSection(&g_etwLock);
    g_etwShutdown = TRUE;
    LeaveCriticalSection(&g_etwLock);
    net_etw_stop();
}

/* Start tracing. Return zero on success or a Windows error code. */
static DWORD net_etw_start(void)
{
    DWORD st = ERROR_SUCCESS;
    EnterCriticalSection(&g_etwLock);
    if (g_etwShutdown) { st = ERROR_CANCELLED; goto done; }
    if (g_etwOn) goto done;

    net_local_load();
    EtwProps ep;
    etw_props(&ep);
    st = StartTraceW(&g_etwSession, ETW_SESSION, &ep.p);
    if (st == ERROR_ALREADY_EXISTS) {         /* A session survived a crash. Stop it and start again. */
        etw_props(&ep);
        ControlTraceW(0, ETW_SESSION, &ep.p, EVENT_TRACE_CONTROL_STOP);
        etw_props(&ep);
        st = StartTraceW(&g_etwSession, ETW_SESSION, &ep.p);
    }
    if (st != ERROR_SUCCESS) goto done;

    st = EnableTraceEx2(g_etwSession, &kKernelNetwork, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                        TRACE_LEVEL_INFORMATION, 0x30 /* IPV4 | IPV6 */, 0, 0, NULL);
    if (st == ERROR_SUCCESS) {
        EVENT_TRACE_LOGFILEW lf;
        ZeroMemory(&lf, sizeof lf);
        lf.LoggerName = (LPWSTR)ETW_SESSION;
        lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        lf.EventRecordCallback = net_etw_event;
        g_etwTrace = OpenTraceW(&lf);
        if (g_etwTrace == INVALID_PROCESSTRACE_HANDLE) st = GetLastError() ? GetLastError() : ERROR_GEN_FAILURE;
        else if (!(g_etwThread = CreateThread(NULL, 0, net_etw_thread, NULL, 0, NULL))) st = GetLastError();
    }
    g_etwOn = TRUE;                           /* Set this even on failure so net_etw_stop can clean up. */
    if (st != ERROR_SUCCESS) {
        LeaveCriticalSection(&g_etwLock);
        net_etw_stop();
        return st;
    }
    AcquireSRWLockExclusive(&g_flowLock);
    ZeroMemory(g_flows, sizeof g_flows);
    g_flowCount = 0;
    ReleaseSRWLockExclusive(&g_flowLock);
done:
    LeaveCriticalSection(&g_etwLock);
    return st;
}

/* Prefer the name the application looked up in the Windows DNS cache, such as
   rr4---sn-xxx.googlevideo.com. Fall back to reverse DNS, then to the IP address. */
typedef struct { BYTE used, v6, state, prio, scanned; BYTE addr[16]; WCHAR name[64]; } NameEnt;   /* State: 0 = unknown, 1 = lookup in progress, 2 = complete. */
static NameEnt g_names[NN_MAX];
static int     g_nameCount;
static SRWLOCK g_nameLock = SRWLOCK_INIT;
static volatile LONG g_rdnsBusy;
static BOOL    g_wsaOk;
static ULONGLONG g_dnsScanAt;

typedef struct DnsCacheEntry { struct DnsCacheEntry *next; PWSTR name; USHORT type, len; ULONG flags; } DnsCacheEntry;
typedef BOOL (WINAPI *DnsGetCacheDataTable_fn)(DnsCacheEntry **);
static DnsGetCacheDataTable_fn p_dnsCacheTable;
static BOOL g_dnsCacheTried;

static void addr_str(const BYTE *addr, BOOL v6, WCHAR *out, int cap)
{
    if (!InetNtopW(v6 ? AF_INET6 : AF_INET, (PVOID)addr, out, (size_t)cap)) lstrcpynW(out, L"?", cap);
}

/* Caller holds g_nameLock. */
static NameEnt *name_find(const BYTE *addr, BOOL v6)
{
    for (int i = 0; i < g_nameCount; i++)
        if (g_names[i].v6 == v6 && memcmp(g_names[i].addr, addr, 16) == 0) return &g_names[i];
    return NULL;
}

static NameEnt *name_add(const BYTE *addr, BOOL v6)
{
    NameEnt *n = name_find(addr, v6);
    if (n) return n;
    if (g_nameCount >= NN_MAX) {
        if (g_rdnsBusy) return NULL;          /* Keep the table while a lookup is writing to it. */
        g_nameCount = 0;
    }
    n = &g_names[g_nameCount++];
    ZeroMemory(n, sizeof *n);
    n->used = 1;
    n->v6 = (BYTE)v6;
    memcpy(n->addr, addr, 16);
    return n;
}

static void dns_cache_scanned(void);

/* Scan the DNS cache for addresses that still need names. */
static void dns_cache_scan(void)
{
    if (!g_dnsCacheTried) {
        g_dnsCacheTried = TRUE;
        HMODULE m = GetModuleHandleW(L"dnsapi.dll");
        if (m) p_dnsCacheTable = LOADFN(m, DnsGetCacheDataTable_fn, "DnsGetCacheDataTable");
    }
    DnsCacheEntry *list = NULL;
    if (!p_dnsCacheTable || !p_dnsCacheTable(&list)) { dns_cache_scanned(); return; }
    for (DnsCacheEntry *e = list; e; ) {
        WORD types[2] = { 0, 0 };
        if (e->type == DNS_TYPE_A) types[0] = DNS_TYPE_A;
        else if (e->type == DNS_TYPE_AAAA) types[0] = DNS_TYPE_AAAA;
        else if (e->type == DNS_TYPE_CNAME) { types[0] = DNS_TYPE_A; types[1] = DNS_TYPE_AAAA; }
        BYTE prio = e->type == DNS_TYPE_CNAME ? 2 : 1;   /* The application requested the first name in the CNAME chain. */
        for (int t = 0; t < 2 && types[t] && e->name; t++) {
            PDNS_RECORD rec = NULL;
            if (DnsQuery_W(e->name, types[t], DNS_QUERY_NO_WIRE_QUERY | DNS_QUERY_NO_HOSTS_FILE, NULL, &rec, NULL) != 0)
                continue;
            for (PDNS_RECORD r = rec; r; r = r->pNext) {
                BYTE a[16] = { 0 };
                BOOL v6;
                if (r->wType == DNS_TYPE_A) { memcpy(a, &r->Data.A.IpAddress, 4); v6 = FALSE; }
                else if (r->wType == DNS_TYPE_AAAA) { memcpy(a, &r->Data.AAAA.Ip6Address, 16); v6 = TRUE; }
                else continue;
                AcquireSRWLockExclusive(&g_nameLock);
                NameEnt *n = name_find(a, v6);
                if (n && n->state != 1 && prio > n->prio) {
                    lstrcpynW(n->name, e->name, 64);
                    n->prio = prio;
                    n->state = 2;
                }
                ReleaseSRWLockExclusive(&g_nameLock);
            }
            DnsRecordListFree(rec, DnsFreeRecordList);
        }
        DnsCacheEntry *next = e->next;
        if (e->name) DnsFree(e->name, DnsFreeFlat);
        DnsFree(e, DnsFreeFlat);
        e = next;
    }
    dns_cache_scanned();
}

/* After scanning the DNS cache, try reverse DNS for addresses that still need names. */
static void dns_cache_scanned(void)
{
    AcquireSRWLockExclusive(&g_nameLock);
    for (int i = 0; i < g_nameCount; i++)
        if (g_names[i].state == 0) g_names[i].scanned = 1;
    ReleaseSRWLockExclusive(&g_nameLock);
}

typedef struct { BYTE addr[16]; BOOL v6; } RdnsJob;

static DWORD WINAPI rdns_work(LPVOID arg)
{
    RdnsJob *j = (RdnsJob *)arg;
    WCHAR host[NI_MAXHOST];
    host[0] = 0;
    SOCKADDR_STORAGE ss;
    ZeroMemory(&ss, sizeof ss);
    int len;
    if (j->v6) {
        struct sockaddr_in6 *s = (struct sockaddr_in6 *)&ss;
        s->sin6_family = AF_INET6;
        memcpy(&s->sin6_addr, j->addr, 16);
        len = sizeof *s;
    } else {
        struct sockaddr_in *s = (struct sockaddr_in *)&ss;
        s->sin_family = AF_INET;
        memcpy(&s->sin_addr, j->addr, 4);
        len = sizeof *s;
    }
    BOOL ok = GetNameInfoW((SOCKADDR *)&ss, len, host, NI_MAXHOST, NULL, 0, NI_NAMEREQD) == 0 && host[0];
    AcquireSRWLockExclusive(&g_nameLock);
    NameEnt *n = name_find(j->addr, j->v6);
    if (n && n->state == 1) {
        if (ok) lstrcpynW(n->name, host, 64);
        n->state = 2;                             /* An empty name tells the UI to show the IP address. */
    }
    ReleaseSRWLockExclusive(&g_nameLock);
    InterlockedDecrement(&g_rdnsBusy);
    HeapFree(GetProcessHeap(), 0, j);
    return 0;
}

/* Return the name or, until it is known, the IP address. Start a lookup if needed. */
static void net_host(const BYTE *addr, BOOL v6, WCHAR *out, int cap, BOOL *missing)
{
    AcquireSRWLockExclusive(&g_nameLock);
    NameEnt *n = name_add(addr, v6);
    BOOL have = n && n->state == 2 && n->name[0];
    if (have) lstrcpynW(out, n->name, cap);
    if (n && n->state == 0) *missing = TRUE;
    ReleaseSRWLockExclusive(&g_nameLock);
    if (!have) addr_str(addr, v6, out, cap);
}

/* Run up to four concurrent reverse lookups for addresses missing from the DNS cache. */
static void net_rdns_start(const BYTE *addr, BOOL v6)
{
    if (!g_wsaOk || g_rdnsBusy >= 4) return;
    AcquireSRWLockExclusive(&g_nameLock);
    NameEnt *n = name_find(addr, v6);
    BOOL go = n && n->state == 0 && n->scanned;
    if (go) n->state = 1;
    ReleaseSRWLockExclusive(&g_nameLock);
    if (!go) return;
    RdnsJob *j = (RdnsJob *)HeapAlloc(GetProcessHeap(), 0, sizeof *j);
    if (j) {
        memcpy(j->addr, addr, 16);
        j->v6 = v6;
        InterlockedIncrement(&g_rdnsBusy);
        if (QueueUserWorkItem(rdns_work, j, WT_EXECUTELONGFUNCTION)) return;
        InterlockedDecrement(&g_rdnsBusy);
        HeapFree(GetProcessHeap(), 0, j);
    }
    AcquireSRWLockExclusive(&g_nameLock);
    if ((n = name_find(addr, v6)) != NULL) n->state = 2;
    ReleaseSRWLockExclusive(&g_nameLock);
}

/* Track addresses across intervals and calculate rates over a sliding window of several seconds. ETW
   delivers events in batches roughly once per second. A single interval could otherwise show zero
   traffic and the next twice the actual rate. */
#define NET_WIN 3
typedef struct {
    BYTE    v6;
    BYTE    addr[16];
    DWORD   pid;                         /* Application that most recently accounted for the most traffic to this address. */
    ULONG64 pidBytes;
    ULONG64 down[NET_WIN], up[NET_WIN];  /* Bytes per interval in the window. */
    double  rDown, rUp;                  /* Mbit/s */
} NetAddr;
static NetAddr   g_addrs[NA_MAX];
static int       g_addrCount;
static NetFlow   g_flowCopy[NF_CAP];
static ULONGLONG g_flowSwapAt;
static int       g_netIntervals;
static double    g_winSec[NET_WIN];

void net_detail_reset(void)
{
    g_addrCount = 0;
    g_flowSwapAt = 0;
    g_netIntervals = 0;
    ZeroMemory(g_winSec, sizeof g_winSec);
}

void net_detail_sample(NetDetail *d)
{
    ZeroMemory(d, sizeof *d);
    d->sampled = TRUE;
    d->link = -1;

    NET_IFINDEX idx = g_netIf;
    if (idx) {
        MIB_IF_ROW2 row;
        ZeroMemory(&row, sizeof row);
        row.InterfaceIndex = idx;
        if (GetIfEntry2(&row) == NO_ERROR) {
            lstrcpynW(d->adapter, row.Alias, 64);
            if (row.ReceiveLinkSpeed && row.ReceiveLinkSpeed != (ULONG64)-1) d->link = (double)row.ReceiveLinkSpeed / 1e6;
        }
    }

#ifdef RM_TEST   /* A test build with RM_FAKE set uses sample data for checking the layout without administrator privileges. */
    if (GetEnvironmentVariableW(L"RM_FAKE", NULL, 0)) {
        static const WCHAR *hosts[] = { L"rr4---sn-a5mekn6d.googlevideo.com", L"a.rtmp.youtube.com",
                                        L"lb-140-82-112-21-iad.github.com", L"2a00:1450:400f:80d::200e" };
        static const WCHAR *apps[] = { L"chrome", L"RelayBroadcast", L"git-remote-https", L"svchost" };
        static const double dn[] = { 41.03, 0.12, 0.4, 0.02 }, upv[] = { 0.31, 6.6, 0.0, 0.01 };
        d->ready = TRUE;
        d->nTop = 4;
        for (int i = 0; i < 4; i++) {
            lstrcpynW(d->top[i].host, hosts[i], 64);
            lstrcpynW(d->top[i].app, apps[i], 40);
            d->top[i].down = dn[i];
            d->top[i].up = upv[i];
        }
        return;
    }
#endif
    if (!g_wsaOk) {
        WSADATA w;
        g_wsaOk = WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }
    DWORD st = net_etw_start();
    if (st != ERROR_SUCCESS) {
        if (!g_netIntervals) diag("Nätverksrutan: loggningen startade inte (fel %lu)", (unsigned long)st);
        d->state = st == ERROR_ACCESS_DENIED ? 1 : 2;
        d->err = st;
        return;
    }

    /* Collect the flows since the previous sample. */
    ULONGLONG now = GetTickCount64();
    if (g_netIntervals % 10 == 9) net_local_load();
    AcquireSRWLockExclusive(&g_flowLock);
    memcpy(g_flowCopy, g_flows, sizeof g_flows);
    ZeroMemory(g_flows, sizeof g_flows);
    g_flowCount = 0;
    ReleaseSRWLockExclusive(&g_flowLock);
    double sec = g_flowSwapAt ? (double)(now - g_flowSwapAt) / 1000.0 : 0;
    g_flowSwapAt = now;
    if (sec <= 0.2) return;                   /* The first call starts the sampling interval. */

    int slot = g_netIntervals % NET_WIN;
    g_winSec[slot] = sec;
    for (int i = 0; i < g_addrCount; i++) {
        g_addrs[i].down[slot] = g_addrs[i].up[slot] = 0;
        g_addrs[i].pidBytes = 0;
    }
    for (int i = 0; i < NF_CAP; i++) {
        const NetFlow *f = &g_flowCopy[i];
        if (!f->used) continue;
        NetAddr *a = NULL;
        for (int k = 0; k < g_addrCount && !a; k++)
            if (g_addrs[k].v6 == f->v6 && memcmp(g_addrs[k].addr, f->addr, 16) == 0) a = &g_addrs[k];
        if (!a) {
            if (g_addrCount >= NA_MAX) {      /* Replace the entry with the least traffic in the window. */
                int low = 0;
                ULONG64 lowB = (ULONG64)-1;
                for (int k = 0; k < g_addrCount; k++) {
                    ULONG64 b = 0;
                    for (int w = 0; w < NET_WIN; w++) b += g_addrs[k].down[w] + g_addrs[k].up[w];
                    if (b < lowB) { lowB = b; low = k; }
                }
                a = &g_addrs[low];
            } else {
                a = &g_addrs[g_addrCount++];
            }
            ZeroMemory(a, sizeof *a);
            a->v6 = f->v6;
            memcpy(a->addr, f->addr, 16);
        }
        a->down[slot] += f->down;
        a->up[slot] += f->up;
        if (f->down + f->up > a->pidBytes) { a->pidBytes = f->down + f->up; a->pid = f->pid; }
    }

    /* Calculate Mbit/s over the window and drop addresses with no traffic throughout it. */
    double winSec = 0;
    for (int w = 0; w < NET_WIN; w++) winSec += g_winSec[w];
    int n = 0;
    for (int i = 0; i < g_addrCount; i++) {
        NetAddr *a = &g_addrs[i];
        ULONG64 down = 0, up = 0;
        for (int w = 0; w < NET_WIN; w++) { down += a->down[w]; up += a->up[w]; }
        if (down + up == 0) continue;
        a->rDown = (double)down * 8.0 / 1e6 / winSec;
        a->rUp = (double)up * 8.0 / 1e6 / winSec;
        g_addrs[n++] = *a;
    }
    g_addrCount = n;
    g_netIntervals++;
#ifdef RM_DIAG
    if (g_netIntervals % 5 == 1) {
        char ids[256];
        int o = 0;
        ids[0] = 0;
        for (int i = 0; i < 64 && o < 200; i++)
            if (g_etwIds[i]) o += snprintf(ids + o, sizeof ids - (size_t)o, " %d:%ld", i, (long)g_etwIds[i]);
        diag("Nätverksrutan: %ld händelser, %ld räknade, %d adresser, %d lokala adresser, id:%s",
             (long)g_etwEvents, (long)g_etwUsed, g_addrCount, g_localCount, ids);
        for (int i = 0; i < g_addrCount && i < 5; i++) {
            WCHAR a[64];
            addr_str(g_addrs[i].addr, g_addrs[i].v6, a, 64);
            diag("  %ls pid %lu: ned %.3f / upp %.3f Mbit/s", a, (unsigned long)g_addrs[i].pid, g_addrs[i].rDown, g_addrs[i].rUp);
        }
    }
#endif
    d->ready = TRUE;

    /* Keep the busiest addresses above about 2.5 kB/s. */
    int pick[NET_TOP], np = 0;
    while (np < NET_TOP) {
        int best = -1;
        for (int i = 0; i < g_addrCount; i++) {
            double v = g_addrs[i].rDown + g_addrs[i].rUp;
            BOOL taken = FALSE;
            for (int k = 0; k < np; k++) taken |= pick[k] == i;
            if (!taken && v >= 0.02 && (best < 0 || v > g_addrs[best].rDown + g_addrs[best].rUp)) best = i;
        }
        if (best < 0) break;
        pick[np++] = best;
    }

    BOOL missing = FALSE;
    const SysProc *snap = np ? proc_snapshot() : NULL;
    for (int k = 0; k < np; k++) {
        const NetAddr *a = &g_addrs[pick[k]];
        NetItem *it = &d->top[k];
        it->down = a->rDown;
        it->up = a->rUp;
        net_host(a->addr, a->v6, it->host, 64, &missing);
        if (a->pid == 0 || a->pid == 4) lstrcpynW(it->app, L"System", 40);
        else {
            _snwprintf(it->app, 40, L"pid %lu", (unsigned long)a->pid);
            it->app[39] = 0;
            for (const SysProc *p = snap; p; p = proc_next(p))
                if ((DWORD)(ULONG_PTR)p->UniqueProcessId == a->pid) { proc_name(p, it->app, 40); break; }
        }
    }
    d->nTop = np;

    /* For unknown names, scan the DNS cache at most once every three seconds, then try reverse DNS. */
    if (missing && now - g_dnsScanAt > 3000) {
        g_dnsScanAt = now;
        dns_cache_scan();
        for (int k = 0; k < np; k++) {
            BOOL dummy = FALSE;
            net_host(g_addrs[pick[k]].addr, g_addrs[pick[k]].v6, d->top[k].host, 64, &dummy);
        }
    }
    for (int k = 0; k < np; k++)
        net_rdns_start(g_addrs[pick[k]].addr, g_addrs[pick[k]].v6);
}
