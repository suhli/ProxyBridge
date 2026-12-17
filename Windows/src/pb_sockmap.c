#include "pb_internal.h"

// Owner-PID & UDP socket lifecycle tracking from WinDivert's SOCKET layer.
//
// 1. TCP: reports every connect() with its ProcessId *before* the SYN is sent -> O(1) lookup.
// 2. UDP: reports BIND, CONNECT, and CLOSE events with WFP kernel EndpointId, ProcessId,
//    LocalAddr, LocalPort, and IPv6 family -> O(1) socket identity lookup and immediate
//    invalidation of UDP conntrack, DIRECT cache, PID cache, and UDP relay sessions whenever
//    a UDP socket closes or a local port is reused (even by the same PID before sending data).
//
// Platform limitation:
//   Sockets that were already bound before WinDivertOpen(..., WINDIVERT_LAYER_SOCKET, ...)
//   will not have an initial BIND event (their endpoint_id stays 0 until a CONNECT/CLOSE
//   occurs). For those sockets, any subsequent CLOSE or new BIND on the same (port, family)
//   still increments g_udp_port_gen and invalidates caches immediately. If the SOCKET layer
//   itself fails to open, lookups gracefully fall back to GetExtendedUdpTable / GetExtendedTcpTable.

#define SOCKMAP_FRESH_MS  8000
#define UDP_SOCK_BUCKETS  1024

typedef struct { volatile LONG pid; volatile LONG tick; } SOCKMAP_ENTRY;
typedef struct UDP_SOCK_ENTRY {
    UINT64 endpoint_id;
    DWORD  pid;
    UINT16 port;
    BOOL   is_ipv6;
    UINT8  local_ip[16];     // network byte order (first 4 bytes for IPv4, 16 for IPv6)
    BOOL   is_wildcard;      // TRUE when bound to 0.0.0.0 or ::
    LONG   sock_gen;
    struct UDP_SOCK_ENTRY *next;
} UDP_SOCK_ENTRY;

static SOCKMAP_ENTRY  g_sockmap[65536];
static UDP_SOCK_ENTRY *g_udp_socks[UDP_SOCK_BUCKETS];
static SRWLOCK        g_udp_sock_lock = SRWLOCK_INIT;
static volatile LONG  g_udp_port_gen[65536][2];
static volatile BOOL  g_sockmap_udp_test_mode = FALSE;
volatile LONG         g_udp_inval_seq = 0;

static HANDLE g_sock_handle = INVALID_HANDLE_VALUE;
static HANDLE g_sock_thread = NULL;
static volatile LONG g_sock_events = 0, g_sock_hits = 0, g_sock_scans = 0;

static UINT32 udp_sock_bucket(UINT16 port, BOOL is_ipv6)
{
    return ((UINT32)port * 2u + (is_ipv6 ? 1u : 0u)) % UDP_SOCK_BUCKETS;
}

static BOOL addr_is_zero(BOOL is_ipv6, const UINT8 ip[16])
{
    int len = is_ipv6 ? 16 : 4;
    for (int i = 0; i < len; i++) if (ip[i] != 0) return FALSE;
    return TRUE;
}

static LONG bump_port_gen(UINT16 port, BOOL is_ipv6)
{
    int fi = is_ipv6 ? 1 : 0;
    LONG g = InterlockedIncrement(&g_udp_port_gen[port][fi]);
    if (g == 0) g = InterlockedIncrement(&g_udp_port_gen[port][fi]);
    return g;
}

BOOL sockmap_udp_active(void)
{
    return g_sock_thread != NULL || g_sockmap_udp_test_mode;
}

void sockmap_udp_set_test_mode(BOOL enabled)
{
    g_sockmap_udp_test_mode = enabled;
}

LONG sockmap_udp_port_gen(UINT16 port, BOOL is_ipv6)
{
    return InterlockedCompareExchange(&g_udp_port_gen[port][is_ipv6 ? 1 : 0], 0, 0);
}

void sockmap_udp_reset(void)
{
    AcquireSRWLockExclusive(&g_udp_sock_lock);
    for (int i = 0; i < UDP_SOCK_BUCKETS; i++)
    {
        UDP_SOCK_ENTRY *e = g_udp_socks[i];
        while (e != NULL)
        {
            UDP_SOCK_ENTRY *nx = e->next;
            free(e);
            e = nx;
        }
        g_udp_socks[i] = NULL;
    }
    ReleaseSRWLockExclusive(&g_udp_sock_lock);
    ZeroMemory((void *)g_udp_port_gen, sizeof(g_udp_port_gen));
    InterlockedIncrement(&g_udp_inval_seq);
}

