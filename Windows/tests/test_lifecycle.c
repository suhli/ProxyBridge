// test_lifecycle.c - Deterministic tests for ProxyBridge engine lifecycle state machine:
//   - STOPPED / STARTING / RUNNING / STOPPING / STOP_FAILED transitions
//   - Stop timeout retention of worker handles & shared tables (no premature UAF)
//   - Start refusal in STOP_FAILED and clean recovery via Stop() retry
//   - Stop with in-flight connection_handler threads and active IOCP TCP relays
//   - Stop while UDP assoc_worker is connecting (cancelable connect)
//   - Partial initialization rollback on WinDivert open failure
//   - Concurrent Start / Stop calls
#include "pb_internal.h"
#include "pbtest.h"

static HANDLE g_stall_gate = NULL;

static DWORD WINAPI stallable_worker(LPVOID arg)
{
    HANDLE gate = (HANDLE)arg;
    WaitForSingleObject(gate, 10000);
    return 0;
}

static DWORD WINAPI quick_worker(LPVOID arg)
{
    (void)arg;
    while (running) Sleep(10);
    return 0;
}

static UINT16 pick_free_tcp_port(void)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return 44010;
    struct sockaddr_in a = {0}; int al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    UINT16 p = 44010;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&a, &al) == 0)
        p = ntohs(a.sin_port);
    closesocket(s);
    return p;
}

static UINT16 pick_free_udp_port(void)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 44011;
    struct sockaddr_in a = {0}; int al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = 0;
    UINT16 p = 44011;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&a, &al) == 0)
        p = ntohs(a.sin_port);
    closesocket(s);
    return p;
}

static BOOL make_tcp_pair(SOCKET *a_out, SOCKET *b_out)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
    if (l == INVALID_SOCKET) return FALSE;
    struct sockaddr_in addr = {0}; int al = sizeof addr;
    addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); addr.sin_port = 0;
    if (bind(l, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        getsockname(l, (struct sockaddr *)&addr, &al) != 0 ||
        listen(l, 1) != 0)
    {
        closesocket(l);
        return FALSE;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, 0);
    if (c == INVALID_SOCKET || connect(c, (struct sockaddr *)&addr, sizeof addr) != 0)
    {
        if (c != INVALID_SOCKET) closesocket(c);
        closesocket(l);
        return FALSE;
    }
    SOCKET s = accept(l, NULL, NULL);
    closesocket(l);
    if (s == INVALID_SOCKET) { closesocket(c); return FALSE; }
    *a_out = c; *b_out = s;
    return TRUE;
}

typedef struct {
    volatile LONG stop_ok;
    volatile LONG start_ok;
} CONC_CTX;

static DWORD WINAPI conc_stop_caller(LPVOID arg)
{
    CONC_CTX *ctx = (CONC_CTX *)arg;
    if (ProxyBridge_Stop()) InterlockedIncrement(&ctx->stop_ok);
    return 0;
}

static DWORD WINAPI conc_start_caller(LPVOID arg)
{
    CONC_CTX *ctx = (CONC_CTX *)arg;
    if (ProxyBridge_Start()) InterlockedIncrement(&ctx->start_ok);
    return 0;
}

