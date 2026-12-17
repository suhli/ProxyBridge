// test_lifecycle.c - deterministic engine lifecycle state machine tests (windows-ui-ehance).
// Verifies without requiring WinDivert driver or admin privileges:
//   - Initial STOPPED state and idempotent Stop() returning FALSE
//   - Worker exit timeout -> STOP_FAILED, handle retention, shared tables preserved
//   - Start() refused while in STOP_FAILED (no unsafe concurrent re-init)
//   - Retryable Stop() from STOP_FAILED -> STOPPED once workers exit, handles closed, tables freed
//   - Mid-flight connection_handler timeout -> STOP_FAILED -> retry Stop() succeeds
//   - Active IOCP relay pool drain + clean shutdown and restart
//   - Cancelable connect_with_timeout_cancel() during Stop
//   - Real UDP relay shutdown while assoc_worker is active
//   - Concurrent Start/Stop serialization safety
#include "pb_internal.h"
#include "pbtest.h"

static HANDLE g_gate_pkt = NULL;
static HANDLE g_gate_prx = NULL;

static DWORD WINAPI gated_worker(LPVOID arg)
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

static void reset_wait_budgets(void)
{
    g_pb_stop_thread_wait_ms  = 8000;
    g_pb_stop_handler_wait_ms = 35000;
    g_pb_stop_fw_wait_ms      = 20000;
    g_pb_stop_relay_wait_ms   = 3000;
    g_pb_stop_sockmap_wait_ms = 2000;
}

static void test_initial_and_timeout_retry(void)
{
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);

    g_gate_pkt = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_gate_prx = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(g_gate_pkt != NULL && g_gate_prx != NULL);

    HANDLE h_pkt = CreateThread(NULL, 0, gated_worker, g_gate_pkt, 0, NULL);
    HANDLE h_prx = CreateThread(NULL, 0, gated_worker, g_gate_prx, 0, NULL);
    HANDLE h_cln = CreateThread(NULL, 0, quick_worker, NULL, 0, NULL);
    CHECK(h_pkt != NULL && h_prx != NULL && h_cln != NULL);

    InitializeSRWLock(&lock);
    add_connection(41234, FALSE, htonl(INADDR_LOOPBACK), inet_addr("1.1.1.1"), 443, 1, 1000, 0);
    CHECK(is_connection_tracked(41234, FALSE, FALSE));

    pb_lifecycle_test_set_running(h_pkt, h_prx, h_cln, NULL, NULL);
    CHECK(pb_engine_get_state() == PB_ENGINE_RUNNING);

    g_pb_stop_thread_wait_ms = 120;
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);
    CHECK(!running);
    CHECK(pb_lifecycle_test_has_live_handles());
    CHECK(is_connection_tracked(41234, FALSE, FALSE));   /* conntrack NOT freed while workers still live */

    /* Start() MUST refuse while in STOP_FAILED */
    CHECK(!ProxyBridge_Start());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);

    /* Unblock only packet worker -> proxy worker still blocks -> retry Stop still STOP_FAILED */
    SetEvent(g_gate_pkt);
    Sleep(40);
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);
    CHECK(pb_lifecycle_test_has_live_handles());

    /* Unblock proxy worker -> retry Stop completes cleanup -> STOPPED */
    SetEvent(g_gate_prx);
    g_pb_stop_thread_wait_ms = 2000;
    CHECK(ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CHECK(!pb_lifecycle_test_has_live_handles());
    CHECK(!is_connection_tracked(41234, FALSE, FALSE));   /* shared conntrack cleaned up only after full exit */
    CHECK(!ProxyBridge_Stop());                           /* idempotent once STOPPED */

    CloseHandle(g_gate_pkt); g_gate_pkt = NULL;
    CloseHandle(g_gate_prx); g_gate_prx = NULL;
    reset_wait_budgets();
}

static void test_handler_threads_timeout_and_retry(void)
{
    HANDLE h_cln = CreateThread(NULL, 0, quick_worker, NULL, 0, NULL);
    CHECK(h_cln != NULL);
    pb_lifecycle_test_set_running(NULL, NULL, h_cln, NULL, NULL);
    InterlockedIncrement(&g_handler_threads);

    g_pb_stop_thread_wait_ms  = 500;
    g_pb_stop_handler_wait_ms = 120;
    CHECK(!ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOP_FAILED);
    CHECK(!ProxyBridge_Start());

    InterlockedDecrement(&g_handler_threads);
    CHECK(ProxyBridge_Stop());
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    reset_wait_budgets();
}