void sockmap_process_udp_event(UINT8 event, UINT64 endpoint_id, DWORD pid, BOOL is_ipv6, const UINT8 local_ip[16], UINT16 local_port)
{
    if (local_port == 0) return;
    UINT8 ip[16] = {0};
    if (local_ip != NULL) memcpy(ip, local_ip, is_ipv6 ? 16 : 4);
    BOOL is_wc = addr_is_zero(is_ipv6, ip);
    UINT32 b = udp_sock_bucket(local_port, is_ipv6);

    if (event == WINDIVERT_EVENT_SOCKET_BIND || event == WINDIVERT_EVENT_SOCKET_CONNECT)
    {
        BOOL is_new_socket = TRUE;
        AcquireSRWLockExclusive(&g_udp_sock_lock);
        UDP_SOCK_ENTRY *existing = NULL;
        for (UDP_SOCK_ENTRY *e = g_udp_socks[b]; e != NULL; e = e->next)
        {
            if (e->port == local_port && !e->is_ipv6 == !is_ipv6 &&
                endpoint_id != 0 && e->endpoint_id == endpoint_id)
            {
                existing = e;
                break;
            }
        }
        if (existing != NULL)
        {
            // Same socket (e.g. BIND followed by CONNECT): refine PID/local IP without tearing down its session.
            is_new_socket = FALSE;
            if (pid != 0) existing->pid = pid;
            if (!is_wc)
            {
                memcpy(existing->local_ip, ip, is_ipv6 ? 16 : 4);
                existing->is_wildcard = FALSE;
            }
        }
        else
        {
            LONG gen = bump_port_gen(local_port, is_ipv6);
            UDP_SOCK_ENTRY *ne = (UDP_SOCK_ENTRY *)calloc(1, sizeof(*ne));
            if (ne != NULL)
            {
                ne->endpoint_id = endpoint_id;
                ne->pid = pid;
                ne->port = local_port;
                ne->is_ipv6 = is_ipv6 ? TRUE : FALSE;
                memcpy(ne->local_ip, ip, is_ipv6 ? 16 : 4);
                ne->is_wildcard = is_wc;
                ne->sock_gen = gen;
                ne->next = g_udp_socks[b];
                g_udp_socks[b] = ne;
            }
        }
        ReleaseSRWLockExclusive(&g_udp_sock_lock);

        if (is_new_socket)
        {
            // A brand-new UDP socket bound/connected on this port: invalidate any prior socket's conntrack/PID/session.
            udp_conntrack_invalidate_socket(local_port, is_ipv6, ip, is_wc, endpoint_id, FALSE);
            if (!is_ipv6) remove_cached_pid_port(local_port, TRUE);
            InterlockedIncrement(&g_udp_inval_seq);
            udp_relay_wake();
        }
    }
    else if (event == WINDIVERT_EVENT_SOCKET_CLOSE)
    {
        AcquireSRWLockExclusive(&g_udp_sock_lock);
        UDP_SOCK_ENTRY **pp = &g_udp_socks[b];
        while (*pp != NULL)
        {
            UDP_SOCK_ENTRY *e = *pp;
            BOOL match = (e->port == local_port && !e->is_ipv6 == !is_ipv6) &&
                         ((endpoint_id != 0 && e->endpoint_id == endpoint_id) ||
                          (endpoint_id == 0 && (is_wc || e->is_wildcard || memcmp(e->local_ip, ip, is_ipv6 ? 16 : 4) == 0)));
            if (match)
            {
                *pp = e->next;
                free(e);
                if (endpoint_id != 0) break;
            }
            else
            {
                pp = &(*pp)->next;
            }
        }
        bump_port_gen(local_port, is_ipv6);
        ReleaseSRWLockExclusive(&g_udp_sock_lock);

        udp_conntrack_invalidate_socket(local_port, is_ipv6, ip, is_wc, endpoint_id, TRUE);
        if (!is_ipv6) remove_cached_pid_port(local_port, TRUE);
        InterlockedIncrement(&g_udp_inval_seq);
        udp_relay_wake();
    }
}