static void test_timeout_and_retry(void)
{
    g_pb_stop_thread_wait_ms  = 120;
    g_pb_stop_handler_wait_ms = 120;
    g_pb_stop_fw_wait_ms      = 120;
    g_pb_stop_relay_wait_ms   = 200;
    g_pb_stop_sockmap_wait_ms = 120;

    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CHECK(!ProxyBridge_ApplicationRunning());
    CHECK(!ProxyBridge_Stop());   /* stopping when already STOPPED returns FALSE */

    /* Populate shared state to verify it is retained during STOP_FAILED and freed once retry succeeds */
    add_connection(51234, FALSE, htonl(INADDR_LOOPBACK), htonl(0x01010101u), 443, 1, 9999, 10);
    CHECK(is_connection_tracked(51234, FALSE, FALSE));

    g_stall_gate = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE hPkt = CreateThread(NULL, 0, stallable_worker, g_stall_gate, 0, NULL);
    HANDLE hPrx = CreateThread(NULL, 0, quick_worker, NULL, 0, NULL);
    HANDLE hCln = CreateThread(NULL, 0, quick_worker, NULL, 0, NULL);
    CHECK(hPkt != NULL && hPrx != NULL && hCln != NULL);

    pb_lifecycle_test_set_running(hPkt, hPrx, hCln, NULL, NULL);
    CHECK(pb_engine_get_state() == PB_ENGINE_RUNNING);

    /* First Stop(): hPkt stalls -> must return FALSE, enter STOP_FAILED, retain handle & conntrack */
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);
    CHECK(!ProxyBridge_ApplicationRunning());
    CHECK(pb_lifecycle_test_has_live_handles());
    CHECK(is_connection_tracked(51234, FALSE, FALSE));

    /* Start() while STOP_FAILED must be refused safely */
    CHECK(!ProxyBridge_Start());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);

    /* Release stalled worker and retry Stop(): must succeed and release all state */
    SetEvent(g_stall_gate);
    CHECK(ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CHECK(!pb_lifecycle_test_has_live_handles());
    CHECK(!is_connection_tracked(51234, FALSE, FALSE));
    CHECK(!ProxyBridge_Stop());   /* idempotent once STOPPED */
    CloseHandle(g_stall_gate);
    g_stall_gate = NULL;
}

static void test_handler_and_iocp_drain(void)
{
    g_pb_stop_thread_wait_ms  = 500;
    g_pb_stop_handler_wait_ms = 120;
    g_pb_stop_relay_wait_ms   = 500;

    CHECK(relay_pool_start());
    SOCKET c1 = INVALID_SOCKET, s1 = INVALID_SOCKET;
    SOCKET c2 = INVALID_SOCKET, s2 = INVALID_SOCKET;
    CHECK(make_tcp_pair(&c1, &s1) && make_tcp_pair(&c2, &s2));

    pb_lifecycle_test_set_running(NULL, NULL, NULL, NULL, NULL);

    FLOW_META m; ZeroMemory(&m, sizeof m); m.pid = GetCurrentProcessId(); m.rule_id = 55;
    CHECK(relay_start(s1, s2, &m));
    CHECK(g_active_relays == 1);

    /* Simulate an in-flight connection_handler thread: Stop() must abort the relay, keep IOCP alive, and return STOP_FAILED */
    InterlockedIncrement(&g_handler_threads);
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);
    CHECK(g_active_relays == 0);   /* relay itself was aborted and drained */

    /* Handler finishes -> retry Stop() closes IOCP cleanly and transitions to STOPPED */
    InterlockedDecrement(&g_handler_threads);
    CHECK(ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);

    closesocket(c1);
    closesocket(c2);
}

static void test_udp_assoc_stop_cancel(void)
{
    /* Point UDP config at a local listening TCP socket that never responds to SOCKS5 handshake / or unreachable port */
    SOCKET blackhole = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0}; int al = sizeof a;
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    bind(blackhole, (struct sockaddr *)&a, sizeof a);
    getsockname(blackhole, (struct sockaddr *)&a, &al);
    listen(blackhole, 4);

    g_local_udp_relay_port = pick_free_udp_port();
    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", ntohs(a.sin_port), "", "", FALSE);
    UINT32 rid = ProxyBridge_AddRule("*", "*", "*", "*", RULE_PROTOCOL_UDP, RULE_ACTION_PROXY, cfg, FALSE);
    CHECK(cfg > 0 && rid > 0);

    g_pb_stop_thread_wait_ms = 5000;
    running = TRUE;
    HANDLE hUdp = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(hUdp != NULL);
    pb_lifecycle_test_set_running(NULL, NULL, NULL, hUdp, NULL);

    Sleep(150);   /* let assoc_worker enter handshake against blackhole */
    ULONGLONG t0 = GetTickCount64();
    CHECK(ProxyBridge_Stop());
    ULONGLONG elapsed = GetTickCount64() - t0;
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CHECK(!pb_lifecycle_test_has_live_handles());
    CHECK(elapsed < 4500);

    ProxyBridge_DeleteRule(rid);
    ProxyBridge_DeleteProxyConfig(cfg);
    closesocket(blackhole);
}

