#include "pb_internal.h"

// Core: shared globals, WinDivert packet loop, lifecycle (Start/Stop), DllMain.

// ==== shared global definitions ====
PROXY_CONFIG g_proxy_configs[MAX_PROXY_CONFIGS];
int g_proxy_config_count = 0;
UINT32 g_next_config_id = 1;

CONNECTION_INFO *connection_hash_table[CONNECTION_HASH_SIZE] = {NULL};
// Reverse index keyed by original destination, so inbound UDP relay replies map back to
// the client in O(1) instead of scanning the whole table per datagram (games/downloads
// generate a high inbound packet rate against a large connection table). Both tables are
// guarded by `lock`; every add/update/remove/cleanup keeps them consistent.
LOGGED_CONNECTION *logged_connections = NULL;
int g_logged_count = 0;  // running length of logged_connections (guarded by `lock`)
PROCESS_RULE *rules_list = NULL;
UINT32 g_next_rule_id = 1;
SRWLOCK lock = SRWLOCK_INIT;

// Guards rules_list and the rule nodes/strings it points to. Separate from `lock`
// (which guards the connection table + PID cache) so rule edits from the GUI thread
// never block the packet path's connection bookkeeping. A zero-initialised SRWLOCK is
// already in the valid unlocked state, so this is safe to use before ProxyBridge_Start.
SRWLOCK g_rules_lock = SRWLOCK_INIT;
static SRWLOCK g_lifecycle_lock = SRWLOCK_INIT;
volatile LONG g_engine_state = PB_ENGINE_STOPPED;
DWORD g_pb_stop_thread_wait_ms  = 8000;
DWORD g_pb_stop_handler_wait_ms = 35000;
DWORD g_pb_stop_fw_wait_ms      = 20000;
DWORD g_pb_stop_relay_wait_ms   = 3000;
DWORD g_pb_stop_sockmap_wait_ms = 2000;
HANDLE windivert_handle = INVALID_HANDLE_VALUE;
HANDLE packet_thread[NUM_PACKET_THREADS] = {NULL};
HANDLE proxy_thread = NULL;
HANDLE udp_relay_thread = NULL;
HANDLE cleanup_thread = NULL;
PID_CACHE_ENTRY *pid_cache[PID_CACHE_SIZE] = {NULL};
volatile BOOL g_has_active_rules = FALSE;
volatile BOOL g_application_mode = FALSE;
volatile LONG g_policy_gen = 1;

void policy_bump_generation(void)
{
    InterlockedIncrement(&g_policy_gen);
    udp_direct_reset();
}
// Set when at least one enabled rule carries a domain filter. Gates the DNS-cache
// lookup in match_rule so setups without domain rules pay zero extra cost.
volatile BOOL g_has_domain_rules = FALSE;
volatile BOOL g_proxy_enabled = TRUE;
SOCKET udp_relay_socket = INVALID_SOCKET;
SOCKET udp_relay_socket6 = INVALID_SOCKET;
volatile BOOL running = FALSE;
DWORD g_current_process_id = 0;

BOOL g_traffic_logging_enabled = TRUE;

DNS_CACHE_ENTRY    *g_dns_cache[DNS_CACHE_BUCKETS];
DNS_CACHE_ENTRY_V6 *g_dns_cache_v6[DNS_CACHE_BUCKETS];
SRWLOCK             g_dns_cache_lock;

// per src port decision cache.
//
// check_process_rule() resolves (src_port) to DIRECT, PROXY, or BLOCK,
// every subsequent packet from that port gets the cached answer in 5 cycles
// (one atomic read). this is needed else every outbound data/ack segment from an
// established connection re runs the full check_process_rule() path:
//   GetExtendedTcpTable (malloc + kernel roundtrip)
//   + OpenProcess + QueryFullProcessImageName
//   + rule list walk
// On a sustained 300 Mbps download (17 000 packets/sec) that is thousands of
// kernel calls per second, saturating a single core.
//
// Layout: two 2048-LONG bitmaps, 8 KB each.
//   port_decided_bitmap : bit set = decision is cached for this port
//   port_direct_bitmap  : bit set = decision was DIRECT (bit clear = PROXY/BLOCK)
// Together they encode three states per port:
//   decided=0            -> no cached decision, call check_process_rule
//   decided=1, direct=1  -> DIRECT, pass packet unchanged
//   decided=1, direct=0  -> already added to connection (PROXY/BLOCK handled)
//
// Thread safety: InterlockedOr/And for writes; plain aligned 32-bit read for
// reads (x86/x64 aligned read is atomic; we only need visibility, not ordering).
volatile LONG port_decided_bitmap[2048] = {0};  // 8 KB
volatile LONG port_direct_bitmap[2048]  = {0};  // 8 KB

UINT16 g_local_relay_port = LOCAL_PROXY_PORT;
UINT16 g_local_udp_relay_port = LOCAL_UDP_RELAY_PORT;
LogCallback g_log_callback = NULL;
ConnectionCallback g_connection_callback = NULL;

// The destination shown in the Connections log: "name (ip)" when the DNS snoop cache knows the name
// (issue #247), else just the IP. ip6 is NULL for IPv4 (ip4 is in network order, as the cache keys it).
static const char *log_destination(char *out, size_t cch, const char *ip_text, const UINT8 *ip6, UINT32 ip4)
{
    char dom[256]; dom[0] = '\0';
    BOOL have = ip6 ? dns_cache_lookup_v6(ip6, dom, sizeof(dom)) : dns_cache_lookup(ip4, dom, sizeof(dom));
    if (!have || dom[0] == '\0') return ip_text;
    snprintf(out, cch, "%s (%s)", dom, ip_text);
    return out;
}

char  *g_pidtbl_buf = NULL;
DWORD  g_pidtbl_cap = 0;

// A fresh outbound SYN (SYN, no ACK) is a brand-new connection, so whatever we remember for
// its source port belongs to an earlier one. Clean closes are cleared on FIN/RST, but many
// connections end without an outbound FIN/RST (peer reset, connect timeout, app killed), and
// Windows later reuses that ephemeral port. Without this the old decision survives until the
// 30-minute sweep: a stale DIRECT bit lets the new connection bypass the proxy, and a stale
// tracking entry redirects it to the previous connection's destination. The result is a proxy
// that works at first and degrades over hours as the port range cycles. A retransmitted SYN
// for a live connection just gets re-evaluated and re-tracked with the same answer.
// TRUE if dst is one of the configured proxy servers (IPv4). The relay's own upstream sockets
// are ordinary outbound connections to that address and draw their local port from the same
// ephemeral pool as the apps. If such a port matches a leftover tracking entry or DIRECT bit of
// an earlier app flow, the relay's own connection to the proxy gets redirected back into the
// relay (or mis-decided) - proxied apps then hang while the log still looks normal, and it
// gets likelier the longer the ephemeral range has been cycling. Traffic to the proxy server
// itself must never be redirected, so it is passed through before any per-port state is used.
#define MAX_LOCAL_ADDRS 64
#define LOCAL_ADDR_TTL_MS 5000
#define MAX_LOCAL_BYPASS_PORTS 8

static SRWLOCK g_local_addr_lock = SRWLOCK_INIT;
static UINT32 g_local_v4[MAX_LOCAL_ADDRS];
static int    g_local_v4_count = 0;
static UINT8  g_local_v6[MAX_LOCAL_ADDRS][16];
static int    g_local_v6_count = 0;
static ULONGLONG g_local_addr_tick = 0;
// Fixed-size atomic port slots so packet hot paths stay lock-free.
static volatile LONG g_local_bypass_ports[MAX_LOCAL_BYPASS_PORTS] = {0};

PROXYBRIDGE_API void ProxyBridge_SetLocalBypassPorts(const UINT16 *ports, UINT32 count)
{
    UINT32 written = 0;
    if (ports != NULL)
    {
        for (UINT32 i = 0; i < count && written < MAX_LOCAL_BYPASS_PORTS; i++)
        {
            if (ports[i] == 0) continue;
            BOOL dup = FALSE;
            for (UINT32 j = 0; j < written; j++)
            {
                if ((UINT16)g_local_bypass_ports[j] == ports[i]) { dup = TRUE; break; }
            }
            if (!dup)
                InterlockedExchange(&g_local_bypass_ports[written++], (LONG)ports[i]);
        }
    }
    for (UINT32 i = written; i < MAX_LOCAL_BYPASS_PORTS; i++)
        InterlockedExchange(&g_local_bypass_ports[i], 0);
}

static void refresh_local_addrs_if_needed(BOOL force)
{
    ULONGLONG now = GetTickCount64();
    if (!force && g_local_addr_tick != 0 && now - g_local_addr_tick < LOCAL_ADDR_TTL_MS)
        return;

    AcquireSRWLockExclusive(&g_local_addr_lock);
    now = GetTickCount64();
    if (!force && g_local_addr_tick != 0 && now - g_local_addr_tick < LOCAL_ADDR_TTL_MS)
    {
        ReleaseSRWLockExclusive(&g_local_addr_lock);
        return;
    }

    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                  GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME;
    ULONG buf_len = 16384;
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(buf_len);
    DWORD rc = addrs != NULL ? GetAdaptersAddresses(AF_UNSPEC, flags, NULL, addrs, &buf_len) : ERROR_OUTOFMEMORY;
    if (rc == ERROR_BUFFER_OVERFLOW && buf_len <= 512 * 1024)
    {
        free(addrs);
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(buf_len);
        rc = addrs != NULL ? GetAdaptersAddresses(AF_UNSPEC, flags, NULL, addrs, &buf_len) : ERROR_OUTOFMEMORY;
    }

    if (rc == NO_ERROR && addrs != NULL)
    {
        int n4 = 0, n6 = 0;
        for (PIP_ADAPTER_ADDRESSES aa = addrs; aa != NULL; aa = aa->Next)
        {
            for (PIP_ADAPTER_UNICAST_ADDRESS ua = aa->FirstUnicastAddress; ua != NULL; ua = ua->Next)
            {
                if (ua->Address.lpSockaddr == NULL) continue;
                ADDRESS_FAMILY fam = ua->Address.lpSockaddr->sa_family;
                if (fam == AF_INET && n4 < MAX_LOCAL_ADDRS)
                {
                    const struct sockaddr_in *s4 = (const struct sockaddr_in *)ua->Address.lpSockaddr;
                    g_local_v4[n4++] = s4->sin_addr.s_addr;
                }
                else if (fam == AF_INET6 && n6 < MAX_LOCAL_ADDRS)
                {
                    const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ua->Address.lpSockaddr;
                    memcpy(g_local_v6[n6++], s6->sin6_addr.u.Byte, 16);
                }
            }
        }
        g_local_v4_count = n4;
        g_local_v6_count = n6;
    }
    free(addrs);
    g_local_addr_tick = now;
    ReleaseSRWLockExclusive(&g_local_addr_lock);
}

