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

#define MAX_ASSOC 16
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

static int hdr6(char* b, const UINT8 ip6[16], UINT16 port, const char* data)
{
    UINT16 p = htons(port);
    b[0] = b[1] = b[2] = 0; b[3] = SOCKS5_ATYP_IPV6; memcpy(b + 4, ip6, 16); memcpy(b + 20, &p, 2);
    size_t n = strlen(data); memcpy(b + 22, data, n); return 22 + (int)n;
}

static SOCKET app_socket_rule(UINT16* port, UINT32 peer, UINT16 peer_port, UINT32 cfg, UINT32 rule_id)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = {0}; int al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, (struct sockaddr*)&a, sizeof a); getsockname(s, (struct sockaddr*)&a, &al);
    *port = ntohs(a.sin_port);
    add_connection(*port, TRUE, htonl(INADDR_LOOPBACK), peer, peer_port, cfg, GetCurrentProcessId(), rule_id);   /* what the WinDivert thread records */
    return s;
}

static SOCKET app_socket_rule_v6(UINT16* port, const UINT8 peer[16], UINT16 peer_port, UINT32 cfg, UINT32 rule_id)
{
    SOCKET s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    struct sockaddr_in6 a = {0}; int al = sizeof a;
    a.sin6_family = AF_INET6; a.sin6_addr = in6addr_loopback;
    if (bind(s, (struct sockaddr*)&a, sizeof a) != 0 || getsockname(s, (struct sockaddr*)&a, &al) != 0)
    {
        closesocket(s);
        return INVALID_SOCKET;
    }
    *port = ntohs(a.sin6_port);
    UINT8 src6[16]; memcpy(src6, &in6addr_loopback, 16);
    add_connection_v6(*port, TRUE, src6, peer, peer_port, cfg, GetCurrentProcessId(), rule_id);
    return s;
}

static SOCKET app_socket(UINT16* port, UINT32 peer, UINT16 peer_port, UINT32 cfg)
{
    return app_socket_rule(port, peer, peer_port, cfg, 0);
}

/* What the WinDivert thread delivers to the relay: the datagram with the header of its real destination. */
static void app_send(SOCKET s, const char* ip, UINT16 port, const char* data)
{
    char b[256]; int n = hdr4(b, ip, port, data);
    struct sockaddr_in r = {0}; r.sin_family = AF_INET; r.sin_addr.s_addr = htonl(INADDR_LOOPBACK); r.sin_port = htons(g_local_udp_relay_port);
    sendto(s, b, n, 0, (struct sockaddr*)&r, sizeof r);
}

static void app_send_v6(SOCKET s, const UINT8 ip6[16], UINT16 port, const char* data)
{
    char b[256]; int n = hdr6(b, ip6, port, data);
    struct sockaddr_in6 r = {0}; r.sin6_family = AF_INET6; r.sin6_addr = in6addr_loopback; r.sin6_port = htons(g_local_udp_relay_port);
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

static BOOL app_got_v6(SOCKET s, const UINT8 ip6[16], UINT16 port, const char* data, DWORD wait_ms)
{
    DWORD to = wait_ms; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    char b[256], w[256]; struct sockaddr_in6 f; int fl = sizeof f;
    int n = recvfrom(s, b, sizeof b, 0, (struct sockaddr*)&f, &fl);
    int wn = hdr6(w, ip6, port, data);
    return n == wn && memcmp(b, w, wn) == 0 && ntohs(f.sin6_port) == g_local_udp_relay_port;
}
static BOOL app_silent(SOCKET s) { DWORD to = 400; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to); char b[256]; return recv(s, b, sizeof b, 0) == SOCKET_ERROR; }

static void proxy_reply(int assoc, const struct sockaddr_in* to, const char* ip, UINT16 port, const char* data)
{
    char b[256]; int n = hdr4(b, ip, port, data);
    sendto(g_udp[assoc], b, n, 0, (const struct sockaddr*)to, sizeof *to);
}

