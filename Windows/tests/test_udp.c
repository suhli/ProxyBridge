// test_udp.c - the UDP relay (src\pb_udp.c, issue #182), no driver needed:
//   - the SOCKS5 UDP header that WinDivert puts into / takes out of a redirected datagram (IPv4, IPv4 with options, IPv6)
//   - the relay against a fake full-cone SOCKS5 proxy on loopback: every app socket gets its own association, replies
//     from any peer reach it with the peer's address, two sockets to one server get their own replies, a socket that
//     arrives with no spare ready rides the shared association, only the proxy may speak for a peer, editing the proxy
//     ends its associations
#include "pb_internal.h"
#include "pbtest.h"

/* ---- header helpers ---- */

static UINT8 pkt[MAXBUF];

static void test_headers(void)
{
    /* IPv4 with a 4-byte option, so the UDP header is not at offset 20 */
    memset(pkt, 0, sizeof pkt);
    PWINDIVERT_IPHDR ip = (PWINDIVERT_IPHDR)pkt;
    ip->HdrLength = 6; ip->Version = 4;
    ip->SrcAddr = inet_addr("192.168.1.10"); ip->DstAddr = inet_addr("1.2.3.4");
    PWINDIVERT_UDPHDR u = (PWINDIVERT_UDPHDR)(pkt + 24);
    u->SrcPort = htons(50000); u->DstPort = htons(3478); u->Length = htons(8 + 3);
    memcpy(pkt + 32, "abc", 3);
    UINT len = 35; ip->Length = htons((UINT16)len);

    CHECK(udp_hdr_insert(pkt, &len, ip, NULL, u) && len == 45 && ntohs(ip->Length) == 45 && ntohs(u->Length) == 21);
    UINT8 want4[10] = { 0, 0, 0, 1, 1, 2, 3, 4, 0x0D, 0x96 };   /* 1.2.3.4:3478 */
    CHECK(memcmp(pkt + 32, want4, 10) == 0 && memcmp(pkt + 42, "abc", 3) == 0);

    /* the reply from another peer: its address becomes the source, the header goes */
    UINT8 peer[10] = { 0, 0, 0, 1, 5, 6, 7, 8, 0x27, 0x0F };      /* 5.6.7.8:9999 */
    memcpy(pkt + 32, peer, 10);
    CHECK(udp_hdr_strip(pkt, &len, ip, NULL, u) && len == 35 && ntohs(ip->Length) == 35 && ntohs(u->Length) == 11);
    CHECK(ip->SrcAddr == inet_addr("5.6.7.8") && ntohs(u->SrcPort) == 9999 && memcmp(pkt + 32, "abc", 3) == 0);

    pkt[35] = SOCKS5_ATYP_IPV6;                                    /* an IPv6 header in an IPv4 packet: dropped */
    UINT l2 = len + 10; ip->Length = htons((UINT16)l2);
    CHECK(!udp_hdr_strip(pkt, &l2, ip, NULL, u));
    UINT big = MAXBUF - 5;                                         /* no room for the header: dropped */
    CHECK(!udp_hdr_insert(pkt, &big, ip, NULL, u) && big == MAXBUF - 5);
    UINT tiny = 30;                                                /* shorter than its own header: dropped */
    CHECK(!udp_hdr_strip(pkt, &tiny, ip, NULL, u));

    /* IPv6 */
    memset(pkt, 0, sizeof pkt);
    PWINDIVERT_IPV6HDR ip6 = (PWINDIVERT_IPV6HDR)pkt;
    UINT8 d6[16] = { 0x26, 0x06, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11 };
    memcpy(ip6->DstAddr, d6, 16);
    u = (PWINDIVERT_UDPHDR)(pkt + 40);
    u->DstPort = htons(443); u->Length = htons(8 + 2);
    memcpy(pkt + 48, "hi", 2);
    len = 50; ip6->Length = htons(10);
    CHECK(udp_hdr_insert(pkt, &len, NULL, ip6, u) && len == 72 && ntohs(ip6->Length) == 32 && ntohs(u->Length) == 32);
    CHECK(pkt[51] == SOCKS5_ATYP_IPV6 && memcmp(pkt + 52, d6, 16) == 0 && pkt[68] == 0x01 && pkt[69] == 0xBB && memcmp(pkt + 70, "hi", 2) == 0);
    CHECK(udp_hdr_strip(pkt, &len, NULL, ip6, u) && len == 50 && memcmp(ip6->SrcAddr, d6, 16) == 0 && ntohs(u->SrcPort) == 443 && memcmp(pkt + 48, "hi", 2) == 0);
}

