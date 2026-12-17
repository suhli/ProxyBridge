// test_pid_stats.c - unit & concurrency tests for pid_stats.h and TCP fallback stats (windows-ui-ehance).
#include "pb_internal.h"
#include "pbtest.h"
#include <stddef.h>

_Static_assert(sizeof(PidTrafficEntry) == 32, "PidTrafficEntry ABI size changed");
_Static_assert(offsetof(PidTrafficEntry, pid) == 0, "PidTrafficEntry.pid offset changed");
_Static_assert(offsetof(PidTrafficEntry, tx_bytes) == 8, "PidTrafficEntry.tx_bytes offset changed");
_Static_assert(offsetof(PidTrafficEntry, rx_bytes) == 16, "PidTrafficEntry.rx_bytes offset changed");
_Static_assert(offsetof(PidTrafficEntry, rtt_ms) == 24, "PidTrafficEntry.rtt_ms offset changed");
_Static_assert(offsetof(PidTrafficEntry, active_conns) == 28, "PidTrafficEntry.active_conns offset changed");
_Static_assert((offsetof(PidStatsSlot, tx_bytes) % 8) == 0 && (offsetof(PidStatsSlot, rx_bytes) % 8) == 0 &&
               (offsetof(PidStatsSlot, last_active) % 8) == 0, "PidStatsSlot 64-bit atomics must be 8-byte aligned");

static BOOL find_stat(const PidStatsSnapshot *snap, DWORD pid, PidTrafficEntry *out)
{
    for (uint32_t i = 0; i < snap->count; i++)
    {
        if (snap->entries[i].pid == pid) { *out = snap->entries[i]; return TRUE; }
    }
    return FALSE;
}

static void test_basic_and_underflow(void)
{
    pid_stats_reset();
    pid_stats_conn_open(1001);
    pid_stats_conn_open(1001);
    pid_stats_add_bytes(1001, 123, 456);
    pid_stats_add_bytes(1002, 77, 88);

    PidStatsSnapshot snap;
    PidTrafficEntry e1 = {0}, e2 = {0};
    CHECK(ProxyBridge_GetPidStats(&snap) && snap.count == 2);
    CHECK(find_stat(&snap, 1001, &e1) && e1.tx_bytes == 123 && e1.rx_bytes == 456 && e1.active_conns == 2);
    CHECK(find_stat(&snap, 1002, &e2) && e2.tx_bytes == 77 && e2.rx_bytes == 88 && e2.active_conns == 0);

    /* Extra closes must clamp at 0 and never underflow */
    for (int i = 0; i < 6; i++) pid_stats_conn_close(1001);
    CHECK(ProxyBridge_GetPidStats(&snap) && find_stat(&snap, 1001, &e1) && e1.active_conns == 0);
}

static void test_pid_reuse_detection(void)
{
    pid_stats_reset();
    DWORD self = GetCurrentProcessId();
    pid_stats_conn_open(self);
    pid_stats_add_bytes(self, 9000, 8000);
    pid_stats_conn_close(self);

    /* Simulate that the slot belonged to an older process instance with a different creation time */
    AcquireSRWLockExclusive(&g_pid_stats_lock);
    PidStatsSlot *s = pid_stats_find_locked(self);
    CHECK(s != NULL && s->create_time != 0);
    if (s) s->create_time ^= 0x12345678ull;
    ReleaseSRWLockExclusive(&g_pid_stats_lock);

    /* Opening a connection for the current process with active_conns == 0 detects PID reuse and resets stale counters */
    pid_stats_conn_open(self);
    PidStatsSnapshot snap;
    PidTrafficEntry e = {0};
    CHECK(ProxyBridge_GetPidStats(&snap) && find_stat(&snap, self, &e));
    CHECK(e.tx_bytes == 0 && e.rx_bytes == 0 && e.rtt_ms == 0 && e.active_conns == 1);
    pid_stats_conn_close(self);
}

