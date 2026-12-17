#ifndef PID_STATS_H
#define PID_STATS_H

#include <windows.h>
#include <stdint.h>

#define MAX_TRACKED_PIDS 128

typedef struct {
    DWORD pid;              // Process ID
    uint64_t tx_bytes;      // Cumulative sent payload bytes handed off to transport
    uint64_t rx_bytes;      // Cumulative received payload bytes handed off to app
    uint32_t rtt_ms;        // Latest proxy connection handshake latency (ms; not true network RTT)
    uint32_t active_conns;  // Current active proxied TCP connections + UDP sessions
} PidTrafficEntry;

typedef struct {
    uint32_t count;
    PidTrafficEntry entries[MAX_TRACKED_PIDS];
} PidStatsSnapshot;

#ifdef PROXYBRIDGE_EXPORTS

#define PID_STATS_IDLE_EVICT_MS 60000ULL

typedef struct __declspec(align(8)) {
    volatile LONG   pid;           // 0 = empty, >0 = active PID
    volatile LONG   rtt_ms;
    volatile LONG   active_conns;
    volatile LONG   retired;       // 1 = superseded on PID reuse while old sessions still draining
    volatile LONG64 tx_bytes;
    volatile LONG64 rx_bytes;
    volatile LONG64 last_active;
    UINT64          create_time;   // Windows process creation FILETIME (0 if unavailable/synthetic)
    UINT64          instance_id;   // unique monotonic token identifying this process instance slot
} PidStatsSlot;

#ifdef PID_STATS_IMPL
PidStatsSlot     g_pid_stats_table[MAX_TRACKED_PIDS];
LARGE_INTEGER    g_pid_stats_qpf;
SRWLOCK          g_pid_stats_lock = SRWLOCK_INIT;
ULONGLONG        g_pid_stats_idle_evict_ms = PID_STATS_IDLE_EVICT_MS;
volatile LONG64  g_pid_stats_next_inst = 0;
#else
extern PidStatsSlot     g_pid_stats_table[MAX_TRACKED_PIDS];
extern LARGE_INTEGER    g_pid_stats_qpf;
extern SRWLOCK          g_pid_stats_lock;
extern ULONGLONG        g_pid_stats_idle_evict_ms;
extern volatile LONG64  g_pid_stats_next_inst;
#endif

static __inline void pid_stats_add64(volatile LONG64 *dst, LONG64 val)
{
#if defined(_WIN64) && defined(_MSC_VER)
    InterlockedAdd64(dst, val);
#else
    InterlockedExchangeAdd64(dst, val);
#endif
}

static __inline UINT64 pid_stats_next_inst(void)
{
    UINT64 id = (UINT64)InterlockedIncrement64(&g_pid_stats_next_inst);
    return id ? id : (UINT64)InterlockedIncrement64(&g_pid_stats_next_inst);
}

static __inline UINT64 pid_stats_query_create_time(DWORD pid)
{
    if (pid == 0) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == NULL) return 0;
    FILETIME ct, et, kt, ut;
    UINT64 res = 0;
    if (GetProcessTimes(h, &ct, &et, &kt, &ut))
        res = (((UINT64)ct.dwHighDateTime) << 32) | (UINT64)ct.dwLowDateTime;
    CloseHandle(h);
    return res;
}

static __inline void pid_stats_reset(void)
{
    AcquireSRWLockExclusive(&g_pid_stats_lock);
    ZeroMemory(g_pid_stats_table, sizeof(g_pid_stats_table));
    QueryPerformanceFrequency(&g_pid_stats_qpf);
    ReleaseSRWLockExclusive(&g_pid_stats_lock);
}

static __inline LARGE_INTEGER pid_stats_now(void)
{
    LARGE_INTEGER t;
    t.QuadPart = 0;
    QueryPerformanceCounter(&t);
    return t;
}

// Caller MUST hold g_pid_stats_lock (shared or exclusive).
// Finds the current non-retired slot for `pid` (at most one exists per PID).
static __inline PidStatsSlot *pid_stats_find_locked(DWORD pid)
{
    if (pid == 0) return NULL;
    uint32_t start = ((uint32_t)pid * 2654435761u) & (MAX_TRACKED_PIDS - 1);
    for (uint32_t i = 0; i < MAX_TRACKED_PIDS; i++) {
        uint32_t idx = (start + i) & (MAX_TRACKED_PIDS - 1);
        PidStatsSlot *s = &g_pid_stats_table[idx];
        if (s->pid == (LONG)pid && s->retired == 0) return s;
    }
    return NULL;
}