static BOOL is_local_unicast_v4(UINT32 ip_net)
{
    refresh_local_addrs_if_needed(FALSE);
    BOOL found = FALSE;
    AcquireSRWLockShared(&g_local_addr_lock);
    for (int i = 0; i < g_local_v4_count; i++)
    {
        if (g_local_v4[i] == ip_net) { found = TRUE; break; }
    }
    ReleaseSRWLockShared(&g_local_addr_lock);
    return found;
}

static BOOL is_local_unicast_v6(const UINT8 ip6[16])
{
    refresh_local_addrs_if_needed(FALSE);
    BOOL found = FALSE;
    AcquireSRWLockShared(&g_local_addr_lock);
    for (int i = 0; i < g_local_v6_count; i++)
    {
        if (memcmp(g_local_v6[i], ip6, 16) == 0) { found = TRUE; break; }
    }
    ReleaseSRWLockShared(&g_local_addr_lock);
    return found;
}

static BOOL is_local_proxy_port(UINT16 port_host)
{
    if (port_host == 0) return FALSE;
    for (int i = 0; i < MAX_LOCAL_BYPASS_PORTS; i++)
    {
        LONG p = g_local_bypass_ports[i];
        if (p != 0 && (UINT16)p == port_host)
            return TRUE;
    }
    int n = g_proxy_config_count;
    if (n > MAX_PROXY_CONFIGS) n = MAX_PROXY_CONFIGS;
    for (int i = 0; i < n; i++)
    {
        const PROXY_CONFIG *c = &g_proxy_configs[i];
        if (c->config_id != 0 && c->type != PROXY_TYPE_CHAIN && c->port == port_host && ((c->resolved_ip & 0xFF) == 127))
            return TRUE;
    }
    return FALSE;
}

static BOOL is_private_lan_v4(UINT32 ip_net)
{
    BYTE b0 = (BYTE)(ip_net & 0xFF);
    BYTE b1 = (BYTE)((ip_net >> 8) & 0xFF);
    return b0 == 10 || (b0 == 172 && b1 >= 16 && b1 <= 31) || (b0 == 192 && b1 == 168);
}

static BOOL is_local_host_v4(UINT32 ip_net, BOOL is_loopback)
{
    if (is_loopback || (ip_net & 0xFF) == 127)
        return TRUE;
    return is_local_unicast_v4(ip_net);
}

static BOOL is_local_host_v6(const UINT8 ip6[16], BOOL is_loopback)
{
    if (is_loopback)
        return TRUE;
    static const UINT8 lb6[16] = {0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,1};
    static const UINT8 v4p[12] = {0,0,0,0, 0,0,0,0, 0,0,0xff,0xff};
    if (memcmp(ip6, lb6, 16) == 0)
        return TRUE;
    if (memcmp(ip6, v4p, 12) == 0)
    {
        UINT32 v4 = 0;
        memcpy(&v4, ip6 + 12, 4);
        return is_local_host_v4(v4, FALSE);
    }
    return is_local_unicast_v6(ip6);
}

static BOOL is_proxy_server_endpoint(UINT32 dst_ip, UINT16 dst_port)
{
    int n = g_proxy_config_count;
    if (n > MAX_PROXY_CONFIGS) n = MAX_PROXY_CONFIGS;
    for (int i = 0; i < n; i++)
    {
        const PROXY_CONFIG *c = &g_proxy_configs[i];
        if (c->config_id != 0 && c->type != PROXY_TYPE_CHAIN && c->port == dst_port && c->resolved_ip == dst_ip)
            return TRUE;
    }
    return FALSE;
}

static BOOL is_proxy_server_endpoint_v4(UINT32 dst_ip, UINT16 dst_port, BOOL is_loopback)
{
    if (is_proxy_server_endpoint(dst_ip, dst_port))
        return TRUE;
    return is_local_proxy_port(dst_port) && is_local_host_v4(dst_ip, is_loopback);
}

static BOOL is_proxy_server_endpoint_v6(const UINT8 dst_ip6[16], UINT16 dst_port, BOOL is_loopback)
{
    return is_local_proxy_port(dst_port) && is_local_host_v6(dst_ip6, is_loopback);
}

static void reset_stale_tcp_state(UINT16 sp, BOOL is_ipv6)
{
    if (sp == g_local_relay_port) return;   // never our own relay's port
    if (port_is_decided(sp) || is_connection_tracked(sp, FALSE, is_ipv6))
    {
        remove_connection(sp, FALSE, is_ipv6);
        port_clear(sp);
    }
}

// Re-injection wrapper. Every WinDivertSend() in the packet loop used to ignore its result, so a
// failed injection dropped the packet without a trace and the sender only noticed on its next
// retransmission (~1 s later). Failures are now counted and logged (first few, then rarely).
static volatile LONG g_send_fail = 0;
static BOOL pb_divert_send(HANDLE h, PVOID pkt, UINT len, const WINDIVERT_ADDRESS *addr)
{
    if (WinDivertSend(h, pkt, len, NULL, addr))
        return TRUE;
    DWORD err = GetLastError();
    LONG n = InterlockedIncrement(&g_send_fail);
    if (n <= 10 || n % 500 == 0)
    {
        PWINDIVERT_IPHDR ip4 = NULL; PWINDIVERT_IPV6HDR ip6 = NULL; PWINDIVERT_TCPHDR t = NULL; PWINDIVERT_UDPHDR u = NULL;
        WinDivertHelperParsePacket(pkt, len, &ip4, &ip6, NULL, NULL, NULL, &t, &u, NULL, NULL, NULL, NULL);
        log_message("WinDivertSend failed (error %lu, %ld total): %s %s %u bytes%s%s%s",
                    err, n, ip4 ? "IPv4" : ip6 ? "IPv6" : "?", t ? "TCP" : u ? "UDP" : "?", len,
                    addr->Outbound ? " outbound" : " inbound", addr->Loopback ? " loopback" : "",
                    (t && t->Syn) ? " SYN" : (t && t->Fin) ? " FIN" : (t && t->Rst) ? " RST" : "");
    }
    return FALSE;
}
#define WinDivertSend(h, p, l, s, a) pb_divert_send((h), (p), (l), (a))