static void test_pid_reuse_with_active_session(void)
{
    pid_stats_reset();
    DWORD self = GetCurrentProcessId();
    UINT64 tok1 = 0, tok2 = 0;

    /* Old process instance P1 opens a session and transfers traffic, still ACTIVE (not closed yet) */
    pid_stats_conn_open_ex(self, &tok1);
    CHECK(tok1 != 0);
    pid_stats_add_bytes_tok(self, tok1, 9000, 8000);

    /* Simulate Windows PID reuse: P1 exited (different create_time) while its proxy relay is still draining */
    AcquireSRWLockExclusive(&g_pid_stats_lock);
    PidStatsSlot *s1 = pid_stats_find_locked(self);
    CHECK(s1 != NULL && s1->create_time != 0 && s1->active_conns == 1);
    if (s1) s1->create_time ^= 0x55AA55AAull;
    ReleaseSRWLockExclusive(&g_pid_stats_lock);

    /* New process instance P2 opens a session under the reused numeric PID */
    pid_stats_conn_open_ex(self, &tok2);
    CHECK(tok2 != 0 && tok2 != tok1);

    /* Snapshot MUST show only P2 (zero duplicate PIDs) with clean fresh counters */
    PidStatsSnapshot snap;
    PidTrafficEntry e = {0};
    CHECK(ProxyBridge_GetPidStats(&snap));
    int self_rows = 0;
    for (uint32_t i = 0; i < snap.count; i++) if (snap.entries[i].pid == self) self_rows++;
    CHECK(self_rows == 1);
    CHECK(find_stat(&snap, self, &e) && e.tx_bytes == 0 && e.rx_bytes == 0 && e.rtt_ms == 0 && e.active_conns == 1);

    /* Stale P1 session delivers late bytes, RTT, and close using tok1 -> MUST NOT pollute P2! */
    LARGE_INTEGER t0 = pid_stats_now();
    Sleep(2);
    pid_stats_add_bytes_tok(self, tok1, 7777, 8888);
    pid_stats_record_rtt_tok(self, tok1, t0);
    pid_stats_conn_close_tok(self, tok1);

    CHECK(ProxyBridge_GetPidStats(&snap) && find_stat(&snap, self, &e));
    CHECK(e.tx_bytes == 0 && e.rx_bytes == 0 && e.rtt_ms == 0 && e.active_conns == 1);

    /* Verify P1's retired slot drained to active_conns == 0 so it can be reclaimed immediately */
    AcquireSRWLockShared(&g_pid_stats_lock);
    PidStatsSlot *s1_after = pid_stats_find_by_token_locked(self, tok1);
    CHECK(s1_after != NULL && s1_after->retired == 1 && s1_after->active_conns == 0);
    ReleaseSRWLockShared(&g_pid_stats_lock);

    /* P2's own traffic and close work accurately */
    pid_stats_add_bytes_tok(self, tok2, 111, 222);
    pid_stats_conn_close_tok(self, tok2);
    CHECK(ProxyBridge_GetPidStats(&snap) && find_stat(&snap, self, &e));
    CHECK(e.tx_bytes == 111 && e.rx_bytes == 222 && e.rtt_ms == 0 && e.active_conns == 0);
}

static void test_table_full_eviction(void)
{
    pid_stats_reset();
    g_pid_stats_idle_evict_ms = 50;

    /* Fill all 128 slots: first 120 active (pinned), last 8 idle */
    for (DWORD i = 0; i < MAX_TRACKED_PIDS; i++)
    {
        DWORD pid = 20000 + i;
        if (i < 120) pid_stats_conn_open(pid);
        pid_stats_add_bytes(pid, 100 + i, 50);
    }

    /* Before idle TTL elapses, a 129th PID cannot evict anyone */
    pid_stats_add_bytes(30001, 555, 0);
    PidStatsSnapshot snap;
    PidTrafficEntry e = {0};
    CHECK(ProxyBridge_GetPidStats(&snap) && snap.count == MAX_TRACKED_PIDS && !find_stat(&snap, 30001, &e));

    /* After idle TTL elapses, the 129th PID cleanly evicts an idle slot (active_conns == 0) with fresh counters */
    Sleep(80);
    pid_stats_add_bytes(30001, 555, 111);
    CHECK(ProxyBridge_GetPidStats(&snap) && snap.count == MAX_TRACKED_PIDS);
    CHECK(find_stat(&snap, 30001, &e) && e.tx_bytes == 555 && e.rx_bytes == 111 && e.active_conns == 0);
    /* Every active pinned PID (20000..20119) MUST still be intact */
    for (DWORD i = 0; i < 120; i++)
    {
        CHECK(find_stat(&snap, 20000 + i, &e) && e.active_conns == 1 && e.tx_bytes == 100 + i);
    }
    g_pid_stats_idle_evict_ms = PID_STATS_IDLE_EVICT_MS;
}