// Caller MUST hold g_pid_stats_lock (shared or exclusive).
// When token != 0, matches the exact process-instance slot (even if retired, so late closes
// drain the retired slot's active_conns instead of touching a reused PID's fresh slot).
static __inline PidStatsSlot *pid_stats_find_by_token_locked(DWORD pid, UINT64 token)
{
    if (pid == 0) return NULL;
    if (token == 0) return pid_stats_find_locked(pid);
    uint32_t start = ((uint32_t)pid * 2654435761u) & (MAX_TRACKED_PIDS - 1);
    for (uint32_t i = 0; i < MAX_TRACKED_PIDS; i++) {
        uint32_t idx = (start + i) & (MAX_TRACKED_PIDS - 1);
        PidStatsSlot *s = &g_pid_stats_table[idx];
        if (s->pid == (LONG)pid && s->instance_id == token) return s;
    }
    return NULL;
}

static __inline void pid_stats_init_slot_locked(PidStatsSlot *s, DWORD pid, ULONGLONG now, UINT64 create_time)
{
    s->tx_bytes = 0;
    s->rx_bytes = 0;
    s->rtt_ms = 0;
    s->active_conns = 0;
    s->retired = 0;
    s->last_active = (LONG64)now;
    s->create_time = create_time;
    s->instance_id = pid_stats_next_inst();
    s->pid = (LONG)pid;
}

// Caller MUST hold g_pid_stats_lock EXCLUSIVELY.
// Guarantees at most one active (non-retired) slot per PID. On PID reuse (create_time changed):
//   - If old slot has active_conns <= 0: resets it in place with a fresh instance_id.
//   - If old slot still has active_conns > 0: marks old slot `retired = 1` (hidden from snapshots)
//     and allocates a fresh slot with a new instance_id for the new process so stale sessions from
//     the exited process cannot pollute bytes/RTT or decrement the new process's active_conns.
static __inline PidStatsSlot *pid_stats_ensure_slot_exclusive(DWORD pid, ULONGLONG now, UINT64 create_time)
{
    if (pid == 0) return NULL;
    PidStatsSlot *s = pid_stats_find_locked(pid);
    if (s != NULL) {
        if (create_time != 0 && s->create_time != 0 && s->create_time != create_time) {
            if (s->active_conns <= 0) {
                pid_stats_init_slot_locked(s, pid, now, create_time);
                return s;
            }
            // Old process still has unclosed proxy sessions: retire its slot and allocate a new one.
            s->retired = 1;
        } else {
            if (s->create_time == 0 && create_time != 0)
                s->create_time = create_time;
            return s;
        }
    }

    uint32_t start = ((uint32_t)pid * 2654435761u) & (MAX_TRACKED_PIDS - 1);
    // Pass 1: claim an empty slot
    for (uint32_t i = 0; i < MAX_TRACKED_PIDS; i++) {
        uint32_t idx = (start + i) & (MAX_TRACKED_PIDS - 1);
        PidStatsSlot *cand = &g_pid_stats_table[idx];
        if (cand->pid == 0) {
            pid_stats_init_slot_locked(cand, pid, now, create_time);
            return cand;
        }
    }

    // Pass 2: immediately reclaim any retired slot whose old sessions have all drained
    for (uint32_t i = 0; i < MAX_TRACKED_PIDS; i++) {
        PidStatsSlot *cand = &g_pid_stats_table[i];
        if (cand->pid > 0 && cand->retired != 0 && cand->active_conns <= 0) {
            pid_stats_init_slot_locked(cand, pid, now, create_time);
            return cand;
        }
    }

    // Pass 3: table full - recycle the oldest idle non-retired slot with 0 active connections
    PidStatsSlot *victim = NULL;
    ULONGLONG victim_age = 0;
    ULONGLONG min_idle = g_pid_stats_idle_evict_ms;
    for (uint32_t i = 0; i < MAX_TRACKED_PIDS; i++) {
        PidStatsSlot *cand = &g_pid_stats_table[i];
        if (cand->pid <= 0 || cand->active_conns > 0) continue;
        ULONGLONG last = (ULONGLONG)cand->last_active;
        if (now >= last && (now - last) >= min_idle) {
            ULONGLONG age = now - last;
            if (victim == NULL || age > victim_age) {
                victim = cand;
                victim_age = age;
            }
        }
    }
    if (victim != NULL) {
        pid_stats_init_slot_locked(victim, pid, now, create_time);
        return victim;
    }
    return NULL;
}