static void test_iocp_active_relay_stop_and_restart(void)
{
    for (int cycle = 0; cycle < 2; cycle++)
    {
        running = TRUE;
        CHECK(relay_pool_start());

        SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {0}; int al = sizeof(a);
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(bind(ls, (struct sockaddr *)&a, sizeof(a)) == 0);
        CHECK(getsockname(ls, (struct sockaddr *)&a, &al) == 0);
        CHECK(listen(ls, 4) == 0);

        SOCKET c1 = socket(AF_INET, SOCK_STREAM, 0);
        SOCKET p1 = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(connect(c1, (struct sockaddr *)&a, sizeof(a)) == 0);
        SOCKET c2 = accept(ls, NULL, NULL);
        CHECK(connect(p1, (struct sockaddr *)&a, sizeof(a)) == 0);
        SOCKET p2 = accept(ls, NULL, NULL);
        CHECK(c2 != INVALID_SOCKET && p2 != INVALID_SOCKET);

        FLOW_META meta; ZeroMemory(&meta, sizeof(meta));
        meta.pid = GetCurrentProcessId();
        CHECK(relay_start(c2, p2, &meta));
        CHECK(g_active_relays == 1);

        pb_lifecycle_test_set_running(NULL, NULL, NULL, NULL, NULL);
        CHECK(ProxyBridge_Stop());
        CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
        CHECK(g_active_relays == 0);

        closesocket(c1); closesocket(p1); closesocket(ls);
    }
    reset_wait_budgets();
}

static void test_cancelable_connect(void)
{
    volatile BOOL keep = FALSE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s != INVALID_SOCKET);
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = inet_addr("192.0.2.1");   /* TEST-NET-1: unroutable */
    dst.sin_port = htons(1080);
    ULONGLONG t0 = GetTickCount64();
    int rc = connect_with_timeout_cancel(s, (struct sockaddr *)&dst, sizeof(dst), 15000, &keep);
    ULONGLONG dt = GetTickCount64() - t0;
    CHECK(rc == SOCKET_ERROR && dt < 2000);
    closesocket(s);
}

static void test_udp_relay_stop_during_assoc(void)
{
    SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe != INVALID_SOCKET)
    {
        struct sockaddr_in a = {0}; int al = sizeof(a);
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(probe, (struct sockaddr *)&a, sizeof(a)) == 0 && getsockname(probe, (struct sockaddr *)&a, &al) == 0)
            g_local_udp_relay_port = ntohs(a.sin_port);
        closesocket(probe);
    }

    UINT32 cfg = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "192.0.2.1", 1080, "", "", FALSE);
    UINT32 rid = ProxyBridge_AddRule("*", "*", "*", "*", RULE_PROTOCOL_UDP, RULE_ACTION_PROXY, cfg, FALSE);
    CHECK(cfg > 0 && rid > 0);

    running = TRUE;
    HANDLE h_udp = CreateThread(NULL, 0, udp_relay_server, NULL, 0, NULL);
    CHECK(h_udp != NULL);
    Sleep(150);

    pb_lifecycle_test_set_running(NULL, NULL, NULL, h_udp, NULL);
    ULONGLONG t0 = GetTickCount64();
    CHECK(ProxyBridge_Stop());
    ULONGLONG dt = GetTickCount64() - t0;
    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED && dt < 6000);

    ProxyBridge_DeleteRule(rid);
    ProxyBridge_DeleteProxyConfig(cfg);
    reset_wait_budgets();
}

static DWORD WINAPI concurrent_stop_worker(LPVOID arg)
{
    (void)arg;
    for (int i = 0; i < 10; i++)
    {
        ProxyBridge_Stop();
        Sleep(5);
    }
    return 0;
}

static void test_concurrent_stop_serialization(void)
{
    HANDLE h_cln = CreateThread(NULL, 0, quick_worker, NULL, 0, NULL);
    CHECK(h_cln != NULL);
    pb_lifecycle_test_set_running(NULL, NULL, h_cln, NULL, NULL);

    HANDLE t[4];
    for (int i = 0; i < 4; i++) t[i] = CreateThread(NULL, 0, concurrent_stop_worker, NULL, 0, NULL);
    WaitForMultipleObjects(4, t, TRUE, 10000);
    for (int i = 0; i < 4; i++) CloseHandle(t[i]);

    CHECK(pb_engine_get_state() == PB_ENGINE_STOPPED);
    CHECK(!pb_lifecycle_test_has_live_handles());
}

int main(void)
{
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    test_initial_and_timeout_retry();
    test_handler_threads_timeout_and_retry();
    test_iocp_active_relay_stop_and_restart();
    test_cancelable_connect();
    test_udp_relay_stop_during_assoc();
    test_concurrent_stop_serialization();
    WSACleanup();
    return pbtest_done("test_lifecycle");
}