DWORD WINAPI packet_processor(LPVOID arg)
{
    unsigned char packet[MAXBUF];
    UINT packet_len;
    WINDIVERT_ADDRESS addr;
    PWINDIVERT_IPHDR ip_header;
    PWINDIVERT_TCPHDR tcp_header;
    PWINDIVERT_UDPHDR udp_header;
    DWORD recv_fail_streak = 0;

    while (running)
    {
        if (!WinDivertRecv(windivert_handle, packet, sizeof(packet), &packet_len, &addr))
        {
            DWORD err = GetLastError();
            // Handle closed / shut down (ProxyBridge_Stop) - leave quietly.
            if (!running || err == ERROR_INVALID_HANDLE || err == ERROR_NO_DATA || err == ERROR_OPERATION_ABORTED)
                break;

            // Anything else: skip the bad packet, but don't spin or flood the log if the error
            // is persistent. Log the first failure and then once per 1000, back off while it
            // keeps failing, and say so loudly if capture is effectively dead - otherwise the
            // app looks "running" while nothing is being proxied.
            recv_fail_streak++;
            if (recv_fail_streak == 1 || recv_fail_streak % 1000 == 0)
                log_message("Failed to receive packet (%lu), %lu consecutive failures", err, recv_fail_streak);
            if (recv_fail_streak == 5000)
                log_message("Packet capture keeps failing (%lu) - traffic is not being redirected. Restart ProxyBridge.", err);
            if (recv_fail_streak > 10)
                Sleep(recv_fail_streak > 1000 ? 100 : 5);
            continue;
        }
        recv_fail_streak = 0;

        PWINDIVERT_IPV6HDR ipv6_header = NULL;
        WinDivertHelperParsePacket(packet, packet_len, &ip_header, &ipv6_header, NULL,
            NULL, NULL, &tcp_header, &udp_header, NULL, NULL, NULL, NULL);

        if (ip_header == NULL)
        {
            if (ipv6_header == NULL) { continue; }

            // IPv6 UDP
            if (tcp_header == NULL && udp_header != NULL)
            {
                if (addr.Outbound)
                {
                    UINT16 sp = ntohs(udp_header->SrcPort);
                    UINT16 dp = ntohs(udp_header->DstPort);

                    // relay -> app: the header the relay kept names the real sender
                    if (sp == g_local_udp_relay_port)
                    {
                        if (!udp_hdr_strip(packet, &packet_len, NULL, ipv6_header, udp_header)) continue;
                        // ::1 loopback: keep OUTBOUND so the loopback adapter echo
                        // delivers reliably (same reasoning as IPv4 path below).
                        // Non-loopback: inject INBOUND.
                        static const UINT8 _lb6r[16]={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                        if (memcmp(ipv6_header->DstAddr, _lb6r, 16) != 0)
                            addr.Outbound = FALSE;
                        goto ipv6u_send;
                    }

                    if (udp_own_port(sp) || (addr.Loopback && udp_own_port(dp)) ||
                        is_proxy_server_endpoint_v6((const UINT8*)ipv6_header->DstAddr, dp, addr.Loopback != 0) ||
                        (addr.Loopback != 0 && is_proxy_server_endpoint_v6((const UINT8*)ipv6_header->SrcAddr, sp, TRUE)))
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }

                    if (udp_flow_validate(sp, TRUE, 0, (const UINT8*)ipv6_header->SrcAddr, 0, (const UINT8*)ipv6_header->DstAddr, dp))
                    {
                        if (!udp_hdr_insert(packet, &packet_len, NULL, ipv6_header, udp_header)) continue;
                        udp_header->DstPort = htons(g_local_udp_relay_port);
                        static const UINT8 _lb6u2[16]={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                        BOOL both_lb=(memcmp(ipv6_header->SrcAddr,_lb6u2,16)==0&&memcmp(ipv6_header->DstAddr,_lb6u2,16)==0);
                        if (!both_lb)
                        {
                            UINT32 tmp[4];
                            memcpy(tmp,ipv6_header->DstAddr,16);
                            memcpy(ipv6_header->DstAddr,ipv6_header->SrcAddr,16);
                            memcpy(ipv6_header->SrcAddr,tmp,16);
                            addr.Outbound = FALSE;
                        }
                        goto ipv6u_send;
                    }

                    if (is_ipv6_multicast_or_linklocal((const UINT8*)ipv6_header->DstAddr))
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }

                    if (!g_has_active_rules && g_connection_callback == NULL)
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }

                    if (udp_direct_cached(TRUE, ipv6_header->SrcAddr, ipv6_header->DstAddr, sp, dp))
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }

                    RuleAction action6u;
                    DWORD pid6u = 0;
                    UINT32 pcid6u = 0;
                    action6u = check_process_rule_v6((const UINT8*)ipv6_header->SrcAddr, sp, (const UINT8*)ipv6_header->DstAddr, dp, TRUE, &pid6u, &pcid6u);
                    if (action6u == RULE_ACTION_DIRECT && pid6u > 0)
                        udp_direct_remember(TRUE, ipv6_header->SrcAddr, ipv6_header->DstAddr, sp, dp);

                    if (action6u == RULE_ACTION_PROXY && !g_tl_rule_localhost)
                    {
                        const UINT8 *d6=(const UINT8*)ipv6_header->DstAddr;
                        static const UINT8 lb6[16]={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                        static const UINT8 v4p[12]={0,0,0,0,0,0,0,0,0,0,0xff,0xff};
                        if (memcmp(d6,lb6,16)==0||(memcmp(d6,v4p,12)==0&&d6[12]==127))
                            action6u = RULE_ACTION_DIRECT;
                    }

                    // Override PROXY to DIRECT for DHCPv6 ports (546=client, 547=server)
                    if (action6u == RULE_ACTION_PROXY && (dp == 546 || dp == 547))
                        action6u = RULE_ACTION_DIRECT;

                    if (g_connection_callback != NULL && pid6u > 0)
                    {
                        // Fold the 128-bit destination into a 32-bit key so the log-dedup
                        // table distinguishes different IPv6 hosts. Passing 0 (as before)
                        // collapsed every IPv6 destination on the same port/action into one
                        // key, causing distinct hosts to be dropped as duplicates.
                        const UINT32 *dw6 = (const UINT32 *)ipv6_header->DstAddr;
                        UINT32 v6key = dw6[0] ^ dw6[1] ^ dw6[2] ^ dw6[3];

                        char pname[MAX_PROCESS_NAME];
                        if (get_process_name_from_pid(pid6u, pname, sizeof(pname)))
                        {
                            if (connection_log_wanted(pid6u, v6key, dp, sp, TRUE, action6u))
                            {
                                char dstr[64];
                                inet_ntop(AF_INET6, ipv6_header->DstAddr, dstr, sizeof(dstr));
                                char pinfo[128];
                                if (action6u==RULE_ACTION_PROXY){PROXY_CONFIG*pc=find_proxy_config(pcid6u);if(pc)snprintf(pinfo,sizeof(pinfo),"Proxy %s://%s:%d (UDP)",pc->type==PROXY_TYPE_HTTP?"HTTP":"SOCKS5",pc->host,pc->port);else snprintf(pinfo,sizeof(pinfo),"Proxy (UDP)");}
                                else if(action6u==RULE_ACTION_DIRECT) snprintf(pinfo,sizeof(pinfo),"Direct (UDP)");
                                else snprintf(pinfo,sizeof(pinfo),"Blocked (UDP)");
                                char dl[320]; g_connection_callback(extract_filename(pname),pid6u,log_destination(dl,sizeof(dl),dstr,(const UINT8*)ipv6_header->DstAddr,0),dp,pinfo);
                                if(g_traffic_logging_enabled) add_logged_connection(pid6u,v6key,dp,action6u);
                            }
                        }
                    }

                    if (action6u == RULE_ACTION_BLOCK) continue;

                    if (action6u == RULE_ACTION_PROXY)
                    {
                        PROXY_CONFIG *pc6u = find_proxy_config(pcid6u);
                        if (pc6u == NULL || pc6u->type != PROXY_TYPE_SOCKS5)
                        {
                            // HTTP proxy can't relay UDP - drop
                            continue;
                        }
                        add_connection_v6(sp, TRUE, (const UINT8*)ipv6_header->SrcAddr, (const UINT8*)ipv6_header->DstAddr, dp, pcid6u, pid6u, g_tl_rule_id);
                        if (!udp_hdr_insert(packet, &packet_len, NULL, ipv6_header, udp_header)) continue;
                        udp_header->DstPort = htons(g_local_udp_relay_port);
                        static const UINT8 _lb6up[16]={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                        BOOL both_lb=(memcmp(ipv6_header->SrcAddr,_lb6up,16)==0&&memcmp(ipv6_header->DstAddr,_lb6up,16)==0);
                        if (both_lb)
                        {
                            memset(ipv6_header->DstAddr, 0, 16);
                            ((UINT8*)ipv6_header->DstAddr)[15] = 1;
                        }
                        else
                        {
                            UINT32 tmp[4];
                            memcpy(tmp, ipv6_header->DstAddr, 16);
                            memcpy(ipv6_header->DstAddr, ipv6_header->SrcAddr, 16);
                            memcpy(ipv6_header->SrcAddr, tmp, 16);
                            addr.Outbound = FALSE;
                        }
                        goto ipv6u_send;
                    }
                    else
                    {
                        // DIRECT (or no matching rule): unmodified packet, send as-is without
                        // recomputing checksums (wasteful + can clash with NIC offload, #161).
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }
                }
                else
                {
                    if (udp_header->DstPort != htons(g_local_udp_relay_port))
                    {
                        // Snoop IPv6 DNS responses (AAAA records) for the domain cache.
                        if (ntohs(udp_header->SrcPort) == 53)
                        {
                            const UINT8 *udp_payload6 = (const UINT8 *)udp_header + sizeof(WINDIVERT_UDPHDR);
                            int udp_payload6_len = (int)(ntohs(udp_header->Length) - sizeof(WINDIVERT_UDPHDR));
                            if (udp_payload6_len > 0)
                                snoop_dns_response(udp_payload6, udp_payload6_len);
                        }
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }
                }

            ipv6u_send:
                WinDivertHelperCalcChecksums(packet, packet_len, &addr, 0);
                WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                continue;
            }

            // IPv6 TCP only below
            if (tcp_header == NULL)
            {
                WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                continue;
            }

            if (addr.Outbound)
            {
                UINT16 sp = ntohs(tcp_header->SrcPort);
                UINT16 dp = ntohs(tcp_header->DstPort);

                if (sp != g_local_relay_port &&
                    (is_proxy_server_endpoint_v6((const UINT8*)ipv6_header->DstAddr, dp, addr.Loopback != 0) ||
                     (addr.Loopback != 0 && is_proxy_server_endpoint_v6((const UINT8*)ipv6_header->SrcAddr, sp, TRUE))))
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                if (tcp_header->Syn && !tcp_header->Ack)
                    reset_stale_tcp_state(sp, TRUE);

                if (port_is_decided(sp))
                {
                    BOOL was_direct = port_is_direct(sp);   // see the IPv4 path: clear on FIN/RST, then send untouched
                    if (tcp_header->Fin || tcp_header->Rst) port_clear(sp);
                    if (was_direct)
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }
                }

                // relay response: restore original src port and fix up addresses
                if (sp == (UINT16)g_local_relay_port)
                {
                    UINT16 client_sp = ntohs(tcp_header->DstPort);
                    UINT8  orig_dst6[16];
                    UINT16 orig_dst_port = 0;
                    UINT32 dummy_cfg = 0;
                    get_connection_full_v6(client_sp, FALSE, orig_dst6, &orig_dst_port, &dummy_cfg);
                    if (orig_dst_port) tcp_header->SrcPort = htons(orig_dst_port);

                    static const UINT8 _lb6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                    BOOL both_lb = (memcmp(ipv6_header->SrcAddr, _lb6, 16) == 0 &&
                                    memcmp(ipv6_header->DstAddr, _lb6, 16) == 0);
                    if (!both_lb)
                    {
                        UINT32 tmp[4];
                        memcpy(tmp, ipv6_header->DstAddr, 16);
                        memcpy(ipv6_header->DstAddr, ipv6_header->SrcAddr, 16);
                        memcpy(ipv6_header->SrcAddr, tmp, 16);
                        addr.Outbound = FALSE;
                    }
                    if (tcp_header->Rst) remove_connection(client_sp, FALSE, TRUE);
                    else if (tcp_header->Fin) connection_fin(client_sp, TRUE, 2);
                    goto ipv6_send;
                }

                if (is_connection_tracked(sp, FALSE, TRUE))
                {
                    if (tcp_header->Rst) { remove_connection(sp, FALSE, TRUE); port_clear(sp); }
                    else if (tcp_header->Fin) connection_fin(sp, TRUE, 1);
                    tcp_header->DstPort = htons(g_local_relay_port);

                    static const UINT8 _lb6t[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                    BOOL both_lb = (memcmp(ipv6_header->SrcAddr, _lb6t, 16) == 0 &&
                                    memcmp(ipv6_header->DstAddr, _lb6t, 16) == 0);
                    if (!both_lb)
                    {
                        UINT32 tmp[4];
                        memcpy(tmp, ipv6_header->DstAddr, 16);
                        memcpy(ipv6_header->DstAddr, ipv6_header->SrcAddr, 16);
                        memcpy(ipv6_header->SrcAddr, tmp, 16);
                        addr.Outbound = FALSE;
                    }
                    goto ipv6_send;
                }

                // Teardown of an untracked flow: nothing to decide (see the IPv4 path).
                if (tcp_header->Fin || tcp_header->Rst)
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                // skip multicast/link-local
                if (is_ipv6_multicast_or_linklocal((const UINT8*)ipv6_header->DstAddr))
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                if (!g_has_active_rules && g_connection_callback == NULL)
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                RuleAction action6;
                DWORD pid6 = 0;
                UINT32 proxy_config_id6 = 0;
                action6 = check_process_rule_v6((const UINT8*)ipv6_header->SrcAddr, sp, (const UINT8*)ipv6_header->DstAddr, dp, FALSE, &pid6, &proxy_config_id6);

                // ::1 IPv6 loopback - same per-rule "localhost via proxy" flag as IPv4 127.
                if (action6 == RULE_ACTION_PROXY && !g_tl_rule_localhost)
                {
                    const UINT8 *dst6 = (const UINT8*)ipv6_header->DstAddr;
                    // check for ::1 (loopback) or ::ffff:127.x.x.x (v4-mapped loopback)
                    static const UINT8 loopback6[16] = {0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,1};
                    static const UINT8 v4mapped_pfx[12] = {0,0,0,0, 0,0,0,0, 0,0,0xff,0xff};
                    BOOL is_lb6 = (memcmp(dst6, loopback6, 16) == 0);
                    BOOL is_v4mapped_lb = (!is_lb6 && memcmp(dst6, v4mapped_pfx, 12) == 0 && dst6[12] == 127);
                    if (is_lb6 || is_v4mapped_lb)
                        action6 = RULE_ACTION_DIRECT;
                }

                if (g_connection_callback != NULL && tcp_header->Syn && !tcp_header->Ack && pid6 > 0)
                {
                    // Fold the 128-bit destination into a 32-bit dedup key so different
                    // IPv6 hosts aren't collapsed into one entry (see IPv6 UDP path).
                    const UINT32 *dw6 = (const UINT32 *)ipv6_header->DstAddr;
                    UINT32 v6key = dw6[0] ^ dw6[1] ^ dw6[2] ^ dw6[3];

                    char process_name[MAX_PROCESS_NAME];
                    if (get_process_name_from_pid(pid6, process_name, sizeof(process_name)))
                    {
                        if (connection_log_wanted(pid6, v6key, dp, sp, FALSE, action6))
                        {
                            char dest_ip_str[64];
                            const UINT8 *d6 = (const UINT8*)ipv6_header->DstAddr;
                            inet_ntop(AF_INET6, d6, dest_ip_str, sizeof(dest_ip_str));

                            char proxy_info[128];
                            if (action6 == RULE_ACTION_PROXY)
                            {
                                PROXY_CONFIG *pcfg = find_proxy_config(proxy_config_id6);
                                if (pcfg != NULL)
                                    { char d[112]; proxy_describe(pcfg, d, sizeof(d)); snprintf(proxy_info, sizeof(proxy_info), "Proxy %s", d); }
                                else
                                    snprintf(proxy_info, sizeof(proxy_info), "Proxy");
                            }
                            else if (action6 == RULE_ACTION_DIRECT)
                                snprintf(proxy_info, sizeof(proxy_info), "Direct");
                            else
                                snprintf(proxy_info, sizeof(proxy_info), "Blocked");

                            const char *display_name = extract_filename(process_name);
                            char dl[320];
                            g_connection_callback(display_name, pid6, log_destination(dl, sizeof(dl), dest_ip_str, d6, 0), dp, proxy_info);

                            if (g_traffic_logging_enabled)
                                add_logged_connection(pid6, v6key, dp, action6);
                        }
                    }
                }

                if (action6 == RULE_ACTION_DIRECT)
                {
                    port_set_direct(sp);
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }
                else if (action6 == RULE_ACTION_BLOCK)
                {
                    port_set_decided(sp);
                    continue;
                }
                else if (action6 == RULE_ACTION_PROXY)
                {
                    add_connection_v6(sp, FALSE, (const UINT8*)ipv6_header->SrcAddr, (const UINT8*)ipv6_header->DstAddr, dp, proxy_config_id6, pid6, g_tl_rule_id);
                    port_set_decided(sp);
                    tcp_header->DstPort = htons(g_local_relay_port);

                    static const UINT8 _lb6p[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                    BOOL both_lb = (memcmp(ipv6_header->SrcAddr, _lb6p, 16) == 0 &&
                                    memcmp(ipv6_header->DstAddr, _lb6p, 16) == 0);
                    if (!both_lb)
                    {
                        UINT32 tmp[4];
                        memcpy(tmp, ipv6_header->DstAddr, 16);
                        memcpy(ipv6_header->DstAddr, ipv6_header->SrcAddr, 16);
                        memcpy(ipv6_header->SrcAddr, tmp, 16);
                        addr.Outbound = FALSE;
                    }
                    // loopback (::1→::1): just changed DstPort, keep Outbound=TRUE
                    goto ipv6_send;
                }
            }
            else
            {
                if (tcp_header->DstPort != htons(g_local_relay_port))
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }
            }

        ipv6_send:
            WinDivertHelperCalcChecksums(packet, packet_len, &addr, 0);
            WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
            continue;
        }

        if (udp_header != NULL && tcp_header == NULL)
        {
            if (addr.Outbound)
            {
                if (udp_header->SrcPort == htons(g_local_udp_relay_port))
                {
                    // relay -> app: the header the relay kept names the real sender
                    if (udp_hdr_strip(packet, &packet_len, ip_header, NULL, udp_header))
                    {
                        // loopback need outbound injection inbound dont work on windows loopback
                        // bcz fast path skip the recive layer we inject into
                        // outbound makes loopback echo it back as inbound which actualy reach socket
                        // impostor flag stops it getting recaptured again
                        // for real nic inbound injection works fine no extra hop
                        BYTE dst_first_octet = (ntohl(ip_header->DstAddr) >> 24) & 0xFF;
                        if (dst_first_octet != 127)
                            addr.Outbound = FALSE;
                        // else: stay OUTBOUND - loopback echo delivers the packet
                    }
                    else continue;   // not a relay datagram: a source port 34011 would be refused by the app anyway
                }
                else if (udp_own_port(ntohs(udp_header->SrcPort)) ||
                         (addr.Loopback && udp_own_port(ntohs(udp_header->DstPort))) ||
                         is_proxy_server_endpoint_v4(ip_header->DstAddr, ntohs(udp_header->DstPort), addr.Loopback != 0) ||
                         (addr.Loopback != 0 && is_proxy_server_endpoint_v4(ip_header->SrcAddr, ntohs(udp_header->SrcPort), TRUE)))
                {
                    // the relay's own datagrams to and from the proxy or local proxy port: never redirect or evaluate
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }
                else if (udp_flow_validate(ntohs(udp_header->SrcPort), FALSE, ip_header->SrcAddr, NULL, ip_header->DstAddr, NULL, ntohs(udp_header->DstPort)))
                {
                    if (!udp_hdr_insert(packet, &packet_len, ip_header, NULL, udp_header)) continue;
                    udp_header->DstPort = htons(g_local_udp_relay_port);

                    BYTE src_first_octet = (ntohl(ip_header->SrcAddr) >> 24) & 0xFF;
                    BOOL src_is_loopback = (src_first_octet == 127);
                    if (src_is_loopback)
                    {
                        ip_header->DstAddr = htonl(INADDR_LOOPBACK);
                    }
                    else
                    {
                        UINT32 temp_addr = ip_header->DstAddr;
                        ip_header->DstAddr = ip_header->SrcAddr;
                        ip_header->SrcAddr = temp_addr;
                        addr.Outbound = FALSE;
                    }
                }
                else
                {
                    UINT16 src_port = ntohs(udp_header->SrcPort);
                    UINT32 src_ip = ip_header->SrcAddr;
                    UINT32 dest_ip = ip_header->DstAddr;
                    UINT16 dest_port = ntohs(udp_header->DstPort);

                    // if no rule configuree all connection direct with no checks avoid unwanted memory and pocessing whcich could delay
                    if (!g_has_active_rules && g_connection_callback == NULL)
                    {
                        // No rules and no logging - pass through immediately (no checksum needed for unmodified packets)
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }

                    // Known DIRECT flow (decided within the last few seconds): skip the lookup.
                    if (udp_direct_cached(FALSE, &src_ip, &dest_ip, src_port, dest_port))
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }

                    RuleAction action;
                    DWORD pid = 0;
                    UINT32 proxy_config_id = 0;

                    action = check_process_rule(src_ip, src_port, dest_ip, dest_port, TRUE, &pid, &proxy_config_id);
                    if (action == RULE_ACTION_DIRECT && pid > 0)
                        udp_direct_remember(FALSE, &src_ip, &dest_ip, src_port, dest_port);

                    // override PROXY to DIRECT when the matched rule does not allow localhost and the destination is localhost
                    BYTE dest_first_octet = (dest_ip >> 0) & 0xFF;
                    if (action == RULE_ACTION_PROXY && !g_tl_rule_localhost && dest_first_octet == 127)
                        action = RULE_ACTION_DIRECT;

                    // Override PROXY to DIRECT for critical IPs and ports
                    if (action == RULE_ACTION_PROXY && is_broadcast_or_multicast(dest_ip))
                        action = RULE_ACTION_DIRECT;

                    // Override PROXY to DIRECT for DHCP ports (67=server, 68=client)
                    if (action == RULE_ACTION_PROXY && (dest_port == 67 || dest_port == 68))
                        action = RULE_ACTION_DIRECT;

                    // Private LAN DNS servers are unreachable from remote proxies and must go direct
                    // so DNS resolves locally and populates the DNS snoop cache for domain forwarding.
                    if (action == RULE_ACTION_PROXY && dest_port == 53 && is_private_lan_v4(dest_ip))
                        action = RULE_ACTION_DIRECT;

                    // only log if callback is set
                    // reuse pid from check_process_rule
                    // CLI use no log flag
                    if (g_connection_callback != NULL && pid > 0)
                    {
                        char process_name[MAX_PROCESS_NAME];

                        if (pid > 0 && get_process_name_from_pid(pid, process_name, sizeof(process_name)))
                        {
                            if (connection_log_wanted(pid, dest_ip, dest_port, src_port, TRUE, action))
                            {
                                char dest_ip_str[32];
                                format_ip_address(dest_ip, dest_ip_str, sizeof(dest_ip_str));

                                char proxy_info[128];
                                if (action == RULE_ACTION_PROXY)
                                {
                                    PROXY_CONFIG *pcfg = find_proxy_config(proxy_config_id);
                                    if (pcfg != NULL)
                                        snprintf(proxy_info, sizeof(proxy_info), "Proxy %s://%s:%d (UDP)",
                                            pcfg->type == PROXY_TYPE_HTTP ? "HTTP" : "SOCKS5",
                                            pcfg->host, pcfg->port);
                                    else
                                        snprintf(proxy_info, sizeof(proxy_info), "Proxy (UDP)");
                                }
                                else if (action == RULE_ACTION_DIRECT)
                                {
                                    snprintf(proxy_info, sizeof(proxy_info), "Direct (UDP)");
                                }
                                else if (action == RULE_ACTION_BLOCK)
                                {
                                    snprintf(proxy_info, sizeof(proxy_info), "Blocked (UDP)");
                                }

                                const char* display_name = extract_filename(process_name);
                                char dl[320];
                                g_connection_callback(display_name, pid, log_destination(dl, sizeof(dl), dest_ip_str, NULL, dest_ip), dest_port, proxy_info);

                                if (g_traffic_logging_enabled)
                                {
                                    add_logged_connection(pid, dest_ip, dest_port, action);
                                }
                            }
                        }
                    }

                    if (action == RULE_ACTION_BLOCK)
                    {
                        continue;
                    }

                    if (action == RULE_ACTION_PROXY)
                    {
                        add_connection(src_port, TRUE, src_ip, dest_ip, dest_port, proxy_config_id, pid, g_tl_rule_id);
                        if (!udp_hdr_insert(packet, &packet_len, ip_header, NULL, udp_header)) continue;

                        // redirect to UDP relay server at 127.0.0.1:34011
                        udp_header->DstPort = htons(g_local_udp_relay_port);

                        // check if source is localhost
                        BYTE src_first_octet = (ntohl(ip_header->SrcAddr) >> 24) & 0xFF;
                        BOOL src_is_loopback = (src_first_octet == 127);

                        if (src_is_loopback)
                        {
                            ip_header->DstAddr = htonl(INADDR_LOOPBACK);
                        }
                        else
                        {
                            UINT32 temp_addr = ip_header->DstAddr;
                            ip_header->DstAddr = ip_header->SrcAddr;
                            ip_header->SrcAddr = temp_addr;
                            addr.Outbound = FALSE;
                        }
                        // for loopback we need keep as outbound (127.x.x.x -> 127.0.0.1)

                    }
                    else
                    {
                        // DIRECT (or no matching rule): the packet is unmodified, so send it
                        // as-is. Recomputing checksums on an untouched packet is wasteful and
                        // can conflict with NIC checksum offload on some drivers (see #161).
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }
                }
            }
            else
            {
                if (udp_header->DstPort != htons(LOCAL_UDP_RELAY_PORT))
                {
                    // Snoop DNS responses to build the IP→hostname cache used by
                    // socks5_connect_domain() so that SOCKS5 proxies receive the
                    // original hostname instead of a bare IP (issue #138).
                    if (ntohs(udp_header->SrcPort) == 53)
                    {
                        const UINT8 *udp_payload = (const UINT8 *)udp_header + sizeof(WINDIVERT_UDPHDR);
                        int udp_payload_len = (int)(ntohs(udp_header->Length) - sizeof(WINDIVERT_UDPHDR));
                        if (udp_payload_len > 0)
                            snoop_dns_response(udp_payload, udp_payload_len);
                    }
                    // Unmodified packet no checksum needed
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

            }

            // Modified UDP packet calculate checksums
            WinDivertHelperCalcChecksums(packet, packet_len, &addr, 0);
            WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
            continue;
        }        // TCP packets only from here
        if (tcp_header == NULL)
            continue;

        if (addr.Outbound)
        {
            // per port decision fast-path.
            // Once check_process_rule() has run for a source port and decided DIRECT,
            // every subsequent packet from that port takes this branch one bitmap
            // read 5 cycle + WinDivertSend, with zero kernel calls
            // FIN/RST clears the cache entry so port can be reused safely
            // Part of this taken from Cluade to fix windivert packet error
            {
                UINT16 sp = ntohs(tcp_header->SrcPort);

                // Traffic to the proxy server itself (the relay's upstream sockets or local proxy port): never touch.
                if (sp != g_local_relay_port &&
                    (is_proxy_server_endpoint_v4(ip_header->DstAddr, ntohs(tcp_header->DstPort), addr.Loopback != 0) ||
                     (addr.Loopback != 0 && is_proxy_server_endpoint_v4(ip_header->SrcAddr, sp, TRUE))))
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                // A fresh SYN starts a new connection that may be reusing an ephemeral
                // port whose previous owner has closed. Evict any PID cached for this
                // port so the rule decision is re-derived against the correct current
                // process instead of a stale one (prevents wrong-app rule matching for
                // up to PID_CACHE_TTL_MS after a port is recycled).
                if (tcp_header->Syn && !tcp_header->Ack)
                {
                    remove_cached_pid(ip_header->SrcAddr, sp, FALSE);
                    reset_stale_tcp_state(sp, FALSE);
                }

                if (port_is_decided(sp))
                {
                    // A FIN/RST on a DIRECT flow ends that decision: clear it and send the packet
                    // untouched. (Clearing first and then testing "is it direct?" used to fall through
                    // to a fresh rule lookup that cached DIRECT again, so teardown never evicted anything.)
                    BOOL was_direct = port_is_direct(sp);
                    if (tcp_header->Fin || tcp_header->Rst)
                        port_clear(sp);
                    if (was_direct)
                    {
                        WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                        continue;
                    }
                    // For PROXY/BLOCK decisions the connection was already added on the
                    // first packet; subsequent packets are handled by is_connection_tracked
                    // below so just fall through.
                }
            }

            if (tcp_header->SrcPort == htons(g_local_relay_port))
            {
                UINT16 dst_port = ntohs(tcp_header->DstPort);
                UINT32 orig_dest_ip;
                UINT16 orig_dest_port;

                if (get_connection(dst_port, FALSE, &orig_dest_ip, &orig_dest_port))
                    tcp_header->SrcPort = htons(orig_dest_port);

                BYTE src_first = (ntohl(ip_header->SrcAddr) >> 24) & 0xFF;
                BYTE dst_first = (ntohl(ip_header->DstAddr) >> 24) & 0xFF;
                BOOL is_loopback = (src_first == 127 && dst_first == 127);

                if (!is_loopback)
                {
                    UINT32 temp_addr = ip_header->DstAddr;
                    ip_header->DstAddr = ip_header->SrcAddr;
                    ip_header->SrcAddr = temp_addr;
                    addr.Outbound = FALSE;
                }

                if (tcp_header->Rst)
                    remove_connection(dst_port, FALSE, FALSE);
                else if (tcp_header->Fin)
                    connection_fin(dst_port, FALSE, 2);
            }
            else if (is_connection_tracked(ntohs(tcp_header->SrcPort), FALSE, FALSE))
            {
                UINT16 src_port = ntohs(tcp_header->SrcPort);

                if (tcp_header->Rst)
                {
                    remove_connection(src_port, FALSE, FALSE);
                    port_clear(src_port);
                }
                else if (tcp_header->Fin)
                    connection_fin(src_port, FALSE, 1);

                tcp_header->DstPort = htons(g_local_relay_port);

                BYTE src_first = (ntohl(ip_header->SrcAddr) >> 24) & 0xFF;
                BYTE dst_first = (ntohl(ip_header->DstAddr) >> 24) & 0xFF;
                BOOL is_loopback = (src_first == 127 && dst_first == 127);

                if (!is_loopback)
                {
                    UINT32 temp_addr = ip_header->DstAddr;
                    ip_header->DstAddr = ip_header->SrcAddr;
                    ip_header->SrcAddr = temp_addr;
                    addr.Outbound = FALSE;
                }

            }
            else
            {
                UINT16 src_port = ntohs(tcp_header->SrcPort);
                UINT32 src_ip = ip_header->SrcAddr;
                UINT32 orig_dest_ip = ip_header->DstAddr;
                UINT16 orig_dest_port = ntohs(tcp_header->DstPort);

                // Teardown of a flow we are not tracking: a connection cannot start with FIN/RST, so
                // there is nothing to decide - and the owner is usually already gone, which made this
                // an expensive lookup that also re-cached a stale DIRECT verdict for the port.
                if (tcp_header->Fin || tcp_header->Rst)
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                // avoid rule pocess and packet process if no rules
                if (!g_has_active_rules && g_connection_callback == NULL)
                {
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }

                RuleAction action;
                DWORD pid = 0;
                UINT32 proxy_config_id = 0;

                action = check_process_rule(src_ip, src_port, orig_dest_ip, orig_dest_port, FALSE, &pid, &proxy_config_id);

                BYTE orig_dest_first_octet = (orig_dest_ip >> 0) & 0xFF;
                if (action == RULE_ACTION_PROXY && !g_tl_rule_localhost && orig_dest_first_octet == 127)
                    action = RULE_ACTION_DIRECT;

                // Override PROXY to DIRECT for criticl ips
                if (action == RULE_ACTION_PROXY && is_broadcast_or_multicast(orig_dest_ip))
                    action = RULE_ACTION_DIRECT;

                // only new TCP/SYN inital fist packet
                if (g_connection_callback != NULL && tcp_header->Syn && !tcp_header->Ack && pid > 0)
                {
                    char process_name[MAX_PROCESS_NAME];
                    if (pid > 0 && get_process_name_from_pid(pid, process_name, sizeof(process_name)))
                    {
                        if (connection_log_wanted(pid, orig_dest_ip, orig_dest_port, src_port, FALSE, action))
                        {
                            char dest_ip_str[32];
                            snprintf(dest_ip_str, sizeof(dest_ip_str), "%d.%d.%d.%d",
                                (orig_dest_ip >> 0) & 0xFF, (orig_dest_ip >> 8) & 0xFF,
                                (orig_dest_ip >> 16) & 0xFF, (orig_dest_ip >> 24) & 0xFF);

                            char proxy_info[128];
                            if (action == RULE_ACTION_PROXY)
                            {
                                PROXY_CONFIG *pcfg = find_proxy_config(proxy_config_id);
                                if (pcfg != NULL)
                                    { char d[112]; proxy_describe(pcfg, d, sizeof(d)); snprintf(proxy_info, sizeof(proxy_info), "Proxy %s", d); }
                                else
                                    snprintf(proxy_info, sizeof(proxy_info), "Proxy");
                            }
                            else if (action == RULE_ACTION_DIRECT)
                            {
                                snprintf(proxy_info, sizeof(proxy_info), "Direct");
                            }
                            else if (action == RULE_ACTION_BLOCK)
                            {
                                snprintf(proxy_info, sizeof(proxy_info), "Blocked");
                            }

                            const char* display_name = extract_filename(process_name);
                            char dl[320];
                            g_connection_callback(display_name, pid, log_destination(dl, sizeof(dl), dest_ip_str, NULL, orig_dest_ip), orig_dest_port, proxy_info);

                            if (g_traffic_logging_enabled)
                            {
                                add_logged_connection(pid, orig_dest_ip, orig_dest_port, action);
                            }
                        }
                    }
                }

                if (action == RULE_ACTION_DIRECT)
                {
                    // Cache this decision so all subsequent packets from this port
                    // fast-path at the top of the outbound branch (zero kernel calls).
                    port_set_direct(src_port);
                    // Unmodified packet no checksum needed
                    WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                    continue;
                }
                else if (action == RULE_ACTION_BLOCK)
                {
                    port_set_decided(src_port);  // mark decided (not direct) so we don't re-run rule check
                    // Drop the packet - don't send it anywhere
                    continue;
                }
                else if (action == RULE_ACTION_PROXY)
            {
                add_connection(src_port, FALSE, src_ip, orig_dest_ip, orig_dest_port, proxy_config_id, pid, g_tl_rule_id);
                // Mark this port as decided (not direct) so subsequent packets from
                // the same source port skip the rule check.  The is_connection_tracked
                // branch above handles the actual per-packet redirect.
                port_set_decided(src_port);

                tcp_header->DstPort = htons(g_local_relay_port);

                // check if this is localhost -> localhost traffic
                BYTE src_first_octet = (ntohl(ip_header->SrcAddr) >> 24) & 0xFF;
                BYTE dst_first_octet = (ntohl(ip_header->DstAddr) >> 24) & 0xFF;
                BOOL is_loopback_to_loopback = (src_first_octet == 127 && dst_first_octet == 127);

                if (is_loopback_to_loopback)
                {
                    // for localhost -> localhost just change port, keep as outbound
                    // dont swap IPs Windows loopback routing needs both to stay 127.x.x.x
                    log_message("[PACKET] Loopback redirect: 127.x.x.x:%d -> 127.x.x.x:%d (relay port %d)",
                        ntohs(tcp_header->SrcPort), orig_dest_port, g_local_relay_port);
                    // addr.Outbound stays TRUE
                }
                else
                {
                    // for normal traffic: swap IPs and mark as inbound (standard relay behavior)
                    UINT32 temp_addr = ip_header->DstAddr;
                    ip_header->DstAddr = ip_header->SrcAddr;
                    ip_header->SrcAddr = temp_addr;
                    addr.Outbound = FALSE;
                }
                }
            }
        }
        else
        {
            if (tcp_header->DstPort != htons(g_local_relay_port))
            {
                // Unmodified return packet no checksum needed
                WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr);
                continue;
            }
        }

        // Modified TCP packet calculate checksums
        WinDivertHelperCalcChecksums(packet, packet_len, &addr, 0);
        if (!WinDivertSend(windivert_handle, packet, packet_len, NULL, &addr))
        {
            log_message("Failed to send packet (%lu)", GetLastError());
        }
    }

    return 0;
}