static void test_tcp_fallback_transfer_stats(void)
{
    pid_stats_reset();
    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0}; int al = sizeof(a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(ls, (struct sockaddr *)&a, sizeof(a)) == 0);
    CHECK(getsockname(ls, (struct sockaddr *)&a, &al) == 0);
    CHECK(listen(ls, 4) == 0);

    SOCKET app_end = socket(AF_INET, SOCK_STREAM, 0);
    SOCKET prx_end = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(app_end, (struct sockaddr *)&a, sizeof(a)) == 0);
    SOCKET srv_app = accept(ls, NULL, NULL);
    CHECK(connect(prx_end, (struct sockaddr *)&a, sizeof(a)) == 0);
    SOCKET srv_prx = accept(ls, NULL, NULL);

    TRANSFER_CONFIG *tc = (TRANSFER_CONFIG *)malloc(sizeof(TRANSFER_CONFIG));
    CHECK(tc != NULL);
    UINT64 tok = 0;
    pid_stats_conn_open_ex(44444, &tok);
    tc->from_socket = srv_app;
    tc->to_socket   = srv_prx;
    tc->pid         = 44444;
    tc->stats_token = tok;

    HANDLE th = CreateThread(NULL, 0, transfer_handler, tc, 0, NULL);
    CHECK(th != NULL);

    /* Send 10 bytes upload (app -> proxy) and 15 bytes download (proxy -> app) */
    CHECK(send(app_end, "0123456789", 10, 0) == 10);
    char buf[32] = {0};
    CHECK(recv_n(prx_end, buf, 10) == 10 && memcmp(buf, "0123456789", 10) == 0);
    CHECK(send(prx_end, "ABCDEFGHIJKLMNO", 15, 0) == 15);
    CHECK(recv_n(app_end, buf, 15) == 15 && memcmp(buf, "ABCDEFGHIJKLMNO", 15) == 0);

    shutdown(app_end, SD_BOTH);
    shutdown(prx_end, SD_BOTH);
    CHECK(WaitForSingleObject(th, 5000) == WAIT_OBJECT_0);
    CloseHandle(th);
    pid_stats_conn_close_tok(44444, tok);

    PidStatsSnapshot snap;
    PidTrafficEntry e = {0};
    CHECK(ProxyBridge_GetPidStats(&snap) && find_stat(&snap, 44444, &e));
    CHECK(e.tx_bytes == 10 && e.rx_bytes == 15 && e.active_conns == 0);

    closesocket(app_end); closesocket(prx_end); closesocket(ls);
}

static volatile LONG g_stress_stop = 0;

static DWORD WINAPI pid_writer_pinned(LPVOID arg)
{
    DWORD pid = (DWORD)(uintptr_t)arg;
    for (int i = 0; i < 3000; i++)
    {
        LARGE_INTEGER t0 = pid_stats_now();
        pid_stats_conn_open(pid);
        pid_stats_add_bytes(pid, 11, 22);
        pid_stats_record_rtt(pid, t0);
        pid_stats_conn_close(pid);
    }
    return 0;
}