BOOL sockmap_udp_lookup(UINT16 port, BOOL is_ipv6, const UINT8 local_ip[16], DWORD *out_pid, UINT64 *out_endpoint_id, LONG *out_sock_gen)
{
    if (!sockmap_udp_active() || port == 0) return FALSE;
    UINT32 b = udp_sock_bucket(port, is_ipv6);
    int ip_len = is_ipv6 ? 16 : 4;
    BOOL found = FALSE;

    AcquireSRWLockShared(&g_udp_sock_lock);
    UDP_SOCK_ENTRY *exact = NULL, *wild = NULL;
    for (UDP_SOCK_ENTRY *e = g_udp_socks[b]; e != NULL; e = e->next)
    {
        if (e->port != port || !e->is_ipv6 != !is_ipv6) continue;
        if (!e->is_wildcard && local_ip != NULL && memcmp(e->local_ip, local_ip, ip_len) == 0)
        {
            exact = e;
            break;
        }
        if (e->is_wildcard && wild == NULL)
            wild = e;
    }
    UDP_SOCK_ENTRY *hit = exact ? exact : wild;
    if (hit != NULL)
    {
        if (out_pid != NULL) *out_pid = hit->pid;
        if (out_endpoint_id != NULL) *out_endpoint_id = hit->endpoint_id;
        if (out_sock_gen != NULL) *out_sock_gen = hit->sock_gen;
        found = TRUE;
    }
    ReleaseSRWLockShared(&g_udp_sock_lock);
    return found;
}

BOOL sockmap_udp_is_valid(UINT16 port, BOOL is_ipv6, const UINT8 local_ip[16], DWORD pid, UINT64 endpoint_id, LONG sock_gen)
{
    if (!sockmap_udp_active() || port == 0) return TRUE;

    if (endpoint_id != 0)
    {
        UINT32 b = udp_sock_bucket(port, is_ipv6);
        int ip_len = is_ipv6 ? 16 : 4;
        BOOL alive = FALSE;
        AcquireSRWLockShared(&g_udp_sock_lock);
        for (UDP_SOCK_ENTRY *e = g_udp_socks[b]; e != NULL; e = e->next)
        {
            if (e->port == port && !e->is_ipv6 == !is_ipv6 && e->endpoint_id == endpoint_id)
            {
                BOOL pid_ok = (pid == 0 || e->pid == 0 || e->pid == pid);
                BOOL ip_ok = (local_ip == NULL || e->is_wildcard || memcmp(e->local_ip, local_ip, ip_len) == 0);
                alive = pid_ok && ip_ok;
                break;
            }
        }
        ReleaseSRWLockShared(&g_udp_sock_lock);
        return alive;
    }

    // Pre-existing socket (no initial BIND event): invalid as soon as any BIND/CONNECT/CLOSE bumps port_gen.
    return sockmap_udp_port_gen(port, is_ipv6) == sock_gen;
}

static DWORD WINAPI sockmap_thread(LPVOID arg)
{
    (void)arg;
    WINDIVERT_ADDRESS addr;
    while (1)
    {
        if (!WinDivertRecv(g_sock_handle, NULL, 0, NULL, &addr))
        {
            DWORD err = GetLastError();
            if (!running || err == ERROR_INVALID_HANDLE || err == ERROR_NO_DATA || err == ERROR_OPERATION_ABORTED)
                break;
            Sleep(5);
            continue;
        }
        if (addr.Event == WINDIVERT_EVENT_SOCKET_CONNECT && addr.Socket.Protocol == IPPROTO_TCP &&
            addr.Socket.LocalPort != 0 && addr.Socket.ProcessId != 0)
        {
            SOCKMAP_ENTRY *e = &g_sockmap[addr.Socket.LocalPort];
            InterlockedExchange(&e->tick, 0);                       // invalidate while updating
            InterlockedExchange(&e->pid, (LONG)addr.Socket.ProcessId);
            LONG t = (LONG)GetTickCount(); if (t == 0) t = 1;
            InterlockedExchange(&e->tick, t);
            if (InterlockedIncrement(&g_sock_events) == 1)
                log_message("Process lookup: socket events active (first: PID %lu, local port %u)",
                            (unsigned long)addr.Socket.ProcessId, (unsigned)addr.Socket.LocalPort);
        }
        else if (addr.Socket.Protocol == IPPROTO_UDP && addr.Socket.LocalPort != 0 &&
                 (addr.Event == WINDIVERT_EVENT_SOCKET_BIND ||
                  addr.Event == WINDIVERT_EVENT_SOCKET_CONNECT ||
                  addr.Event == WINDIVERT_EVENT_SOCKET_CLOSE))
        {
            UINT8 net_ip[16] = {0};
            BOOL is_v6 = addr.IPv6 != 0;
            if (is_v6)
            {
                UINT32 net_words[4];
                WinDivertHelperHtonIPv6Address(addr.Socket.LocalAddr, net_words);
                memcpy(net_ip, net_words, 16);
            }
            else
            {
                UINT32 net_v4 = htonl(addr.Socket.LocalAddr[0]);
                memcpy(net_ip, &net_v4, 4);
            }
            sockmap_process_udp_event((UINT8)addr.Event, addr.Socket.EndpointId, addr.Socket.ProcessId,
                                      is_v6, net_ip, addr.Socket.LocalPort);
        }
    }
    return 0;
}