// Main on/off switch. FALSE pauses ProxyBridge without stopping the capture driver: every NEW connection is
// sent directly, and no rule (proxy or block) applies. Connections that are already being proxied keep working
// until they end. TRUE (the default) applies the rules again.
// "Log every connection": FALSE (default) shows a connection once per (process, destination, port, action);
// TRUE logs every new TCP connection and every new UDP flow.
// Copies at most `cap`-1 bytes of a UTF-8 string, never cutting a multi-byte character in half.
static void copy_utf8(char *dst, size_t cap, const char *src)
{
    size_t n = strnlen(src, cap - 1);
    if (src[n] != '\0')                                           // cut: step back to the start of the character
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

PROXYBRIDGE_API UINT32 ProxyBridge_GetFlows(PB_FLOW *out, UINT32 max)
{
    if (out == NULL || max == 0) return 0;
    if (max > PB_FLOWS_MAX) max = PB_FLOWS_MAX;
    UINT32 n = relay_flows_snapshot(out, max);
    if (n < max) n += udp_flows_snapshot(out + n, max - n);

    // Names and hosts are looked up here, after every engine lock was released. Process names come from a small
    // cache (10 s): resolving one means opening the process (or, for a protected / already exited one, walking the
    // whole process list), which is pointless to repeat every second for a connection that lives for minutes.
    static struct { DWORD pid; ULONGLONG tick; char name[40]; } cache[64];
    static volatile LONG cache_busy = 0;
    ULONGLONG now = GetTickCount64();
    BOOL have_cache = InterlockedCompareExchange(&cache_busy, 1, 0) == 0;      // a second caller simply skips the cache
    for (UINT32 i = 0; i < n; i++)
    {
        PB_FLOW *f = &out[i];
        int slot = (int)(f->pid % 64);
        if (have_cache && cache[slot].pid == f->pid && cache[slot].tick != 0 && now - cache[slot].tick < 10000)
            copy_utf8(f->name, sizeof(f->name), cache[slot].name);
        else
        {
            char full[MAX_PROCESS_NAME], nm[40];
            nm[0] = '\0';
            if (f->pid != 0 && get_process_name_from_pid(f->pid, full, sizeof(full)))
                copy_utf8(nm, sizeof(nm), extract_filename(full));
            copy_utf8(f->name, sizeof(f->name), nm);
            if (have_cache) { cache[slot].pid = f->pid; cache[slot].tick = now; memcpy(cache[slot].name, nm, sizeof(nm)); }
        }

        char dom[256]; dom[0] = '\0';
        BOOL have = f->is_ipv6 ? dns_cache_lookup_v6(f->dest, dom, sizeof(dom)) : dns_cache_lookup(*(UINT32 *)f->dest, dom, sizeof(dom));
        if (have && dom[0] != '\0' && strlen(dom) < sizeof(f->host)) { strcpy_s(f->host, sizeof(f->host), dom); continue; }
        if (f->is_ipv6) { struct in6_addr a6; memcpy(&a6, f->dest, 16); if (!inet_ntop(AF_INET6, &a6, f->host, sizeof(f->host))) f->host[0] = '\0'; }
        else format_ip_address(*(UINT32 *)f->dest, f->host, sizeof(f->host));
    }
    if (have_cache) InterlockedExchange(&cache_busy, 0);
    return n;
}

PROXYBRIDGE_API void ProxyBridge_SetLogEveryConnection(BOOL enable)
{
    g_log_every_connection = enable ? TRUE : FALSE;
    clear_logged_connections();
}

PROXYBRIDGE_API void ProxyBridge_SetEnabled(BOOL enable)
{
    BOOL was = g_proxy_enabled;
    g_proxy_enabled = enable ? TRUE : FALSE;
    if (was != g_proxy_enabled)
    {
        policy_bump_generation();
        log_message(enable ? "ProxyBridge enabled: rules apply to new connections"
                           : "ProxyBridge paused: new connections go direct (connections already proxied continue)");
    }
}

PROXYBRIDGE_API void ProxyBridge_SetLogCallback(LogCallback callback)
{
    g_log_callback = callback;
}

PROXYBRIDGE_API void ProxyBridge_SetConnectionCallback(ConnectionCallback callback)
{
    g_connection_callback = callback;
}

PROXYBRIDGE_API void ProxyBridge_SetTrafficLoggingEnabled(BOOL enable)
{
    g_traffic_logging_enabled = enable;
    if (!enable)
    {
        clear_logged_connections();
    }
}

PROXYBRIDGE_API void ProxyBridge_ClearConnectionLogs(void)
{
    clear_logged_connections();
    log_message("Connection logs cleared");
}

// Dedicated cleanup thread - runs independently without blocking packet processing
DWORD WINAPI cleanup_worker(LPVOID arg)
{
    while (running)
    {
        // 30 seconds, but in short slices: ProxyBridge_Stop() only waits briefly for this thread, and a
        // thread still sleeping inside the DLL when it is unloaded would crash the host process.
        for (int i = 0; i < 300 && running; i++) Sleep(100);
        if (running)
        {
            cleanup_stale_connections();
            cleanup_stale_pid_cache();
            cleanup_stale_dns_cache();
        }
    }
    return 0;
}


// Windows Firewall rule for the relay.
//
// Redirected connections reach the relay as *inbound* traffic on whichever interface the app used.
// Windows only prompts to allow an app on the Private profile by default, so on an adapter that is
// classified Public (VPN tunnels such as WireGuard/OpenVPN nearly always are) the firewall dropped
// the redirected SYN: the Connections log looked normal, but the app timed out and the proxy never
// saw it. Add an inbound allow rule for this executable on all profiles (the relay now verifies the
// peer address, so this does not open it up to other hosts). Needs elevation; best effort.
static DWORD fw_run(const wchar_t *args, DWORD wait_ms)
{
    wchar_t cmd[1400];
    _snwprintf_s(cmd, 1400, _TRUNCATE, L"netsh.exe advfirewall firewall %s", args);
    STARTUPINFOW si; ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi; ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return (DWORD)-1;
    DWORD code = (DWORD)-1;
    ULONGLONG deadline = GetTickCount64() + wait_ms;
    for (;;)
    {
        DWORD wr = WaitForSingleObject(pi.hProcess, 100);
        if (wr == WAIT_OBJECT_0)
        {
            GetExitCodeProcess(pi.hProcess, &code);
            break;
        }
        if (!running || GetTickCount64() >= deadline)
            break;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code;
}

static HANDLE g_fw_thread = NULL;

static const char *engine_state_name(PB_ENGINE_STATE s)
{
    switch (s)
    {
        case PB_ENGINE_STOPPED:     return "STOPPED";
        case PB_ENGINE_STARTING:    return "STARTING";
        case PB_ENGINE_RUNNING:     return "RUNNING";
        case PB_ENGINE_STOPPING:    return "STOPPING";
        case PB_ENGINE_STOP_FAILED: return "STOP_FAILED";
        default:                    return "UNKNOWN";
    }
}

static void engine_set_state(PB_ENGINE_STATE next)
{
    PB_ENGINE_STATE prev = (PB_ENGINE_STATE)InterlockedExchange(&g_engine_state, (LONG)next);
    if (prev != next)
        log_message("[LIFECYCLE] Engine state: %s -> %s", engine_state_name(prev), engine_state_name(next));
}

PB_ENGINE_STATE pb_engine_get_state(void)
{
    return (PB_ENGINE_STATE)InterlockedCompareExchange(&g_engine_state, 0, 0);
}

PROXYBRIDGE_API int ProxyBridge_GetEngineState(void)
{
    return (int)pb_engine_get_state();
}

static BOOL wait_and_close_thread(HANDLE *slot, const char *name, DWORD wait_ms)
{
    if (*slot == NULL)
        return TRUE;
    DWORD wr = WaitForSingleObject(*slot, wait_ms);
    if (wr == WAIT_OBJECT_0)
    {
        CloseHandle(*slot);
        *slot = NULL;
        return TRUE;
    }
    log_message("[LIFECYCLE] Stop: %s did not exit within %lu ms (wait=%lu, err=%lu); keeping handle for retry",
                name, (unsigned long)wait_ms, (unsigned long)wr, (unsigned long)GetLastError());
    return FALSE;
}

static BOOL engine_stop_locked(BOOL from_rollback)
{
    engine_set_state(PB_ENGINE_STOPPING);
    running = FALSE;
    udp_relay_wake();

    // Non-blocking shutdown signals first so capture/socket threads unblock promptly.
    sockmap_shutdown();
    if (windivert_handle != INVALID_HANDLE_VALUE)
        WinDivertShutdown(windivert_handle, WINDIVERT_SHUTDOWN_BOTH);

    BOOL all_stopped = TRUE;

    if (!sockmap_stop())
        all_stopped = FALSE;

    BOOL all_pkt_stopped = TRUE;
    for (int i = 0; i < NUM_PACKET_THREADS; i++)
    {
        char tname[32];
        snprintf(tname, sizeof(tname), "packet_thread[%d]", i);
        if (!wait_and_close_thread(&packet_thread[i], tname, g_pb_stop_thread_wait_ms))
        {
            all_pkt_stopped = FALSE;
            all_stopped = FALSE;
        }
    }

    // Only close windivert_handle after every packet thread has exited so WinDivertRecv cannot race a closed handle.
    if (all_pkt_stopped && windivert_handle != INVALID_HANDLE_VALUE)
    {
        WinDivertClose(windivert_handle);
        windivert_handle = INVALID_HANDLE_VALUE;
    }

    if (!wait_and_close_thread(&proxy_thread, "proxy_thread", g_pb_stop_thread_wait_ms))
        all_stopped = FALSE;

    if (!wait_and_close_thread(&cleanup_thread, "cleanup_thread", g_pb_stop_thread_wait_ms))
        all_stopped = FALSE;

    if (!wait_and_close_thread(&udp_relay_thread, "udp_relay_thread", g_pb_stop_thread_wait_ms))
        all_stopped = FALSE;

    if (!wait_and_close_thread(&g_fw_thread, "fw_ensure_thread", g_pb_stop_fw_wait_ms))
        all_stopped = FALSE;

    // Wait for in-flight TCP connection handshake threads.
    ULONGLONG h_deadline = GetTickCount64() + g_pb_stop_handler_wait_ms;
    while (g_handler_threads > 0 && GetTickCount64() < h_deadline)
        Sleep(25);
    if (g_handler_threads > 0)
    {
        log_message("[LIFECYCLE] Stop: %ld connection_handler thread(s) still running after %lu ms",
                    (long)g_handler_threads, (unsigned long)g_pb_stop_handler_wait_ms);
        all_stopped = FALSE;
    }

    // Abort and drain IOCP relays; relay_pool_stop() preserves handles and IOCP if anything is still active.
    if (!relay_pool_stop())
        all_stopped = FALSE;

    if (!all_stopped)
    {
        engine_set_state(PB_ENGINE_STOP_FAILED);
        log_message("[LIFECYCLE] %s incomplete; shared state retained for live workers. Call ProxyBridge_Stop() again to retry.",
                    from_rollback ? "Start rollback" : "Stop");
        return FALSE;
    }

    // All worker, handler, relay, and firewall threads have exited: safe to release shared state.
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < CONNECTION_HASH_SIZE; i++)
    {
        while (connection_hash_table[i] != NULL)
        {
            CONNECTION_INFO *to_free = connection_hash_table[i];
            connection_hash_table[i] = connection_hash_table[i]->next;
            free(to_free);
        }
    }
    ReleaseSRWLockExclusive(&lock);

    clear_logged_connections();
    clear_pid_cache();

    free(g_pidtbl_buf);
    g_pidtbl_buf = NULL;
    g_pidtbl_cap = 0;

    memset((void*)port_decided_bitmap, 0, sizeof(port_decided_bitmap));
    memset((void*)port_direct_bitmap,  0, sizeof(port_direct_bitmap));
    udp_direct_reset();

    engine_set_state(PB_ENGINE_STOPPED);
    if (!from_rollback)
        log_message("ProxyBridge stopped");
    return TRUE;
}

void pb_lifecycle_test_set_running(HANDLE pkt0, HANDLE prx, HANDLE cln, HANDLE udp, HANDLE fw)
{
    AcquireSRWLockExclusive(&g_lifecycle_lock);
    packet_thread[0] = pkt0;
    proxy_thread     = prx;
    cleanup_thread   = cln;
    udp_relay_thread = udp;
    g_fw_thread      = fw;
    running          = TRUE;
    engine_set_state(PB_ENGINE_RUNNING);
    ReleaseSRWLockExclusive(&g_lifecycle_lock);
}

BOOL pb_lifecycle_test_has_live_handles(void)
{
    AcquireSRWLockShared(&g_lifecycle_lock);
    BOOL any = (proxy_thread != NULL || cleanup_thread != NULL || udp_relay_thread != NULL ||
                g_fw_thread != NULL || windivert_handle != INVALID_HANDLE_VALUE);
    for (int i = 0; i < NUM_PACKET_THREADS; i++)
        if (packet_thread[i] != NULL) any = TRUE;
    ReleaseSRWLockShared(&g_lifecycle_lock);
    return any;
}

static DWORD WINAPI fw_ensure_thread(LPVOID arg)
{
    (void)arg;
    BOOL elevated = FALSE; HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
    {
        TOKEN_ELEVATION te; DWORD n = 0;
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &n)) elevated = te.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    if (!elevated) return 0;

    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;

    // One rule per executable path; the name carries a hash of the (lower-cased) path.
    unsigned h = 2166136261u;
    for (const wchar_t *p = exe; *p; p++) { wchar_t c = *p; if (c >= L'A' && c <= L'Z') c += 32; h = (h ^ (unsigned)c) * 16777619u; }
    wchar_t name[96];
    _snwprintf_s(name, 96, _TRUNCATE, L"ProxyBridge relay %08x", h);

    wchar_t args[1300];
    _snwprintf_s(args, 1300, _TRUNCATE, L"show rule name=\"%s\"", name);
    if (fw_run(args, 8000) == 0) return 0;             // exit code 0 = the rule already exists

    _snwprintf_s(args, 1300, _TRUNCATE,
        L"add rule name=\"%s\" dir=in action=allow program=\"%s\" enable=yes profile=any "
        L"description=\"Lets ProxyBridge's local relay receive redirected connections on every network profile (VPN adapters are Public).\"",
        name, exe);
    if (fw_run(args, 15000) == 0)
        log_message("Windows Firewall: added an inbound allow rule for %ls on all network profiles "
                    "(needed for VPN and Public networks)", exe);
    else
        log_message("Windows Firewall: could not add the inbound rule for the relay. If proxying stops working on a "
                    "VPN or Public network, allow %ls through the firewall for all profiles.", exe);
    return 0;
}