static void test_repeated_and_concurrent(void)
{
    g_pb_stop_thread_wait_ms  = 1000;
    g_pb_stop_handler_wait_ms = 1000;
    g_pb_stop_relay_wait_ms   = 1000;

    /* 3 clean Start/Stop cycles with real local_proxy_server + cleanup_worker + IOCP pool */
    for (int i = 0; i < 3; i++)
    {
        g_local_relay_port = pick_free_tcp_port();
        CHECK(relay_pool_start());
        running = TRUE;
        HANDLE hPrx = CreateThread(NULL, 0, local_proxy_server, NULL, 0, NULL);
        HANDLE hCln = CreateThread(NULL, 0, cleanup_worker, NULL, 0, NULL);
        CHECK(hPrx != NULL && hCln != NULL);
        pb_lifecycle_test_set_running(NULL, hPrx, hCln, NULL, NULL);
        Sleep(50);
        CHECK(ProxyBridge_Stop());
        CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
        CHECK(!pb_lifecycle_test_has_live_handles());
    }

    /* Concurrent Stop() callers on a single running instance: exactly one wins and returns TRUE */
    running = TRUE;
    HANDLE hCln = CreateThread(NULL, 0, quick_worker, NULL, 0, NULL);
    pb_lifecycle_test_set_running(NULL, NULL, hCln, NULL, NULL);
    CONC_CTX ctx = { 0, 0 };
    HANDLE t[4];
    for (int i = 0; i < 4; i++) t[i] = CreateThread(NULL, 0, conc_stop_caller, &ctx, 0, NULL);
    WaitForMultipleObjects(4, t, TRUE, 5000);
    for (int i = 0; i < 4; i++) CloseHandle(t[i]);
    CHECK(ctx.stop_ok == 1);
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);

    /* Concurrent Start() while STOP_FAILED: all callers cleanly refused */
    g_stall_gate = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE hStall = CreateThread(NULL, 0, stallable_worker, g_stall_gate, 0, NULL);
    g_pb_stop_thread_wait_ms = 80;
    pb_lifecycle_test_set_running(hStall, NULL, NULL, NULL, NULL);
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);

    ctx.start_ok = 0;
    for (int i = 0; i < 4; i++) t[i] = CreateThread(NULL, 0, conc_start_caller, &ctx, 0, NULL);
    WaitForMultipleObjects(4, t, TRUE, 5000);
    for (int i = 0; i < 4; i++) CloseHandle(t[i]);
    CHECK(ctx.start_ok == 0 && pb_engine_get_state() == PB_ENGINE_STOP_FAILED);

    SetEvent(g_stall_gate);
    g_pb_stop_thread_wait_ms = 2000;
    CHECK(ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CloseHandle(g_stall_gate);
    g_stall_gate = NULL;
}

static void test_partial_init_rollback(void)
{
    /* When running without Administrator/WinDivert driver, ProxyBridge_Start() fails at WinDivertOpen
       and must roll back relay_pool, proxy_thread, cleanup_thread, udp_relay_thread, and fw_thread cleanly. */
    g_local_relay_port = pick_free_tcp_port();
    g_local_udp_relay_port = pick_free_udp_port();
    g_pb_stop_thread_wait_ms = 3000;
    g_pb_stop_fw_wait_ms     = 3000;
    g_pb_stop_relay_wait_ms  = 2000;

    BOOL started = ProxyBridge_Start();
    if (!started)
    {
        /* Non-elevated environment: verify complete rollback back to STOPPED with zero leaked handles */
        CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
        CHECK(!pb_lifecycle_test_has_live_handles());
        CHECK(!ProxyBridge_ApplicationRunning());
    }
    else
    {
        /* Elevated environment: engine actually started -> verify clean stop */
        CHECK(pb_engine_get_state() == PB_ENGINE_RUNNING);
        CHECK(ProxyBridge_Stop());
        CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
        CHECK(!pb_lifecycle_test_has_live_handles());
    }
}

int main(void)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    test_timeout_and_retry();
    test_handler_and_iocp_drain();
    test_udp_assoc_stop_cancel();
    test_repeated_and_concurrent();
    test_partial_init_rollback();
    WSACleanup();
    return pbtest_done("test_lifecycle");
}