// Per-packet hot path: ZERO OpenProcess calls.
// When token != 0, updates only the exact non-retired process-instance slot (dropping late bytes
// from retired/evicted sessions so they never pollute a reused PID's fresh stats).
static __inline void pid_stats_add_bytes_tok(DWORD pid, UINT64 token, uint64_t tx, uint64_t rx)
{
    if (pid == 0 || (tx == 0 && rx == 0)) return;
    ULONGLONG now = GetTickCount64();

    AcquireSRWLockShared(&g_pid_stats_lock);
    PidStatsSlot *s = pid_stats_find_by_token_locked(pid, token);
    if (s != NULL) {
        if (s->retired == 0) {
            if (tx > 0) pid_stats_add64(&s->tx_bytes, (LONG64)tx);
            if (rx > 0) pid_stats_add64(&s->rx_bytes, (LONG64)rx);
            InterlockedExchange64(&s->last_active, (LONGLONG)now);
        }
        ReleaseSRWLockShared(&g_pid_stats_lock);
        return;
    }
    ReleaseSRWLockShared(&g_pid_stats_lock);

    if (token != 0) return;   // session's slot was evicted; do not credit a newer process instance

    UINT64 ct = pid_stats_query_create_time(pid);
    AcquireSRWLockExclusive(&g_pid_stats_lock);
    s = pid_stats_ensure_slot_exclusive(pid, now, ct);
    if (s != NULL) {
        if (tx > 0) s->tx_bytes += (LONG64)tx;
        if (rx > 0) s->rx_bytes += (LONG64)rx;
        s->last_active = (LONGLONG)now;
    }
    ReleaseSRWLockExclusive(&g_pid_stats_lock);
}

static __inline void pid_stats_add_bytes(DWORD pid, uint64_t tx, uint64_t rx)
{
    pid_stats_add_bytes_tok(pid, 0, tx, rx);
}

static __inline void pid_stats_record_rtt_tok(DWORD pid, UINT64 token, LARGE_INTEGER t0)
{
    if (pid == 0 || t0.QuadPart == 0) return;
    LARGE_INTEGER freq = g_pid_stats_qpf;
    if (freq.QuadPart <= 0) {
        QueryPerformanceFrequency(&freq);
        if (freq.QuadPart <= 0) return;
        g_pid_stats_qpf = freq;
    }
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    LONGLONG delta = t1.QuadPart - t0.QuadPart;
    if (delta < 0) delta = 0;
    uint32_t ms = (uint32_t)((delta * 1000LL + (freq.QuadPart / 2)) / freq.QuadPart);
    if (ms == 0 && delta > 0) ms = 1;
    ULONGLONG now = GetTickCount64();

    AcquireSRWLockShared(&g_pid_stats_lock);
    PidStatsSlot *s = pid_stats_find_by_token_locked(pid, token);
    if (s != NULL) {
        if (s->retired == 0) {
            InterlockedExchange(&s->rtt_ms, (LONG)ms);
            InterlockedExchange64(&s->last_active, (LONGLONG)now);
        }
        ReleaseSRWLockShared(&g_pid_stats_lock);
        return;
    }
    ReleaseSRWLockShared(&g_pid_stats_lock);

    if (token != 0) return;

    UINT64 ct = pid_stats_query_create_time(pid);
    AcquireSRWLockExclusive(&g_pid_stats_lock);
    s = pid_stats_ensure_slot_exclusive(pid, now, ct);
    if (s != NULL) {
        s->rtt_ms = (LONG)ms;
        s->last_active = (LONGLONG)now;
    }
    ReleaseSRWLockExclusive(&g_pid_stats_lock);
}