PROXYBRIDGE_API BOOL ProxyBridge_Start(void)
{
    char filter[FILTER_BUFFER_SIZE];
    INT16 priority = 123;

    AcquireSRWLockExclusive(&g_lifecycle_lock);

    PB_ENGINE_STATE st = pb_engine_get_state();
    if (st != PB_ENGINE_STOPPED)
    {
        log_message("[LIFECYCLE] Start refused: engine state is %s (must be STOPPED)", engine_state_name(st));
        ReleaseSRWLockExclusive(&g_lifecycle_lock);
        return FALSE;
    }

    engine_set_state(PB_ENGINE_STARTING);
    refresh_local_addrs_if_needed(TRUE);
    dns_cache_init();
    udp_direct_reset();

    // If domain rules were configured before start, flush the OS DNS cache so the very
    // first connections re-resolve on the wire and populate our IP->hostname snoop cache.
    if (g_has_domain_rules)
        flush_dns_resolver_cache();

    running = TRUE;

    relay_pool_start();   // optional: connections fall back to blocking relay threads without it

    g_fw_thread = CreateThread(NULL, 0, fw_ensure_thread, NULL, 0, NULL);

    proxy_thread = CreateThread(NULL, 1, local_proxy_server, NULL, 0, NULL);
    if (proxy_thread == NULL)
    {
        DWORD err = GetLastError();
        log_message("[LIFECYCLE] Start failed: CreateThread(local_proxy_server) err=%lu", (unsigned long)err);
        engine_stop_locked(TRUE);
        ReleaseSRWLockExclusive(&g_lifecycle_lock);
        SetLastError(err);
        return FALSE;
    }

    // Start cleanup thread to avoid blocking packet processing
    cleanup_thread = CreateThread(NULL, 1, cleanup_worker, NULL, 0, NULL);
    if (cleanup_thread == NULL)
    {
        DWORD err = GetLastError();
        log_message("[LIFECYCLE] Start failed: CreateThread(cleanup_worker) err=%lu", (unsigned long)err);
        engine_stop_locked(TRUE);
        ReleaseSRWLockExclusive(&g_lifecycle_lock);
        SetLastError(err);
        return FALSE;
    }

    if (any_socks5_config())
    {
        udp_relay_thread = CreateThread(NULL, 1, udp_relay_server, NULL, 0, NULL);
        if (udp_relay_thread == NULL)
        {
            DWORD err = GetLastError();
            log_message("[LIFECYCLE] Start failed: CreateThread(udp_relay_server) err=%lu", (unsigned long)err);
            engine_stop_locked(TRUE);
            ReleaseSRWLockExclusive(&g_lifecycle_lock);
            SetLastError(err);
            return FALSE;
        }
    }

    Sleep(500);

    // "not impostor" ensures WinDivert never re-captures packets it already injected.
    // Without this, each WinDivertSend re-enters the capture queue, creating
    // re-injection loops that delay delivery by seconds and cause DTLS handshake
    // failures.  With "not impostor", injected packets bypass the driver entirely
    // and flow directly to the OS - zero extra hops, no loops.
    // DHCP is deliberately excluded at the filter level so those packets never enter
    // ProxyBridge at all. DHCP is link-local broadcast (0.0.0.0 -> 255.255.255.255) and
    // #161  DHCPv4: client 68 / server 67     DHCPv6: client 546 / server 547
    snprintf(filter, sizeof(filter),
        "not impostor and ("
        "(tcp and (outbound or loopback or (tcp.DstPort == %d or tcp.SrcPort == %d))) or "
        "(udp and (outbound or loopback or (udp.DstPort == %d or udp.SrcPort == %d)) and "
            "udp.SrcPort != 67 and udp.DstPort != 67 and udp.SrcPort != 68 and udp.DstPort != 68) or "
        "(udp and not outbound and udp.SrcPort == 53) or "
        "(ipv6 and udp and not outbound and udp.SrcPort == 53) or "
        "(ipv6 and tcp and (outbound or loopback or (tcp.DstPort == %d or tcp.SrcPort == %d))) or "
        "(ipv6 and udp and (outbound or loopback or (udp.DstPort == %d or udp.SrcPort == %d)) and "
            "udp.SrcPort != 546 and udp.DstPort != 546 and udp.SrcPort != 547 and udp.DstPort != 547))",
        g_local_relay_port, g_local_relay_port, g_local_udp_relay_port, g_local_udp_relay_port,
        g_local_relay_port, g_local_relay_port, g_local_udp_relay_port, g_local_udp_relay_port);

    // Note: Added 'loopback' to filter to capture localhost (127.x.x.x) traffic
    // This enables proxying local connections for MITM scenarios
    windivert_handle = WinDivertOpen(filter, WINDIVERT_LAYER_NETWORK, priority, 0);
    if (windivert_handle == INVALID_HANDLE_VALUE)
    {
        DWORD wd_err = GetLastError();
        switch (wd_err)
        {
            case 2:    // ERROR_FILE_NOT_FOUND
                log_message("Failed to open WinDivert (%lu): WinDivert64.sys not found - it may have been quarantined or deleted by antivirus. Whitelist WinDivert64.sys and ProxyBridgeCore.dll in your AV and reinstall.", wd_err);
                break;
            case 5:    // ERROR_ACCESS_DENIED
                log_message("Failed to open WinDivert (%lu): Access denied - make sure ProxyBridge is running as Administrator.", wd_err);
                break;
            case 577:  // ERROR_INVALID_IMAGE_HASH - driver signature check failed
                log_message("Failed to open WinDivert (%lu): Driver signature verification failed - WinDivert64.sys may have been modified or blocked by security software. Reinstall ProxyBridge.", wd_err);
                break;
            case 1058: // ERROR_SERVICE_DISABLED
                log_message("Failed to open WinDivert (%lu): A stale WinDivert driver entry from a previous install is marked disabled. Reinstall ProxyBridge to fix it, or manually delete the registry key: HKLM\\SYSTEM\\CurrentControlSet\\Services\\WinDivert", wd_err);
                break;
            case 1275: // ERROR_DRIVER_BLOCKED
                log_message("Failed to open WinDivert (%lu): WinDivert64.sys is blocked by Windows security policy or antivirus (BYOVD protection). Whitelist WinDivert64.sys in your security software.", wd_err);
                break;
            default:
                log_message("Failed to open WinDivert (%lu): Ensure ProxyBridge is installed correctly and running as Administrator.", wd_err);
                break;
        }
        engine_stop_locked(TRUE);
        ReleaseSRWLockExclusive(&g_lifecycle_lock);
        SetLastError(wd_err);
        return FALSE;
    }

    // Socket-layer events give the owner PID of each new connection without a table scan.
    // Optional: if it cannot be opened the lookups fall back to the table.
    sockmap_start();

    WinDivertSetParam(windivert_handle, WINDIVERT_PARAM_QUEUE_LENGTH, 16384);
    WinDivertSetParam(windivert_handle, WINDIVERT_PARAM_QUEUE_TIME, 2000);
    WinDivertSetParam(windivert_handle, WINDIVERT_PARAM_QUEUE_SIZE, 33553920);

    for (int i = 0; i < NUM_PACKET_THREADS; i++)
    {
        packet_thread[i] = CreateThread(NULL, 0, packet_processor, NULL, 0, NULL);
        if (packet_thread[i] == NULL)
        {
            DWORD err = GetLastError();
            log_message("[LIFECYCLE] Start failed: CreateThread(packet_processor[%d]) err=%lu", i, (unsigned long)err);
            engine_stop_locked(TRUE);
            ReleaseSRWLockExclusive(&g_lifecycle_lock);
            SetLastError(err);
            return FALSE;
        }
    }

    update_has_active_rules();
    engine_set_state(PB_ENGINE_RUNNING);

    log_message("ProxyBridge started");
    log_message("Local relay: localhost:%d", g_local_relay_port);
    for (int i = 0; i < g_proxy_config_count; i++)
    {
        PROXY_CONFIG *cfg = &g_proxy_configs[i];
        char d[300]; proxy_describe(cfg, d, sizeof(d));
        log_message("Proxy config ID %u: %s", cfg->config_id, d);
    }
    if (g_proxy_config_count == 0)
        log_message("Warning: No proxy configs configured");

    int rule_count = 0;
    PROCESS_RULE *rule = rules_list;
    while (rule != NULL)
    {
        const char *action_str = (rule->action == RULE_ACTION_PROXY) ? "PROXY" :
                                 (rule->action == RULE_ACTION_BLOCK) ? "BLOCK" : "DIRECT";
        log_message("Rule: %s -> %s", rule->process_name, action_str);
        rule_count++;
        rule = rule->next;
    }
    if (rule_count == 0)
        log_message("No rules configured - all traffic will be direct");

    ReleaseSRWLockExclusive(&g_lifecycle_lock);
    return TRUE;
}