static DWORD WINAPI pid_writer_churn(LPVOID arg)
{
    DWORD base = (DWORD)(uintptr_t)arg;
    for (int i = 0; i < 600; i++)
    {
        /* Deliberately overlap PIDs across churn threads to test duplicate-slot prevention */
        DWORD pid = base + (DWORD)(i % 60);
        pid_stats_add_bytes(pid, 5, 7);
    }
    return 0;
}

static DWORD WINAPI pid_reader(LPVOID arg)
{
    (void)arg;
    PidStatsSnapshot snap;
    while (!InterlockedCompareExchange(&g_stress_stop, 0, 0))
    {
        if (!ProxyBridge_GetPidStats(&snap)) { InterlockedExchange(&g_stress_stop, 2); break; }
        /* Assert ZERO duplicate PIDs and ZERO underflow in every snapshot */
        for (uint32_t i = 0; i < snap.count; i++)
        {
            if (snap.entries[i].active_conns > 1000000u)
                InterlockedExchange(&g_stress_stop, 3);
            for (uint32_t j = i + 1; j < snap.count; j++)
                if (snap.entries[i].pid == snap.entries[j].pid)
                    InterlockedExchange(&g_stress_stop, 4);
        }
    }
    return 0;
}

static void test_concurrency_stress(void)
{
    pid_stats_reset();
    g_pid_stats_idle_evict_ms = 10;
    /* Keep pinned PIDs 60001 and 60002 active throughout so they are never evicted */
    pid_stats_conn_open(60001);
    pid_stats_conn_open(60002);

    InterlockedExchange(&g_stress_stop, 0);
    HANDLE wt[6], rt[2];
    wt[0] = CreateThread(NULL, 0, pid_writer_pinned, (LPVOID)(uintptr_t)60001, 0, NULL);
    wt[1] = CreateThread(NULL, 0, pid_writer_pinned, (LPVOID)(uintptr_t)60001, 0, NULL);
    wt[2] = CreateThread(NULL, 0, pid_writer_pinned, (LPVOID)(uintptr_t)60002, 0, NULL);
    wt[3] = CreateThread(NULL, 0, pid_writer_pinned, (LPVOID)(uintptr_t)60002, 0, NULL);
    wt[4] = CreateThread(NULL, 0, pid_writer_churn,  (LPVOID)(uintptr_t)70000, 0, NULL);
    wt[5] = CreateThread(NULL, 0, pid_writer_churn,  (LPVOID)(uintptr_t)70000, 0, NULL);
    rt[0] = CreateThread(NULL, 0, pid_reader, NULL, 0, NULL);
    rt[1] = CreateThread(NULL, 0, pid_reader, NULL, 0, NULL);

    WaitForMultipleObjects(6, wt, TRUE, 15000);
    LONG err = InterlockedCompareExchange(&g_stress_stop, 1, 0);
    WaitForMultipleObjects(2, rt, TRUE, 15000);
    for (int i = 0; i < 6; i++) CloseHandle(wt[i]);
    CloseHandle(rt[0]); CloseHandle(rt[1]);

    pid_stats_conn_close(60001);
    pid_stats_conn_close(60002);
    g_pid_stats_idle_evict_ms = PID_STATS_IDLE_EVICT_MS;

    CHECK(err == 0);
    PidStatsSnapshot snap;
    PidTrafficEntry e1 = {0}, e2 = {0};
    CHECK(ProxyBridge_GetPidStats(&snap));
    CHECK(find_stat(&snap, 60001, &e1) && e1.tx_bytes == 66000 && e1.rx_bytes == 132000 && e1.active_conns == 0);
    CHECK(find_stat(&snap, 60002, &e2) && e2.tx_bytes == 66000 && e2.rx_bytes == 132000 && e2.active_conns == 0);
}

int main(void)
{
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    test_basic_and_underflow();
    test_pid_reuse_detection();
    test_pid_reuse_with_active_session();
    test_table_full_eviction();
    test_tcp_fallback_transfer_stats();
    test_concurrency_stress();
    WSACleanup();
    return pbtest_done("test_pid_stats");
}