BOOL sockmap_start(void)
{
    ZeroMemory(g_sockmap, sizeof(g_sockmap));
    sockmap_udp_reset();
    g_sock_events = g_sock_hits = g_sock_scans = 0;
    g_sock_handle = WinDivertOpen("event == CONNECT or (udp and (event == BIND or event == CLOSE))",
                                  WINDIVERT_LAYER_SOCKET, 0,
                                  WINDIVERT_FLAG_SNIFF | WINDIVERT_FLAG_RECV_ONLY);
    if (g_sock_handle == INVALID_HANDLE_VALUE)
    {
        log_message("Process lookup: socket layer unavailable (%lu), using the TCP/UDP table scan", GetLastError());
        return FALSE;
    }
    WinDivertSetParam(g_sock_handle, WINDIVERT_PARAM_QUEUE_LENGTH, 16384);
    g_sock_thread = CreateThread(NULL, 0, sockmap_thread, NULL, 0, NULL);
    if (g_sock_thread == NULL)
    {
        WinDivertClose(g_sock_handle);
        g_sock_handle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    return TRUE;
}

void sockmap_shutdown(void)
{
    if (g_sock_handle != INVALID_HANDLE_VALUE)
        WinDivertShutdown(g_sock_handle, WINDIVERT_SHUTDOWN_BOTH);
}

BOOL sockmap_stop(void)
{
    sockmap_shutdown();
    if (g_sock_thread != NULL)
    {
        DWORD wr = WaitForSingleObject(g_sock_thread, g_pb_stop_sockmap_wait_ms);
        if (wr != WAIT_OBJECT_0)
        {
            log_message("[LIFECYCLE] Stop: sockmap worker did not exit within %lu ms (wait=%lu)",
                        (unsigned long)g_pb_stop_sockmap_wait_ms, (unsigned long)wr);
            return FALSE;
        }
        CloseHandle(g_sock_thread);
        g_sock_thread = NULL;
        log_message("Process lookup: %ld connections resolved via socket events, %ld via table scan",
                    g_sock_hits, g_sock_scans);
    }
    if (g_sock_handle != INVALID_HANDLE_VALUE)
    {
        WinDivertClose(g_sock_handle);
        g_sock_handle = INVALID_HANDLE_VALUE;
    }
    sockmap_udp_reset();
    return TRUE;
}

// PID that connect()ed from this local port in the last SOCKMAP_FRESH_MS, or 0 (use the table).
DWORD sockmap_lookup_tcp(UINT16 port)
{
    if (g_sock_thread == NULL || port == 0)
        return 0;
    SOCKMAP_ENTRY *e = &g_sockmap[port];
    LONG t1 = e->tick;
    LONG pid = e->pid;
    LONG t2 = e->tick;
    if (t1 == 0 || t1 != t2 || pid == 0)
        return 0;
    if ((LONG)((LONG)GetTickCount() - t1) > SOCKMAP_FRESH_MS)
        return 0;
    InterlockedIncrement(&g_sock_hits);
    return (DWORD)pid;
}

void sockmap_note_scan(void)
{
    InterlockedIncrement(&g_sock_scans);
}