PROXYBRIDGE_API BOOL ProxyBridge_ApplicationRunning(void)
{
    if (pb_engine_get_state() != PB_ENGINE_RUNNING)
        return FALSE;
    DWORD status;
    if (!running || windivert_handle == INVALID_HANDLE_VALUE || proxy_thread == NULL ||
        !GetExitCodeThread(proxy_thread, &status) || status != STILL_ACTIVE) return FALSE;
    for (int i = 0; i < NUM_PACKET_THREADS; i++)
        if (packet_thread[i] != NULL && GetExitCodeThread(packet_thread[i], &status) && status == STILL_ACTIVE)
            return TRUE;
    return FALSE;
}

PROXYBRIDGE_API BOOL ProxyBridge_Stop(void)
{
    AcquireSRWLockExclusive(&g_lifecycle_lock);
    PB_ENGINE_STATE st = pb_engine_get_state();
    if (st == PB_ENGINE_STOPPED)
    {
        ReleaseSRWLockExclusive(&g_lifecycle_lock);
        return FALSE;
    }
    if (st == PB_ENGINE_STOP_FAILED)
        log_message("[LIFECYCLE] Retrying stop cleanup from STOP_FAILED");
    BOOL ok = engine_stop_locked(FALSE);
    ReleaseSRWLockExclusive(&g_lifecycle_lock);
    return ok;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved)
{
    (void)hinstDLL;
    switch (fdwReason)
    {
        case DLL_PROCESS_ATTACH:
        {
            // Store the PID of the process that loaded this DLL
            g_current_process_id = GetCurrentProcessId();
            // Initialize Winsock here so that resolve_hostname() / getaddrinfo()
            // work correctly when AddProxyConfig is called before any thread
            WSADATA wsa;
            WSAStartup(MAKEWORD(2, 2), &wsa);
            break;
        }
        case DLL_PROCESS_DETACH:
        {
            if (lpReserved != NULL)
            {
                // Process termination: OS reclaims all threads, sockets, and memory.
                // Never wait on worker threads or locks under the Windows Loader Lock.
                break;
            }
            // Explicit FreeLibrary(): caller must have stopped the engine until ProxyBridge_Stop() returned TRUE.
            // Never call ProxyBridge_Stop() or wait on worker threads inside DllMain (deadlocks under Loader Lock).
            if (pb_engine_get_state() == PB_ENGINE_STOPPED)
            {
                AcquireSRWLockExclusive(&g_rules_lock);
                while (rules_list != NULL)
                {
                    PROCESS_RULE *to_free = rules_list;
                    rules_list = rules_list->next;

                    if (to_free->target_hosts != NULL)
                        free(to_free->target_hosts);
                    if (to_free->target_ports != NULL)
                        free(to_free->target_ports);
                    if (to_free->target_domains != NULL)
                        free(to_free->target_domains);

                    free(to_free);
                }
                ReleaseSRWLockExclusive(&g_rules_lock);
                WSACleanup();
            }
            else
            {
                // Best-effort non-blocking signal only; do not free state that live threads may still reference.
                running = FALSE;
                log_message("[LIFECYCLE] WARNING: ProxyBridgeCore.dll unloaded while engine state is %s (explicit ProxyBridge_Stop() must succeed before FreeLibrary)",
                            engine_state_name(pb_engine_get_state()));
            }
            break;
        }
    }
    return TRUE;
}