/* ---- a fake SOCKS5 proxy: answers UDP ASSOCIATE with a fresh loopback UDP socket per association ---- */

#define MAX_ASSOC 8
static SOCKET g_listener;
static SOCKET g_tcp[MAX_ASSOC], g_udp[MAX_ASSOC];
static volatile LONG g_assoc_n;
static int g_max_accept;

static BOOL rx(SOCKET s, char* b, int n) { int got = 0; while (got < n) { int r = recv(s, b + got, n - got, 0); if (r <= 0) return FALSE; got += r; } return TRUE; }

static DWORD WINAPI fake_proxy(LPVOID arg)
{
    (void)arg;
    while (g_assoc_n < g_max_accept)
    {
        SOCKET c = accept(g_listener, NULL, NULL);
        if (c == INVALID_SOCKET) break;
        char b[16];
        if (!rx(c, b, 3)) { closesocket(c); continue; }              /* 05 01 00 */
        send(c, "\x05\x00", 2, 0);
        if (!rx(c, b, 10) || b[1] != SOCKS5_CMD_UDP_ASSOCIATE) { closesocket(c); continue; }
        SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in a = {0}; int al = sizeof a;
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(u, (struct sockaddr*)&a, sizeof a); getsockname(u, (struct sockaddr*)&a, &al);
        DWORD to = 2000; setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
        char rep[10] = { 5, 0, 0, 1, 127, 0, 0, 1 }; memcpy(rep + 8, &a.sin_port, 2);
        send(c, rep, 10, 0);
        g_tcp[g_assoc_n] = c; g_udp[g_assoc_n] = u;
        InterlockedIncrement(&g_assoc_n);
    }
    closesocket(g_listener);   /* later associations are refused */
    return 0;
}

static BOOL wait_assoc(int n) { for (int i = 0; i < 100 && g_assoc_n < n; i++) Sleep(50); return g_assoc_n >= n; }

/* One datagram on any association: which one, from where. */
static int fake_recv(char* buf, int* len, struct sockaddr_in* from)
{
    for (int tries = 0; tries < 8; tries++)
    {
        fd_set r; FD_ZERO(&r);
        for (int i = 0; i < g_assoc_n; i++) FD_SET(g_udp[i], &r);
        struct timeval tv = { 2, 0 };
        if (select(0, &r, NULL, NULL, &tv) <= 0) return -1;
        for (int i = 0; i < g_assoc_n; i++)
        {
            if (FD_ISSET(g_udp[i], &r))
            {
                int fl = sizeof *from;
                int got = recvfrom(g_udp[i], buf, 2048, 0, (struct sockaddr*)from, &fl);
                if (got > 0) { *len = got; return i; }
            }
        }
    }
    return -1;
}

static int hdr4(char* b, const char* ip, UINT16 port, const char* data)
{
    UINT32 a = inet_addr(ip); UINT16 p = htons(port);
    b[0] = b[1] = b[2] = 0; b[3] = SOCKS5_ATYP_IPV4; memcpy(b + 4, &a, 4); memcpy(b + 8, &p, 2);
    size_t n = strlen(data); memcpy(b + 10, data, n); return 10 + (int)n;
}

static SOCKET app_socket_pid(UINT16* port, UINT32 peer, UINT16 peer_port, UINT32 cfg, DWORD pid)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = {0}; int al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, (struct sockaddr*)&a, sizeof a); getsockname(s, (struct sockaddr*)&a, &al);
    *port = ntohs(a.sin_port);
    add_connection(*port, TRUE, htonl(INADDR_LOOPBACK), peer, peer_port, cfg, pid, 0);   /* what the WinDivert thread records */
    return s;
}

static SOCKET app_socket(UINT16* port, UINT32 peer, UINT16 peer_port, UINT32 cfg)
{
    return app_socket_pid(port, peer, peer_port, cfg, GetCurrentProcessId());
}

/* What the WinDivert thread delivers to the relay: the datagram with the header of its real destination. */
static void app_send(SOCKET s, const char* ip, UINT16 port, const char* data)
{
    char b[256]; int n = hdr4(b, ip, port, data);
    struct sockaddr_in r = {0}; r.sin_family = AF_INET; r.sin_addr.s_addr = htonl(INADDR_LOOPBACK); r.sin_port = htons(g_local_udp_relay_port);
    sendto(s, b, n, 0, (struct sockaddr*)&r, sizeof r);
}