static void proxy_reply_v6(int assoc, const struct sockaddr_in* to, const UINT8 ip6[16], UINT16 port, const char* data)
{
    char b[256]; int n = hdr6(b, ip6, port, data);
    sendto(g_udp[assoc], b, n, 0, (const struct sockaddr*)to, sizeof *to);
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

static void test_relay_standard(void)
{
    g_application_mode = FALSE;
    g_assoc_n = 0;
    g_udp_max_sessions = 512;
    g_udp_session_idle_ms = 60000;
    pick_free_udp_relay_port();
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
    CHECK(which == 0);                                             /* standard mode: rides the shared association */
    proxy_reply(0, &sessD, "10.0.0.1", 5000, "rD");
    CHECK(app_got(D, "10.0.0.1", 5000, "rD", 2000) && app_silent(A) && app_silent(B));
    proxy_reply(0, &sessD, "10.0.0.9", 5000, "?");
    CHECK(app_silent(D));

    ProxyBridge_EditProxyConfig(cfg, PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    DWORD to = 3000; setsockopt(g_tcp[1], SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    CHECK(recv(g_tcp[1], b, 1, 0) == 0);                           /* an edit ends the associations made with the old settings */

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    CHECK(!udp_own_port(ntohs(sessA.sin_port)));
    closesocket(A); closesocket(B); closesocket(D);
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    ProxyBridge_DeleteRule(rid);
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(pa, TRUE, FALSE);
    remove_connection(pb, TRUE, FALSE);
    remove_connection(pd, TRUE, FALSE);
}

static void test_relay_app_mode_isolation(void)
{
    g_application_mode = TRUE;
    g_assoc_n = 0;
    g_udp_max_sessions = 2;       /* cap at 2 dedicated sessions to verify pool exhaustion refuses shared fallback */
    g_udp_session_idle_ms = 60000;
    pick_free_udp_relay_port();
    g_listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la = {0}; int ll = sizeof la;
    la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_listener, (struct sockaddr*)&la, sizeof la); getsockname(g_listener, (struct sockaddr*)&la, &ll); listen(g_listener, 16);
    g_max_accept = 8;
    HANDLE fp = CreateThread(NULL, 0, fake_proxy, NULL, 0, NULL);

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    const PB_APPLICATION_RULE rules[] = {
        { 101, RULE_ACTION_PROXY, "app_a.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
        { 102, RULE_ACTION_PROXY, "app_b.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
        { 103, RULE_ACTION_PROXY, "app_c.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
    };
    CHECK(ProxyBridge_ReplaceApplicationRules(rules, 3));

    running = TRUE;
    HANDLE relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(2));   /* application mode pre-warms dedicated spares (no shared association) */

    UINT32 peer1 = inet_addr("10.0.0.1");
    UINT16 pa, pb, pc;
    SOCKET A = app_socket_rule(&pa, peer1, 5000, cfg, 101);
    SOCKET B = app_socket_rule(&pb, peer1, 5000, cfg, 102);

    /* 1. Two apps hitting the exact same remote endpoint get separate dedicated associations */
    app_send(A, "10.0.0.1", 5000, "a1");
    char b[2048]; int n = 0; struct sockaddr_in sessA, sessB;
    int assocA = fake_recv(b, &n, &sessA);
    CHECK(assocA >= 0 && n == 12);
    app_send(B, "10.0.0.1", 5000, "b1");
    int assocB = fake_recv(b, &n, &sessB);
    CHECK(assocB >= 0 && assocB != assocA && sessB.sin_port != sessA.sin_port);

    /* Open NAT on dedicated association A: reply from an unseen peer reaches A only */
    proxy_reply(assocA, &sessA, "10.0.0.2", 6000, "on");
    CHECK(app_got(A, "10.0.0.2", 6000, "on", 2000) && app_silent(B));
    proxy_reply(assocB, &sessB, "10.0.0.1", 5000, "rb");
    CHECK(app_got(B, "10.0.0.1", 5000, "rb", 2000) && app_silent(A));

    /* Exact UDP payload bytes (excluding 10-byte SOCKS5 UDP header) & real session active count */
    {
        UINT32 ids[2] = { 101, 102 };
        PB_APPLICATION_STATS st[2] = {0};
        CHECK(ProxyBridge_GetApplicationStats(ids, st, 2));
        CHECK(st[0].sent == 2 && st[0].received == 2 && st[0].established == 1 && st[0].active == 1 && st[0].failed == 0);
        CHECK(st[1].sent == 2 && st[1].received == 2 && st[1].established == 1 && st[1].active == 1 && st[1].failed == 0);
        CHECK(application_udp_active_count(101) == 1 && application_udp_active_count(102) == 1);
    }

    /* 2. Pool exhaustion (g_udp_max_sessions == 2): 3rd app socket C MUST be refused (no shared fallback!) */
    SOCKET C = app_socket_rule(&pc, peer1, 5000, cfg, 103);
    app_send(C, "10.0.0.1", 5000, "c1");
    struct sockaddr_in dummy_from;
    CHECK(fake_recv(b, &n, &dummy_from) == -1);   /* nothing sent to proxy; never rides shared */
    CHECK(app_silent(C));
    {
        UINT32 id = 103; PB_APPLICATION_STATS st;
        CHECK(ProxyBridge_GetApplicationStats(&id, &st, 1) && st.failed >= 1 && st.sent == 0);
    }

    /* 3. Port reuse / PID & rule change on port pa:
          rotates session identity, closes A's old dedicated association, and late reply to old assocA is NEVER delivered! */
    add_connection(pa, TRUE, htonl(INADDR_LOOPBACK), peer1, 5000, cfg, GetCurrentProcessId() + 1, 103);
    app_send(A, "10.0.0.1", 5000, "a2");
    struct sockaddr_in sessA2;
    int assocA2 = fake_recv(b, &n, &sessA2);
    CHECK(assocA2 >= 0 && assocA2 != assocA && assocA2 != assocB && sessA2.sin_port != sessA.sin_port);

    /* Late reply sent to A's OLD association must NOT reach A (now rule 103) OR B (rule 102) */
    proxy_reply(assocA, &sessA, "10.0.0.1", 5000, "late");
    CHECK(app_silent(A) && app_silent(B));

    /* Fresh reply on A's NEW association reaches A only */
    proxy_reply(assocA2, &sessA2, "10.0.0.1", 5000, "ok");
    CHECK(app_got(A, "10.0.0.1", 5000, "ok", 2000) && app_silent(B));

    /* After port reuse rotated rule 101 -> rule 103: rule 101 active MUST drop to 0, rule 103 active MUST be 1 */
    {
        UINT32 ids[2] = { 101, 103 };
        PB_APPLICATION_STATS st[2] = {0};
        CHECK(ProxyBridge_GetApplicationStats(ids, st, 2));
        CHECK(st[0].active == 0 && application_udp_active_count(101) == 0);
        CHECK(st[1].active == 1 && st[1].established == 1 && st[1].sent == 2 && st[1].received == 2);
    }

    /* 4. Proxy config edit invalidates existing associations; late reply on old assocB is dropped */
    ProxyBridge_EditProxyConfig(cfg, PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    DWORD to = 3000; setsockopt(g_tcp[assocB], SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    CHECK(recv(g_tcp[assocB], b, 1, 0) == 0);
    proxy_reply(assocB, &sessB, "10.0.0.1", 5000, "old");
    CHECK(app_silent(B));

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    /* After relay stop, all UDP sessions are closed -> active MUST be 0 with no underflow */
    {
        UINT32 ids[3] = { 101, 102, 103 };
        PB_APPLICATION_STATS st[3] = {0};
        CHECK(ProxyBridge_GetApplicationStats(ids, st, 3));
        CHECK(st[0].active == 0 && st[1].active == 0 && st[2].active == 0);
        CHECK(application_udp_active_count(101) == 0 && application_udp_active_count(102) == 0 && application_udp_active_count(103) == 0);
    }
    closesocket(A); closesocket(B); closesocket(C);
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(pa, TRUE, FALSE);
    remove_connection(pb, TRUE, FALSE);
    remove_connection(pc, TRUE, FALSE);
    g_udp_max_sessions = 512;
    g_application_mode = FALSE;
}

static void test_relay_app_mode_diff_endpoints_v6_and_idle(void)
{
    g_application_mode = TRUE;
    g_assoc_n = 0;
    g_udp_max_sessions = 16;
    g_udp_session_idle_ms = 1200;
    pick_free_udp_relay_port();
    g_listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la = {0}; int ll = sizeof la;
    la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_listener, (struct sockaddr*)&la, sizeof la); getsockname(g_listener, (struct sockaddr*)&la, &ll); listen(g_listener, 16);
    g_max_accept = 12;
    HANDLE fp = CreateThread(NULL, 0, fake_proxy, NULL, 0, NULL);

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    const PB_APPLICATION_RULE rules[] = {
        { 201, RULE_ACTION_PROXY, "app_a.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
        { 202, RULE_ACTION_PROXY, "app_b.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
        { 203, RULE_ACTION_PROXY, "app_v6.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
    };
    CHECK(ProxyBridge_ReplaceApplicationRules(rules, 3));

    running = TRUE;
    HANDLE relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(3));

    /* 1. Two apps hitting different remote endpoints */
    UINT16 pa, pb;
    SOCKET A = app_socket_rule(&pa, inet_addr("10.1.0.1"), 5001, cfg, 201);
    SOCKET B = app_socket_rule(&pb, inet_addr("10.2.0.2"), 6002, cfg, 202);
    char b[2048]; int n = 0; struct sockaddr_in sessA, sessB;

    app_send(A, "10.1.0.1", 5001, "da");
    int assocA = fake_recv(b, &n, &sessA);
    app_send(B, "10.2.0.2", 6002, "db");
    int assocB = fake_recv(b, &n, &sessB);
    CHECK(assocA >= 0 && assocB >= 0 && assocA != assocB);
    proxy_reply(assocA, &sessA, "10.1.0.1", 5001, "ra");
    proxy_reply(assocB, &sessB, "10.2.0.2", 6002, "rb");
    CHECK(app_got(A, "10.1.0.1", 5001, "ra", 2000));
    CHECK(app_got(B, "10.2.0.2", 6002, "rb", 2000));

    /* 2. IPv6 UDP session isolation alongside IPv4 */
    UINT8 dst6[16] = { 0x26, 0x06, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11 };
    UINT16 pv6 = 0;
    SOCKET V6 = app_socket_rule_v6(&pv6, dst6, 443, cfg, 203);
    if (V6 != INVALID_SOCKET && udp_relay_socket6 != INVALID_SOCKET)
    {
        struct sockaddr_in sess6;
        app_send_v6(V6, dst6, 443, "v6");
        int assoc6 = fake_recv(b, &n, &sess6);
        CHECK(assoc6 >= 0 && assoc6 != assocA && assoc6 != assocB && n == 24);
        proxy_reply_v6(assoc6, &sess6, dst6, 443, "ok6");
        CHECK(app_got_v6(V6, dst6, 443, "ok6", 2000) && app_silent(A) && app_silent(B));
    }

    /* 3. Idle timeout closes A's dedicated assoc while B stays alive; late reply to A's old assoc is dropped */
    for (int i = 0; i < 12; i++)
    {
        Sleep(250);
        app_send(B, "10.2.0.2", 6002, "kp");
        struct sockaddr_in tmp; int tn = 0;
        fake_recv(b, &tn, &tmp);
    }
    DWORD to = 1500; setsockopt(g_tcp[assocA], SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    CHECK(recv(g_tcp[assocA], b, 1, 0) == 0);   /* A's dedicated association closed by idle timeout */
    /* Idle timeout MUST decrement rule 201 active to 0 while rule 202 remains active == 1 */
    {
        UINT32 ids[2] = { 201, 202 };
        PB_APPLICATION_STATS st[2] = {0};
        CHECK(ProxyBridge_GetApplicationStats(ids, st, 2));
        CHECK(st[0].active == 0 && application_udp_active_count(201) == 0);
        CHECK(st[1].active == 1 && application_udp_active_count(202) == 1);
    }
    proxy_reply(assocA, &sessA, "10.1.0.1", 5001, "lateA");
    CHECK(app_silent(A) && app_silent(B));
    proxy_reply(assocB, &sessB, "10.2.0.2", 6002, "stillB");
    CHECK(app_got(B, "10.2.0.2", 6002, "stillB", 2000) && app_silent(A));

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    closesocket(A); closesocket(B);
    if (V6 != INVALID_SOCKET) { closesocket(V6); remove_connection(pv6, TRUE, TRUE); }
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(pa, TRUE, FALSE);
    remove_connection(pb, TRUE, FALSE);
    g_udp_session_idle_ms = 60000;
    g_udp_max_sessions = 512;
    g_application_mode = FALSE;
}

static void test_relay_app_mode_assoc_fail_and_restart(void)
{
    g_application_mode = TRUE;
    g_udp_max_sessions = 16;
    g_udp_session_idle_ms = 60000;

    /* Part A: Proxy refuses all UDP ASSOCIATE connections -> fails closed, no shared fallback */
    pick_free_udp_relay_port();
    SOCKET dead = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in da = {0}; int dl = sizeof da;
    da.sin_family = AF_INET; da.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(dead, (struct sockaddr*)&da, sizeof da); getsockname(dead, (struct sockaddr*)&da, &dl);
    UINT16 closed_port = ntohs(da.sin_port);
    closesocket(dead);

    UINT32 bad_cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", closed_port, "", "", FALSE);
    const PB_APPLICATION_RULE bad_rule = { 301, RULE_ACTION_PROXY, "fail_app.exe", "*", "*", "*", RULE_PROTOCOL_UDP };
    CHECK(ProxyBridge_ReplaceApplicationRules(&bad_rule, 1));
    running = TRUE;
    HANDLE relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    Sleep(300);
    UINT16 pf = 0;
    SOCKET F = app_socket_rule(&pf, inet_addr("10.9.9.9"), 53, bad_cfg, 301);
    app_send(F, "10.9.9.9", 53, "no");
    {
        UINT32 id = 301; PB_APPLICATION_STATS st = {0};
        for (int i = 0; i < 80; i++)
        {
            if (ProxyBridge_GetApplicationStats(&id, &st, 1) && st.failed >= 1) break;
            Sleep(50);
        }
        CHECK(st.failed >= 1 && st.sent == 0);
    }
    CHECK(app_silent(F));
    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    closesocket(F);
    remove_connection(pf, TRUE, FALSE);
    CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
    ProxyBridge_DeleteProxyConfig(bad_cfg);

    /* Part B: Stop + restart isolation — late reply on pre-stop assoc never reaches post-restart session */
    g_assoc_n = 0;
    pick_free_udp_relay_port();
    g_listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la = {0}; int ll = sizeof la;
    la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_listener, (struct sockaddr*)&la, sizeof la); getsockname(g_listener, (struct sockaddr*)&la, &ll); listen(g_listener, 16);
    g_max_accept = 10;
    HANDLE fp = CreateThread(NULL, 0, fake_proxy, NULL, 0, NULL);

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    const PB_APPLICATION_RULE r_rst = { 302, RULE_ACTION_PROXY, "rst_app.exe", "*", "*", "*", RULE_PROTOCOL_UDP };
    CHECK(ProxyBridge_ReplaceApplicationRules(&r_rst, 1));

    running = TRUE;
    relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(1));
    UINT16 pr = 0;
    SOCKET R = app_socket_rule(&pr, inet_addr("10.3.3.3"), 7777, cfg, 302);
    char b[2048]; int n = 0; struct sockaddr_in old_sess;
    app_send(R, "10.3.3.3", 7777, "p1");
    int old_assoc = fake_recv(b, &n, &old_sess);
    CHECK(old_assoc >= 0);

    /* Stop relay completely */
    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);

    /* Restart relay and send on the same app socket (new flow_id / new session) */
    add_connection(pr, TRUE, htonl(INADDR_LOOPBACK), inet_addr("10.3.3.3"), 7777, cfg, GetCurrentProcessId(), 302);
    int before_restart = g_assoc_n;
    running = TRUE;
    relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(before_restart + 1));
    app_send(R, "10.3.3.3", 7777, "p2");
    struct sockaddr_in new_sess;
    int new_assoc = fake_recv(b, &n, &new_sess);
    CHECK(new_assoc >= before_restart && new_sess.sin_port != old_sess.sin_port);

    /* Late reply sent to pre-stop association socket must NOT reach restarted session */
    proxy_reply(old_assoc, &old_sess, "10.3.3.3", 7777, "stale");
    CHECK(app_silent(R));
    proxy_reply(new_assoc, &new_sess, "10.3.3.3", 7777, "fresh");
    CHECK(app_got(R, "10.3.3.3", 7777, "fresh", 2000));

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    closesocket(R);
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(pr, TRUE, FALSE);
    g_udp_max_sessions = 512;
    g_application_mode = FALSE;
}

static void test_relay_socket_close_port_reuse_before_send(void)
{
    /* Critical Round-2 scenario:
       1. Socket S1 binds port P (EndpointId 9001, PID 61001, rule 401) and exchanges UDP via dedicated assoc1.
       2. S1 closes -> SOCKET_CLOSE(9001) fires -> brand-new socket S2 binds the EXACT SAME port P
          (EndpointId 9002, PID 61002) and has NOT sent any packet yet!
       3. Late reply arrives on assoc1 -> MUST be dropped (S2 receives NOTHING, rule 401 active -> 0,
          rule 401 received unchanged, assoc1 closed!).
       4. Same-PID socket close & recreate on port P (9002 -> 9003, same PID 61002) rotates to a fresh
          dedicated association; late reply on 9002's old assoc is NEVER delivered to 9003! */
    g_application_mode = TRUE;
    g_assoc_n = 0;
    g_udp_max_sessions = 16;
    g_udp_session_idle_ms = 60000;
    sockmap_udp_reset();
    sockmap_udp_set_test_mode(TRUE);
    pick_free_udp_relay_port();

    g_listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la = {0}; int ll = sizeof la;
    la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_listener, (struct sockaddr*)&la, sizeof la); getsockname(g_listener, (struct sockaddr*)&la, &ll); listen(g_listener, 16);
    g_max_accept = 12;
    HANDLE fp = CreateThread(NULL, 0, fake_proxy, NULL, 0, NULL);

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(la.sin_port), "", "", FALSE);
    const PB_APPLICATION_RULE rules[] = {
        { 401, RULE_ACTION_PROXY, "sock1.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
        { 402, RULE_ACTION_PROXY, "sock2.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
    };
    CHECK(ProxyBridge_ReplaceApplicationRules(rules, 2));

    running = TRUE;
    HANDLE relay = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(wait_assoc(3));

    UINT32 lb4 = htonl(INADDR_LOOPBACK);
    UINT8 lb4_b[16] = {0}; memcpy(lb4_b, &lb4, 4);
    UINT32 peer = inet_addr("10.8.8.8");

    /* Bind real socket S1 on ephemeral loopback port P */
    SOCKET S1 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in sa = {0}; int sal = sizeof sa;
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = lb4; sa.sin_port = 0;
    CHECK(bind(S1, (struct sockaddr*)&sa, sizeof sa) == 0 && getsockname(S1, (struct sockaddr*)&sa, &sal) == 0);
    UINT16 portP = ntohs(sa.sin_port);

    sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_BIND, 9001, 61001, FALSE, lb4_b, portP);
    add_connection(portP, TRUE, lb4, peer, 5000, cfg, 61001, 401);
    app_send(S1, "10.8.8.8", 5000, "hello");
    char b[2048]; int n = 0; struct sockaddr_in sess1;
    int assoc1 = fake_recv(b, &n, &sess1);
    CHECK(assoc1 >= 0);
    proxy_reply(assoc1, &sess1, "10.8.8.8", 5000, "world");
    CHECK(app_got(S1, "10.8.8.8", 5000, "world", 2000));
    {
        UINT32 id = 401; PB_APPLICATION_STATS st = {0};
        CHECK(ProxyBridge_GetApplicationStats(&id, &st, 1) && st.sent == 5 && st.received == 5 && st.active == 1);
    }

    /* Close S1, notify SOCKET_CLOSE(9001), bind brand-new S2 on the EXACT SAME port P WITHOUT sending anything! */
    closesocket(S1);
    sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_CLOSE, 9001, 61001, FALSE, lb4_b, portP);

    SOCKET S2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in sa2 = {0};
    sa2.sin_family = AF_INET; sa2.sin_addr.s_addr = lb4; sa2.sin_port = htons(portP);
    CHECK(bind(S2, (struct sockaddr*)&sa2, sizeof sa2) == 0);
    sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_BIND, 9002, 61002, FALSE, lb4_b, portP);

    /* Late reply arrives on S1's old association BEFORE S2 ever sends anything! */
    proxy_reply(assoc1, &sess1, "10.8.8.8", 5000, "secret_for_S1");
    CHECK(app_silent(S2));   /* S2 MUST NEVER receive S1's late reply! */

    /* Verify S1's dedicated association closed (TCP control EOF) and rule 401 active dropped to 0 with unchanged rx bytes */
    DWORD to = 1500; setsockopt(g_tcp[assoc1], SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    CHECK(recv(g_tcp[assoc1], b, 1, 0) == 0);
    {
        UINT32 id = 401; PB_APPLICATION_STATS st = {0};
        CHECK(ProxyBridge_GetApplicationStats(&id, &st, 1) && st.sent == 5 && st.received == 5 && st.active == 0);
    }

    /* Now S2 (PID 61002, rule 402) sends traffic -> gets its own fresh dedicated assoc2 */
    add_connection(portP, TRUE, lb4, peer, 5000, cfg, 61002, 402);
    app_send(S2, "10.8.8.8", 5000, "s2_hi");
    struct sockaddr_in sess2;
    int assoc2 = fake_recv(b, &n, &sess2);
    CHECK(assoc2 >= 0 && assoc2 != assoc1);
    proxy_reply(assoc2, &sess2, "10.8.8.8", 5000, "s2_ok");
    CHECK(app_got(S2, "10.8.8.8", 5000, "s2_ok", 2000));

    /* Same PID (61002) closes S2 and recreates S3 on the exact same port P -> new EndpointId 9003 */
    closesocket(S2);
    sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_CLOSE, 9002, 61002, FALSE, lb4_b, portP);
    SOCKET S3 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(bind(S3, (struct sockaddr*)&sa2, sizeof sa2) == 0);
    sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_BIND, 9003, 61002, FALSE, lb4_b, portP);
    proxy_reply(assoc2, &sess2, "10.8.8.8", 5000, "late_for_S2");
    CHECK(app_silent(S3));   /* Even same-PID recreated socket MUST NOT receive S2's late reply! */

    /* S3 sends and gets fresh assoc3 */
    add_connection(portP, TRUE, lb4, peer, 5000, cfg, 61002, 402);
    app_send(S3, "10.8.8.8", 5000, "s3_hi");
    struct sockaddr_in sess3;
    int assoc3 = fake_recv(b, &n, &sess3);
    CHECK(assoc3 >= 0 && assoc3 != assoc2 && assoc3 != assoc1);
    proxy_reply(assoc3, &sess3, "10.8.8.8", 5000, "s3_ok");
    CHECK(app_got(S3, "10.8.8.8", 5000, "s3_ok", 2000));

    /* Concurrent rule + secondary proxy config updates during live UDP traffic (no crash/deadlock) */
    UINT32 cfg_extra = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", 19999, "", "", FALSE);
    CHECK(cfg_extra > 0);
    for (int iter = 0; iter < 10; iter++)
    {
        CHECK(ProxyBridge_ReplaceApplicationRules(rules, 2));
        CHECK(ProxyBridge_EditProxyConfig(cfg_extra, PROXY_TYPE_SOCKS5, "127.0.0.1", (UINT16)(19999 + iter), "", "", FALSE));
        app_send(S3, "10.8.8.8", 5000, "cc");
        struct sockaddr_in s_cc; int n_cc = 0;
        int a_cc = fake_recv(b, &n_cc, &s_cc);
        CHECK(a_cc == assoc3 && n_cc == 12);
    }
    CHECK(ProxyBridge_DeleteProxyConfig(cfg_extra));

    running = FALSE;
    CHECK(WaitForSingleObject(relay, 15000) == WAIT_OBJECT_0);
    closesocket(S3);
    WaitForSingleObject(fp, 2000);
    for (int i = 0; i < g_assoc_n; i++) { closesocket(g_tcp[i]); closesocket(g_udp[i]); }
    CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
    ProxyBridge_DeleteProxyConfig(cfg);
    remove_connection(portP, TRUE, FALSE);
    sockmap_udp_reset();
    sockmap_udp_set_test_mode(FALSE);
    g_udp_max_sessions = 512;
    g_application_mode = FALSE;
}

int main(void)
{
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    InitializeSRWLock(&lock);
    test_headers();
    test_relay_standard();
    test_relay_app_mode_isolation();
    test_relay_app_mode_diff_endpoints_v6_and_idle();
    test_relay_app_mode_assoc_fail_and_restart();
    test_relay_socket_close_port_reuse_before_send();
    return pbtest_done("test_udp");
}