static __inline void pid_stats_record_rtt(DWORD pid, LARGE_INTEGER t0)
{
    pid_stats_record_rtt_tok(pid, 0, t0);
}

// Called once per TCP connection / UDP session open (never on per-packet hot path).
// Captures the process instance token into *out_token so all subsequent byte/RTT/close calls
// remain bound to this specific process instance even across Windows PID reuse.
static __inline void pid_stats_conn_open_ex(DWORD pid, UINT64 *out_token)
{
    if (out_token != NULL) *out_token = 0;
    if (pid == 0) return;
    ULONGLONG now = GetTickCount64();
    UINT64 ct = pid_stats_query_create_time(pid);

    AcquireSRWLockShared(&g_pid_stats_lock);
    PidStatsSlot *s = pid_stats_find_locked(pid);
    if (s != NULL && (ct == 0 || s->create_time == ct)) {
        InterlockedIncrement(&s->active_conns);
        InterlockedExchange64(&s->last_active, (LONGLONG)now);
        if (out_token != NULL) *out_token = s->instance_id;
        ReleaseSRWLockShared(&g_pid_stats_lock);
        return;
    }
    ReleaseSRWLockShared(&g_pid_stats_lock);

    AcquireSRWLockExclusive(&g_pid_stats_lock);
    s = pid_stats_ensure_slot_exclusive(pid, now, ct);
    if (s != NULL) {
        s->active_conns++;
        s->last_active = (LONGLONG)now;
        if (out_token != NULL) *out_token = s->instance_id;
    }
    ReleaseSRWLockExclusive(&g_pid_stats_lock);
}

static __inline void pid_stats_conn_open(DWORD pid)
{
    pid_stats_conn_open_ex(pid, NULL);
}

static __inline void pid_stats_conn_close_tok(DWORD pid, UINT64 token)
{
    if (pid == 0) return;
    ULONGLONG now = GetTickCount64();

    AcquireSRWLockShared(&g_pid_stats_lock);
    PidStatsSlot *s = pid_stats_find_by_token_locked(pid, token);
    if (s != NULL) {
        for (;;) {
            LONG cur = InterlockedCompareExchange(&s->active_conns, 0, 0);
            if (cur <= 0) break;
            if (InterlockedCompareExchange(&s->active_conns, cur - 1, cur) == cur) break;
        }
        InterlockedExchange64(&s->last_active, (LONGLONG)now);
    }
    ReleaseSRWLockShared(&g_pid_stats_lock);
}

static __inline void pid_stats_conn_close(DWORD pid)
{
    pid_stats_conn_close_tok(pid, 0);
}

static __inline BOOL pid_stats_snapshot(PidStatsSnapshot *out)
{
    if (out == NULL) return FALSE;
    ZeroMemory(out, sizeof(*out));
    uint32_t n = 0;
    AcquireSRWLockShared(&g_pid_stats_lock);
    for (int i = 0; i < MAX_TRACKED_PIDS && n < MAX_TRACKED_PIDS; i++) {
        PidStatsSlot *s = &g_pid_stats_table[i];
        LONG p = s->pid;
        if (p <= 0 || s->retired != 0) continue;
        LONG64 tx    = InterlockedCompareExchange64(&s->tx_bytes, 0, 0);
        LONG64 rx    = InterlockedCompareExchange64(&s->rx_bytes, 0, 0);
        LONG   rtt   = InterlockedCompareExchange(&s->rtt_ms, 0, 0);
        LONG   conns = InterlockedCompareExchange(&s->active_conns, 0, 0);
        if (tx <= 0 && rx <= 0 && conns <= 0 && rtt <= 0) continue;
        PidTrafficEntry *e = &out->entries[n++];
        e->pid          = (DWORD)p;
        e->tx_bytes     = tx > 0 ? (uint64_t)tx : 0;
        e->rx_bytes     = rx > 0 ? (uint64_t)rx : 0;
        e->rtt_ms       = rtt > 0 ? (uint32_t)rtt : 0;
        e->active_conns = conns > 0 ? (uint32_t)conns : 0;
    }
    ReleaseSRWLockShared(&g_pid_stats_lock);
    out->count = n;
    return TRUE;
}

#endif // PROXYBRIDGE_EXPORTS

#endif // PID_STATS_H