/* What the app socket gets from the relay (the WinDivert thread would turn the header into the source address). */
static BOOL app_got(SOCKET s, const char* ip, UINT16 port, const char* data, DWORD wait_ms)
{
    DWORD to = wait_ms; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    char b[256], w[256]; struct sockaddr_in f; int fl = sizeof f;
    int n = recvfrom(s, b, sizeof b, 0, (struct sockaddr*)&f, &fl);
    int wn = hdr4(w, ip, port, data);
    return n == wn && memcmp(b, w, wn) == 0 && ntohs(f.sin_port) == g_local_udp_relay_port;
}
static BOOL app_silent(SOCKET s) { DWORD to = 400; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to); char b[256]; return recv(s, b, sizeof b, 0) == SOCKET_ERROR; }

static void proxy_reply(int assoc, const struct sockaddr_in* to, const char* ip, UINT16 port, const char* data)
{
    char b[256]; int n = hdr4(b, ip, port, data);
    sendto(g_udp[assoc], b, n, 0, (const struct sockaddr*)to, sizeof *to);
}

static BOOL find_pid_stat(DWORD pid, PidTrafficEntry* out)
{
    PidStatsSnapshot snap;
    if (!ProxyBridge_GetPidStats(&snap)) return FALSE;
    for (UINT32 i = 0; i < snap.count; i++)
    {
        if (snap.entries[i].pid == pid) { *out = snap.entries[i]; return TRUE; }
    }
    return FALSE;
}

static void pick_free_udp_relay_port(void)
{
    SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe != INVALID_SOCKET)
    {
        struct sockaddr_in a = {0}; int al = sizeof a;
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = 0;
        if (bind(probe, (struct sockaddr*)&a, sizeof a) == 0 && getsockname(probe, (struct sockaddr*)&a, &al) == 0)
            g_local_udp_relay_port = ntohs(a.sin_port);
        closesocket(probe);
    }
}

static void test_relay(void)
{
    pick_free_udp_relay_port();
    pid_stats_reset();
    g_listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la = {0}; int ll = sizeof la;
    la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_listener, (struct sockaddr*)&la, sizeof la); getsockname(g_listener, (struct sockaddr*)&la, &ll); listen(g_listener, 8);
    g_max_accept = 3;   /* shared, the spare A takes, the spare B takes; then the proxy refuses, so D must share */
    HANDLE fp = CreateThread(NULL, 0, fake_proxy, NULL, 0, NULL);

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    UINT32 rid = ProxyBridge_AddRule("*", "*", "*", "*", RULE_PROTOCOL_UDP, RULE_ACTION_PROXY, cfg, FALSE);
    running = TRUE;
    HANDLE relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(2));                                          /* the shared association and one spare, made ahead */

    UINT32 peer1 = inet_addr("10.0.0.1");
    UINT16 pa, pb, pd;
    SOCKET A = app_socket(&pa, peer1, 5000, cfg);
    app_send(A, "10.0.0.1", 5000, "a1");
    char b[2048]; int n = 0; struct sockaddr_in sessA;
    int which = fake_recv(b, &n, &sessA);
    char w[256]; int wn = hdr4(w, "10.0.0.1", 5000, "a1");
    CHECK(which == 1 && n == wn && memcmp(b, w, wn) == 0);         /* A's own association (the spare), header intact */
    CHECK(udp_own_port(ntohs(sessA.sin_port)));                    /* WinDivert leaves the relay's own datagrams alone */

    proxy_reply(1, &sessA, "10.0.0.1", 5000, "r1");
    CHECK(app_got(A, "10.0.0.1", 5000, "r1", 2000));               /* the reply, with its sender */
    proxy_reply(1, &sessA, "10.0.0.2", 6000, "b1");
    CHECK(app_got(A, "10.0.0.2", 6000, "b1", 2000));               /* a peer A never sent to (#182) */

    SOCKET spoof = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);       /* only the proxy may speak for a peer */
    struct sockaddr_in sa = {0}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = inet_addr("127.0.0.2");
    if (bind(spoof, (struct sockaddr*)&sa, sizeof sa) == 0)
    {
        n = hdr4(b, "10.0.0.3", 7000, "x");
        sendto(spoof, b, n, 0, (struct sockaddr*)&sessA, sizeof sessA);
        CHECK(app_silent(A));
    }
    closesocket(spoof);

    CHECK(wait_assoc(3));                                          /* the spare was refilled */
    SOCKET B = app_socket(&pb, peer1, 5000, cfg);                  /* a second socket to the same server */
    app_send(B, "10.0.0.1", 5000, "b");
    struct sockaddr_in sessB;
    which = fake_recv(b, &n, &sessB);
    CHECK(which == 2 && sessB.sin_port != sessA.sin_port);
    proxy_reply(2, &sessB, "10.0.0.1", 5000, "rB");
    CHECK(app_got(B, "10.0.0.1", 5000, "rB", 2000) && app_silent(A));   /* the reply goes to B only */

    Sleep(300);                                                    /* the refill was refused: no spare now */
    SOCKET D = app_socket(&pd, peer1, 5000, cfg);
    app_send(D, "10.0.0.1", 5000, "d1");
    struct sockaddr_in sessD;
    which = fake_recv(b, &n, &sessD);
    CHECK(which == 0);                                             /* sent at once, on the shared association */
    proxy_reply(0, &sessD, "10.0.0.1", 5000, "rD");
    CHECK(app_got(D, "10.0.0.1", 5000, "rD", 2000) && app_silent(A) && app_silent(B));
    proxy_reply(0, &sessD, "10.0.0.9", 5000, "?");
    CHECK(app_silent(D));                                          /* the shared one only matches the address D sent to */

    {
        /* Verify PID stats tracked UDP upload/download bytes and 3 active UDP sessions (A, B, D) */
        PidTrafficEntry st = {0};
        CHECK(find_pid_stat(GetCurrentProcessId(), &st));
        CHECK(st.tx_bytes == 5);        /* "a1"(2) + "b"(1) + "d1"(2) */
        CHECK(st.rx_bytes == 8);        /* "r1"(2) + "b1"(2) + "rB"(2) + "rD"(2) */
        CHECK(st.active_conns == 3);    /* sessions A, B, D */
    }

    ProxyBridge_EditProxyConfig(cfg, PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    DWORD to = 3000; setsockopt(g_tcp[1], SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    CHECK(recv(g_tcp[1], b, 1, 0) == 0);                           /* an edit ends the associations made with the old settings */

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    CHECK(!udp_own_port(ntohs(sessA.sin_port)));
    {
        /* All UDP sessions closed on edit/shutdown -> active_conns drops to 0 without losing cumulative bytes */
        PidTrafficEntry st = {0};
        CHECK(find_pid_stat(GetCurrentProcessId(), &st));
        CHECK(st.active_conns == 0 && st.tx_bytes == 5 && st.rx_bytes == 8);
    }
    closesocket(A); closesocket(B); closesocket(D);
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    ProxyBridge_DeleteRule(rid);
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(pa, TRUE, FALSE);
    remove_connection(pb, TRUE, FALSE);
    remove_connection(pd, TRUE, FALSE);
}

static void test_relay_identity_and_ambiguity(void)
{
    /* Test 1: Port reuse / PID rotation closes old dedicated association; late reply is dropped and not credited.
       Test 2: Two DIFFERENT PIDs riding the shared association to the exact same remote endpoint ->
               ambiguous reply is dropped (neither receives it, neither gets rx_bytes credited).
       Test 3: Proxy unavailable -> no tx_bytes credited to pid_stats! */
    g_assoc_n = 0;
    g_udp_session_idle_ms = 60000;
    pick_free_udp_relay_port();
    pid_stats_reset();
    g_listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la = {0}; int ll = sizeof la;
    la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_listener, (struct sockaddr*)&la, sizeof la); getsockname(g_listener, (struct sockaddr*)&la, &ll); listen(g_listener, 8);
    g_max_accept = 3;   /* 0=shared, 1=spare(A), 2=spare(A after port reuse); then proxy refuses -> C1 & C2 ride shared */
    HANDLE fp = CreateThread(NULL, 0, fake_proxy, NULL, 0, NULL);

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    UINT32 rid = ProxyBridge_AddRule("*", "*", "*", "*", RULE_PROTOCOL_UDP, RULE_ACTION_PROXY, cfg, FALSE);
    running = TRUE;
    HANDLE relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(2));

    const DWORD pid1 = 50001, pid2 = 50002, pid3 = 50003;
    UINT32 peer = inet_addr("10.5.5.5");
    UINT16 pa, pc1, pc2;
    SOCKET A = app_socket_pid(&pa, peer, 5353, cfg, pid1);
    app_send(A, "10.5.5.5", 5353, "aa");
    char b[2048]; int n = 0; struct sockaddr_in sessA;
    int assocA = fake_recv(b, &n, &sessA);
    CHECK(assocA == 1 && wait_assoc(3));

    /* Port pa reused by pid2 -> rotates dedicated assoc; late reply on old assocA must NOT reach A or credit pid2 */
    add_connection(pa, TRUE, htonl(INADDR_LOOPBACK), peer, 5353, cfg, pid2, 0);
    app_send(A, "10.5.5.5", 5353, "bbb");
    struct sockaddr_in sessA2;
    int assocA2 = fake_recv(b, &n, &sessA2);
    CHECK(assocA2 == 2 && sessA2.sin_port != sessA.sin_port);
    proxy_reply(assocA, &sessA, "10.5.5.5", 5353, "late");
    CHECK(app_silent(A));
    {
        PidTrafficEntry st1 = {0}, st2 = {0};
        CHECK(find_pid_stat(pid1, &st1) && st1.tx_bytes == 2 && st1.rx_bytes == 0 && st1.active_conns == 0);
        CHECK(find_pid_stat(pid2, &st2) && st2.tx_bytes == 3 && st2.rx_bytes == 0 && st2.active_conns == 1);
    }

    /* No spare left -> C1 (pid2) and C2 (pid3) both ride shared assoc (0) to the exact same remote endpoint */
    Sleep(300);
    SOCKET C1 = app_socket_pid(&pc1, peer, 5353, cfg, pid2);
    SOCKET C2 = app_socket_pid(&pc2, peer, 5353, cfg, pid3);
    app_send(C1, "10.5.5.5", 5353, "c1");
    struct sockaddr_in shFrom;
    CHECK(fake_recv(b, &n, &shFrom) == 0);
    app_send(C2, "10.5.5.5", 5353, "c2");
    CHECK(fake_recv(b, &n, &shFrom) == 0);

    /* Reply on shared assoc matches both pid2 and pid3 -> ambiguous cross-PID reply MUST be dropped and NOT credited! */
    proxy_reply(0, &shFrom, "10.5.5.5", 5353, "ambig");
    CHECK(app_silent(C1) && app_silent(C2));
    {
        PidTrafficEntry st2 = {0}, st3 = {0};
        CHECK(find_pid_stat(pid2, &st2) && st2.tx_bytes == 5 && st2.rx_bytes == 0);
        CHECK(find_pid_stat(pid3, &st3) && st3.tx_bytes == 2 && st3.rx_bytes == 0);
    }

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    closesocket(A); closesocket(C1); closesocket(C2);
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    ProxyBridge_DeleteRule(rid);
    ProxyBridge_DeleteRule(rid);
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(pa, TRUE, FALSE);
    remove_connection(pc1, TRUE, FALSE);
    remove_connection(pc2, TRUE, FALSE);

    /* Unavailable proxy: sending UDP datagram MUST NOT credit tx_bytes to pid_stats */
    pick_free_udp_relay_port();
    pid_stats_reset();
    SOCKET dead = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in da = {0}; int dl = sizeof da;
    da.sin_family = AF_INET; da.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(dead, (struct sockaddr*)&da, sizeof da); getsockname(dead, (struct sockaddr*)&da, &dl);
    UINT16 closed_port = ntohs(da.sin_port);
    closesocket(dead);

    UINT32 bad_cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", closed_port, "", "", FALSE);
    UINT32 bad_rid = ProxyBridge_AddRule("*", "*", "*", "*", RULE_PROTOCOL_UDP, RULE_ACTION_PROXY, bad_cfg, FALSE);
    running = TRUE;
    relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    Sleep(200);
    UINT16 pf = 0;
    SOCKET F = app_socket_pid(&pf, peer, 53, bad_cfg, 50009);
    app_send(F, "10.5.5.5", 53, "dropped_payload");
    Sleep(300);
    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    {
        PidTrafficEntry st = {0};
        BOOL has = find_pid_stat(50009, &st);
        CHECK(!has || (st.tx_bytes == 0 && st.rx_bytes == 0 && st.active_conns == 0));
    }
    closesocket(F);
    remove_connection(pf, TRUE, FALSE);
    ProxyBridge_DeleteRule(bad_rid);
    ProxyBridge_DeleteProxyConfig(bad_cfg);
}

int main(void)
{
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    InitializeSRWLock(&lock);
    test_headers();
    test_relay();
    test_relay_identity_and_ambiguity();
    return pbtest_done("test_udp");
}
