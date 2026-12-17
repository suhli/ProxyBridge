#include "pb_internal.h"

// Connection tracking: the connection table and logged connections.

static volatile LONG64 g_conntrack_flow_seq = 0;

static UINT64 next_flow_id(void)
{
    UINT64 id = (UINT64)InterlockedIncrement64(&g_conntrack_flow_seq);
    return id ? id : (UINT64)InterlockedIncrement64(&g_conntrack_flow_seq);
}

void add_connection(UINT16 src_port, BOOL is_udp, UINT32 src_ip, UINT32 dest_ip, UINT16 dest_port, UINT32 proxy_config_id, DWORD pid, UINT32 rule_id)
{
    LONG rgen = (rule_id != 0 && rule_id == g_tl_rule_id && g_tl_rule_gen != 0) ? g_tl_rule_gen : application_rule_gen(rule_id);
    UINT64 ep_id = 0;
    LONG sgen = 0;
    if (is_udp)
    {
        UINT8 ip4[16] = {0};
        memcpy(ip4, &src_ip, 4);
        if (!sockmap_udp_lookup(src_port, FALSE, ip4, NULL, &ep_id, &sgen))
            sgen = sockmap_udp_port_gen(src_port, FALSE);
    }
    AcquireSRWLockExclusive(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *existing = connection_hash_table[hash];

    // Match on (port, protocol, family): a TCP and a UDP flow - or an IPv4 and an
    // IPv6 flow - may legitimately share a numeric local port at the same time.
    while (existing != NULL) {
        if (existing->src_port == src_port && existing->is_udp == is_udp && !existing->is_ipv6) {
            BOOL same_udp_socket_retarget = is_udp && ep_id != 0 &&
                existing->endpoint_id == ep_id && existing->sock_gen == sgen &&
                existing->src_ip == src_ip && existing->pid == pid &&
                existing->rule_id == rule_id && existing->rule_gen == rgen &&
                existing->proxy_config_id == proxy_config_id;
            existing->is_ipv6 = FALSE;
            existing->pid = pid;
            existing->rule_id = rule_id;
            existing->rule_gen = rgen;
            existing->src_ip = src_ip;
            existing->orig_dest_ip = dest_ip;
            existing->orig_dest_port = dest_port;
            existing->proxy_config_id = proxy_config_id;
            existing->is_tracked = TRUE;
            existing->fin_flags = 0;
            existing->policy_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
            existing->endpoint_id = ep_id;
            existing->sock_gen = sgen;
            if (!same_udp_socket_retarget)
            {
                existing->flow_id = next_flow_id();
                InterlockedExchange64(&existing->up_bytes, 0);
                InterlockedExchange64(&existing->down_bytes, 0);
            }
            existing->last_activity = GetTickCount64();
            ReleaseSRWLockExclusive(&lock);
            return;
        }
        existing = existing->next;
    }

    CONNECTION_INFO *conn = (CONNECTION_INFO *)calloc(1, sizeof(CONNECTION_INFO));
    if (conn == NULL) {
        ReleaseSRWLockExclusive(&lock);
        return;
    }

    conn->src_port = src_port;
    conn->is_udp = is_udp;
    conn->pid = pid;
    conn->rule_id = rule_id;
    conn->rule_gen = rgen;
    conn->src_ip = src_ip;
    conn->orig_dest_ip = dest_ip;
    conn->orig_dest_port = dest_port;
    conn->proxy_config_id = proxy_config_id;
    conn->is_tracked = TRUE;
    conn->is_ipv6 = FALSE;
    conn->policy_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
    conn->endpoint_id = ep_id;
    conn->sock_gen = sgen;
    conn->flow_id = next_flow_id();
    conn->last_activity = GetTickCount64();

    conn->next = connection_hash_table[hash];
    connection_hash_table[hash] = conn;
    ReleaseSRWLockExclusive(&lock);
}

void add_connection_v6(UINT16 src_port, BOOL is_udp, const UINT8 src_ip6[16], const UINT8 dest_ip6[16], UINT16 dest_port, UINT32 proxy_config_id, DWORD pid, UINT32 rule_id)
{
    LONG rgen = (rule_id != 0 && rule_id == g_tl_rule_id && g_tl_rule_gen != 0) ? g_tl_rule_gen : application_rule_gen(rule_id);
    UINT64 ep_id = 0;
    LONG sgen = 0;
    if (is_udp)
    {
        if (!sockmap_udp_lookup(src_port, TRUE, src_ip6, NULL, &ep_id, &sgen))
            sgen = sockmap_udp_port_gen(src_port, TRUE);
    }
    AcquireSRWLockExclusive(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *existing = connection_hash_table[hash];

    while (existing != NULL) {
        if (existing->src_port == src_port && existing->is_udp == is_udp && existing->is_ipv6) {
            BOOL same_udp_socket_retarget = is_udp && ep_id != 0 &&
                existing->endpoint_id == ep_id && existing->sock_gen == sgen &&
                memcmp(existing->src_ip6, src_ip6, 16) == 0 && existing->pid == pid &&
                existing->rule_id == rule_id && existing->rule_gen == rgen &&
                existing->proxy_config_id == proxy_config_id;
            existing->is_ipv6 = TRUE;
            existing->pid = pid;
            existing->rule_id = rule_id;
            existing->rule_gen = rgen;
            memcpy(existing->src_ip6, src_ip6, 16);
            memcpy(existing->orig_dest_ip6, dest_ip6, 16);
            existing->orig_dest_port = dest_port;
            existing->proxy_config_id = proxy_config_id;
            existing->is_tracked = TRUE;
            existing->fin_flags = 0;
            existing->policy_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
            existing->endpoint_id = ep_id;
            existing->sock_gen = sgen;
            if (!same_udp_socket_retarget)
            {
                existing->flow_id = next_flow_id();
                InterlockedExchange64(&existing->up_bytes, 0);
                InterlockedExchange64(&existing->down_bytes, 0);
            }
            existing->last_activity = GetTickCount64();
            ReleaseSRWLockExclusive(&lock);
            return;
        }
        existing = existing->next;
    }

    CONNECTION_INFO *conn = (CONNECTION_INFO *)calloc(1, sizeof(CONNECTION_INFO));
    if (conn == NULL) {
        ReleaseSRWLockExclusive(&lock);
        return;
    }

    conn->src_port = src_port;
    conn->is_udp = is_udp;
    conn->pid = pid;
    conn->rule_id = rule_id;
    conn->rule_gen = rgen;
    conn->src_ip = 0;
    conn->orig_dest_ip = 0;
    conn->is_ipv6 = TRUE;
    memcpy(conn->src_ip6, src_ip6, 16);
    memcpy(conn->orig_dest_ip6, dest_ip6, 16);
    conn->orig_dest_port = dest_port;
    conn->proxy_config_id = proxy_config_id;
    conn->is_tracked = TRUE;
    conn->policy_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
    conn->endpoint_id = ep_id;
    conn->sock_gen = sgen;
    conn->flow_id = next_flow_id();
    conn->last_activity = GetTickCount64();
    conn->next = connection_hash_table[hash];
    connection_hash_table[hash] = conn;
    ReleaseSRWLockExclusive(&lock);
}

BOOL get_connection_full_v6(UINT16 src_port, BOOL is_udp, UINT8 dest_ip6[16], UINT16 *dest_port, UINT32 *proxy_config_id)
{
    return get_connection_full_v6_x(src_port, is_udp, dest_ip6, dest_port, proxy_config_id, NULL, NULL, 0);
}

BOOL get_connection_full_v6_x(UINT16 src_port, BOOL is_udp, UINT8 dest_ip6[16], UINT16 *dest_port, UINT32 *proxy_config_id, DWORD *pid, UINT32 *rule_id, UINT32 acct_up)
{
    BOOL found = FALSE;
    AcquireSRWLockShared(&lock);
    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];
    while (conn != NULL) {
        if (conn->src_port == src_port && conn->is_udp == is_udp && conn->is_ipv6) {
            memcpy(dest_ip6, conn->orig_dest_ip6, 16);
            *dest_port = conn->orig_dest_port;
            if (proxy_config_id != NULL) *proxy_config_id = conn->proxy_config_id;
            if (pid != NULL) *pid = conn->pid;
            if (rule_id != NULL) *rule_id = conn->rule_id;
            if (acct_up) InterlockedExchangeAdd64(&conn->up_bytes, (LONG64)acct_up);
            InterlockedExchange64((LONGLONG volatile*)&conn->last_activity, (LONGLONG)GetTickCount64());
            found = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);
    return found;
}

BOOL udp_flow_get(UINT16 port, BOOL is_ipv6, UINT32 up, UINT32 down, UINT32 *proxy_config_id, DWORD *pid, UINT32 *rule_id, LONG *rule_gen, UINT64 *flow_id, UINT64 *endpoint_id, LONG *sock_gen, UINT8 app_ip[16])
{
    BOOL found = FALSE;
    AcquireSRWLockShared(&lock);
    for (CONNECTION_INFO *c = connection_hash_table[port % CONNECTION_HASH_SIZE]; c != NULL; c = c->next)
    {
        if (c->src_port != port || !c->is_udp || !c->is_ipv6 != !is_ipv6) continue;
        if (proxy_config_id != NULL) *proxy_config_id = c->proxy_config_id;
        if (pid != NULL) *pid = c->pid;
        if (rule_id != NULL) *rule_id = c->rule_id;
        if (rule_gen != NULL) *rule_gen = c->rule_gen;
        if (flow_id != NULL) *flow_id = c->flow_id;
        if (endpoint_id != NULL) *endpoint_id = c->endpoint_id;
        if (sock_gen != NULL) *sock_gen = c->sock_gen;
        if (app_ip != NULL) { if (is_ipv6) memcpy(app_ip, c->src_ip6, 16); else memcpy(app_ip, &c->src_ip, 4); }
        if (up) InterlockedExchangeAdd64(&c->up_bytes, (LONG64)up);
        if (down) InterlockedExchangeAdd64(&c->down_bytes, (LONG64)down);
        InterlockedExchange64((LONGLONG volatile*)&c->last_activity, (LONGLONG)GetTickCount64());
        found = TRUE;
        break;
    }
    ReleaseSRWLockShared(&lock);
    return found;
}

BOOL udp_flow_is_alive(UINT16 port, BOOL is_ipv6, UINT64 flow_id, DWORD pid, UINT64 endpoint_id, const UINT8 app_ip[16])
{
    BOOL alive = FALSE;
    int ip_len = is_ipv6 ? 16 : 4;
    AcquireSRWLockShared(&lock);
    for (CONNECTION_INFO *c = connection_hash_table[port % CONNECTION_HASH_SIZE]; c != NULL; c = c->next)
    {
        if (c->src_port != port || !c->is_udp || !c->is_ipv6 != !is_ipv6) continue;
        BOOL ip_ok = (app_ip == NULL) ||
                     (is_ipv6 ? memcmp(c->src_ip6, app_ip, 16) == 0 : memcmp(&c->src_ip, app_ip, (size_t)ip_len) == 0);
        if (c->flow_id == flow_id && c->pid == pid && c->endpoint_id == endpoint_id && ip_ok)
            alive = TRUE;
        break;
    }
    ReleaseSRWLockShared(&lock);
    return alive;
}

void udp_conntrack_invalidate_socket(UINT16 port, BOOL is_ipv6, const UINT8 local_ip[16], BOOL is_wildcard, UINT64 endpoint_id, BOOL is_close)
{
    int hash = port % CONNECTION_HASH_SIZE;
    AcquireSRWLockExclusive(&lock);
    CONNECTION_INFO **pp = &connection_hash_table[hash];
    while (*pp != NULL)
    {
        CONNECTION_INFO *c = *pp;
        if (c->src_port == port && c->is_udp && !c->is_ipv6 == !is_ipv6)
        {
            BOOL ip_overlap = is_wildcard || local_ip == NULL ||
                (is_ipv6 ? memcmp(c->src_ip6, local_ip, 16) == 0 : memcmp(&c->src_ip, local_ip, 4) == 0);
            BOOL evict = FALSE;
            if (is_close)
            {
                if (endpoint_id != 0 && c->endpoint_id != 0)
                    evict = (c->endpoint_id == endpoint_id);
                else
                    evict = ip_overlap;
            }
            else
            {
                // New BIND/CONNECT on this port: evict any prior socket's conntrack entry.
                if (endpoint_id != 0 && c->endpoint_id != 0)
                    evict = (c->endpoint_id != endpoint_id) && ip_overlap;
                else
                    evict = ip_overlap;
            }
            if (evict)
            {
                *pp = c->next;
                free(c);
                continue;
            }
        }
        pp = &(*pp)->next;
    }
    ReleaseSRWLockExclusive(&lock);
}

BOOL udp_flow_acct(UINT16 port, BOOL is_ipv6, UINT64 flow_id, UINT32 up, UINT32 down)
{
    BOOL found = FALSE;
    AcquireSRWLockShared(&lock);
    for (CONNECTION_INFO *c = connection_hash_table[port % CONNECTION_HASH_SIZE]; c != NULL; c = c->next)
    {
        if (c->src_port != port || !c->is_udp || !c->is_ipv6 != !is_ipv6) continue;
        if (flow_id != 0 && c->flow_id != flow_id) break;   // port was reused by a newer flow
        if (up) InterlockedExchangeAdd64(&c->up_bytes, (LONG64)up);
        if (down) InterlockedExchangeAdd64(&c->down_bytes, (LONG64)down);
        InterlockedExchange64((LONGLONG volatile*)&c->last_activity, (LONGLONG)GetTickCount64());
        found = TRUE;
        break;
    }
    ReleaseSRWLockShared(&lock);
    return found;
}

LONG conntrack_get_rule_gen(UINT16 src_port, BOOL is_udp, BOOL is_ipv6)
{
    LONG rgen = 0;
    AcquireSRWLockShared(&lock);
    for (CONNECTION_INFO *c = connection_hash_table[src_port % CONNECTION_HASH_SIZE]; c != NULL; c = c->next)
    {
        if (c->src_port == src_port && c->is_udp == is_udp && !c->is_ipv6 == !is_ipv6)
        {
            rgen = c->rule_gen;
            break;
        }
    }
    ReleaseSRWLockShared(&lock);
    return rgen;
}

// ---- UDP flow validation + direct-decision cache (see pb_internal.h) ----
BOOL udp_flow_validate(UINT16 src_port, BOOL is_ipv6, UINT32 src_ip, const UINT8 src_ip6[16], UINT32 dest_ip, const UINT8 dest_ip6[16], UINT16 dest_port)
{
    ULONGLONG now = GetTickCount64();
    LONG cur_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
    int hash = src_port % CONNECTION_HASH_SIZE;
    BOOL found = FALSE, same_src = FALSE, same_dest = FALSE, stale_policy_or_idle = FALSE;
    DWORD pid = 0; UINT64 ep_id = 0; LONG sgen = 0;
    UINT8 src_bytes[16] = {0};
    if (is_ipv6) { if (src_ip6) memcpy(src_bytes, src_ip6, 16); }
    else         { memcpy(src_bytes, &src_ip, 4); }

    AcquireSRWLockShared(&lock);
    CONNECTION_INFO *c = connection_hash_table[hash];
    while (c != NULL && !(c->src_port == src_port && c->is_udp && c->is_ipv6 == is_ipv6)) c = c->next;
    if (c != NULL)
    {
        found = TRUE;
        pid = c->pid;
        ep_id = c->endpoint_id;
        sgen = c->sock_gen;
        same_src = is_ipv6 ? (src_ip6 != NULL && memcmp(c->src_ip6, src_ip6, 16) == 0) : (c->src_ip == src_ip);
        same_dest = (c->orig_dest_port == dest_port) &&
                    (is_ipv6 ? (dest_ip6 != NULL && memcmp(c->orig_dest_ip6, dest_ip6, 16) == 0) : c->orig_dest_ip == dest_ip);
        stale_policy_or_idle = (c->policy_gen != cur_gen) ||
                               (c->last_activity < now && now - c->last_activity > UDP_REEVAL_IDLE_MS);
        if (same_src && same_dest && !stale_policy_or_idle)
            InterlockedExchange64((LONGLONG volatile*)&c->last_activity, (LONGLONG)now);
    }
    ReleaseSRWLockShared(&lock);
    if (!found) return FALSE;

    BOOL sock_ok = sockmap_udp_is_valid(src_port, is_ipv6, src_bytes, pid, ep_id, sgen);
    if (same_src && same_dest && !stale_policy_or_idle && sock_ok)
        return TRUE;

    // On destination retarget for the SAME live socket (same_src && sock_ok && !stale_policy_or_idle),
    // return FALSE WITHOUT evicting so ProxyBridge.c re-evaluates rules/overrides for the new target.
    if (same_src && !same_dest && !stale_policy_or_idle && sock_ok)
        return FALSE;

    // Policy changed, idle expired, local IP changed, or socket closed/reused: evict the stale entry.
    AcquireSRWLockExclusive(&lock);
    CONNECTION_INFO **pp = &connection_hash_table[hash];
    while (*pp != NULL && !((*pp)->src_port == src_port && (*pp)->is_udp && (*pp)->is_ipv6 == is_ipv6)) pp = &(*pp)->next;
    c = *pp;
    if (c != NULL)
    {
        BOOL cur_same_src = is_ipv6 ? (src_ip6 != NULL && memcmp(c->src_ip6, src_ip6, 16) == 0) : (c->src_ip == src_ip);
        BOOL cur_stale = (c->policy_gen != cur_gen) ||
                         (c->last_activity < now && now - c->last_activity > UDP_REEVAL_IDLE_MS) ||
                         !cur_same_src || !sock_ok;
        if (cur_stale)
        {
            *pp = c->next;
            free(c);
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return FALSE;
}

#define UDP_DIRECT_SLOTS 4096
typedef struct {
    UINT8  src[16];
    UINT8  dst[16];
    UINT16 sp, dp;
    BOOL   v6;
    DWORD  until;
    LONG   gen;
    LONG   sock_gen;
    UINT64 endpoint_id;
} UDP_DIRECT_ENTRY;
static UDP_DIRECT_ENTRY g_udp_direct[UDP_DIRECT_SLOTS];

static UDP_DIRECT_ENTRY *udp_direct_slot(BOOL v6, const void *src, const void *dst, UINT16 sp, UINT16 dp, UINT8 skey[16], UINT8 dkey[16])
{
    memset(skey, 0, 16);
    memset(dkey, 0, 16);
    int len = v6 ? 16 : 4;
    if (src) memcpy(skey, src, (size_t)len);
    if (dst) memcpy(dkey, dst, (size_t)len);
    UINT32 h = ((UINT32)sp << 16) ^ dp ^ (v6 ? 0x9E3779B9u : 0);
    for (int i = 0; i < 16; i++) h = h * 31u + skey[i];
    for (int i = 0; i < 16; i++) h = h * 31u + dkey[i];
    return &g_udp_direct[h % UDP_DIRECT_SLOTS];
}

BOOL udp_direct_cached(BOOL is_ipv6, const void *src, const void *dst, UINT16 src_port, UINT16 dst_port)
{
    UINT8 skey[16], dkey[16];
    LONG cur_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
    LONG cur_sgen = sockmap_udp_port_gen(src_port, is_ipv6);
    UDP_DIRECT_ENTRY *e = udp_direct_slot(is_ipv6, src, dst, src_port, dst_port, skey, dkey);
    if (e->until == 0 || e->gen != cur_gen || e->sock_gen != cur_sgen ||
        e->sp != src_port || e->dp != dst_port || e->v6 != is_ipv6 ||
        memcmp(e->src, skey, 16) != 0 || memcmp(e->dst, dkey, 16) != 0 ||
        (int)(e->until - GetTickCount()) <= 0)
        return FALSE;
    return sockmap_udp_is_valid(src_port, is_ipv6, skey, 0, e->endpoint_id, e->sock_gen);
}

void udp_direct_remember(BOOL is_ipv6, const void *src, const void *dst, UINT16 src_port, UINT16 dst_port)
{
    UINT8 skey[16], dkey[16];
    LONG cur_gen = InterlockedCompareExchange(&g_policy_gen, 0, 0);
    UINT64 ep_id = 0;
    LONG cur_sgen = 0;
    UDP_DIRECT_ENTRY *e = udp_direct_slot(is_ipv6, src, dst, src_port, dst_port, skey, dkey);
    if (!sockmap_udp_lookup(src_port, is_ipv6, skey, NULL, &ep_id, &cur_sgen))
        cur_sgen = sockmap_udp_port_gen(src_port, is_ipv6);
    memcpy(e->src, skey, 16);
    memcpy(e->dst, dkey, 16);
    e->sp = src_port; e->dp = dst_port; e->v6 = is_ipv6;
    e->gen = cur_gen; e->sock_gen = cur_sgen; e->endpoint_id = ep_id;
    DWORD u = GetTickCount() + UDP_DIRECT_TTL_MS;
    e->until = u ? u : 1;
}

void udp_direct_reset(void)
{
    memset(g_udp_direct, 0, sizeof(g_udp_direct));
}

BOOL is_connection_tracked(UINT16 src_port, BOOL is_udp, BOOL is_ipv6)
{
    BOOL tracked = FALSE;
    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL) {
        if (conn->src_port == src_port && conn->is_udp == is_udp && conn->is_ipv6 == is_ipv6 && conn->is_tracked) {
            tracked = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);
    return tracked;
}

BOOL get_connection(UINT16 src_port, BOOL is_udp, UINT32 *dest_ip, UINT16 *dest_port)
{
    BOOL found = FALSE;

    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL)
    {
        if (conn->src_port == src_port && conn->is_udp == is_udp && !conn->is_ipv6)
        {
            *dest_ip = conn->orig_dest_ip;
            *dest_port = conn->orig_dest_port;
            InterlockedExchange64((LONGLONG volatile*)&conn->last_activity, (LONGLONG)GetTickCount64());
            found = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);

    return found;
}

BOOL get_connection_full(UINT16 src_port, BOOL is_udp, UINT32 *dest_ip, UINT16 *dest_port, UINT32 *proxy_config_id)
{
    return get_connection_full_x(src_port, is_udp, dest_ip, dest_port, proxy_config_id, NULL, NULL, 0);
}

BOOL get_connection_full_x(UINT16 src_port, BOOL is_udp, UINT32 *dest_ip, UINT16 *dest_port, UINT32 *proxy_config_id, DWORD *pid, UINT32 *rule_id, UINT32 acct_up)
{
    BOOL found = FALSE;

    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL)
    {
        if (conn->src_port == src_port && conn->is_udp == is_udp && !conn->is_ipv6)
        {
            *dest_ip = conn->orig_dest_ip;
            *dest_port = conn->orig_dest_port;
            if (proxy_config_id != NULL) *proxy_config_id = conn->proxy_config_id;
            if (pid != NULL) *pid = conn->pid;
            if (rule_id != NULL) *rule_id = conn->rule_id;
            if (acct_up) InterlockedExchangeAdd64(&conn->up_bytes, (LONG64)acct_up);
            InterlockedExchange64((LONGLONG volatile*)&conn->last_activity, (LONGLONG)GetTickCount64());
            found = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);

    return found;
}

UINT32 get_connection_proxy_id(UINT16 src_port, BOOL is_udp)
{
    UINT32 proxy_config_id = 0;

    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL)
    {
        if (conn->src_port == src_port && conn->is_udp == is_udp && !conn->is_ipv6)
        {
            proxy_config_id = conn->proxy_config_id;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);

    return proxy_config_id;
}

void remove_connection(UINT16 src_port, BOOL is_udp, BOOL is_ipv6)
{
    AcquireSRWLockExclusive(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO **conn_ptr = &connection_hash_table[hash];

    while (*conn_ptr != NULL)
    {
        if ((*conn_ptr)->src_port == src_port && (*conn_ptr)->is_udp == is_udp && (*conn_ptr)->is_ipv6 == is_ipv6)
        {
            CONNECTION_INFO *to_free = *conn_ptr;
            *conn_ptr = (*conn_ptr)->next;
            free(to_free);
            break;
        }
        conn_ptr = &(*conn_ptr)->next;
    }
    ReleaseSRWLockExclusive(&lock);
}

void connection_fin(UINT16 src_port, BOOL is_ipv6, UINT8 bit)
{
    AcquireSRWLockExclusive(&lock);
    CONNECTION_INFO **pp = &connection_hash_table[src_port % CONNECTION_HASH_SIZE];
    while (*pp != NULL && !((*pp)->src_port == src_port && !(*pp)->is_udp && (*pp)->is_ipv6 == is_ipv6))
        pp = &(*pp)->next;
    CONNECTION_INFO *c = *pp;
    if (c != NULL)
    {
        c->fin_flags |= bit;
        if (c->fin_flags == 3)
        {
            *pp = c->next;
            free(c);
        }
    }
    ReleaseSRWLockExclusive(&lock);
}

// Live proxied UDP flows for the live connections view. A UDP flow has no close event, so "live" means traffic in the
// last UDP_FLOW_LIVE_MS; the view marks it closed when it stops being listed. One pass over the table under the shared
// lock (4096 buckets), only when a client polls.
UINT32 udp_flows_snapshot(PB_FLOW *out, UINT32 max)
{
    UINT32 n = 0;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < CONNECTION_HASH_SIZE && n < max; i++)
    {
        for (CONNECTION_INFO *c = connection_hash_table[i]; c != NULL && n < max; c = c->next)
        {
            if (!c->is_udp || !c->is_tracked) continue;
            ULONGLONG last = c->last_activity;
            if (last <= now && now - last > UDP_FLOW_LIVE_MS) continue;
            PB_FLOW *f = &out[n++];
            ZeroMemory(f, sizeof(*f));
            f->id = ((UINT64)1 << 63) | ((UINT64)c->src_port << 1) | (c->is_ipv6 ? 1u : 0u);
            f->pid = c->pid;
            f->proxy_config_id = c->proxy_config_id;
            f->rule_id = c->rule_id;
            f->age_ms = 0xFFFFFFFFu;
            f->sent = (UINT64)c->up_bytes;
            f->received = (UINT64)c->down_bytes;
            f->port = c->orig_dest_port;
            f->is_udp = 1;
            f->is_ipv6 = c->is_ipv6 ? 1 : 0;
            if (c->is_ipv6) memcpy(f->dest, c->orig_dest_ip6, 16);
            else memcpy(f->dest, &c->orig_dest_ip, 4);
        }
    }
    ReleaseSRWLockShared(&lock);
    return n;
}

void cleanup_stale_connections(void)
{
    ULONGLONG now = GetTickCount64();

    for (int i = 0; i < CONNECTION_HASH_SIZE; i++)
    {
        AcquireSRWLockExclusive(&lock);
        CONNECTION_INFO **conn_ptr = &connection_hash_table[i];

        while (*conn_ptr != NULL)
        {
            if (now - (*conn_ptr)->last_activity > CONNECTION_STALE_TIMEOUT_MS)
            {
                CONNECTION_INFO *to_free = *conn_ptr;
                *conn_ptr = (*conn_ptr)->next;
                ReleaseSRWLockExclusive(&lock);
                free(to_free);
                AcquireSRWLockExclusive(&lock);
            }
            else
            {
                conn_ptr = &(*conn_ptr)->next;
            }
        }
        ReleaseSRWLockExclusive(&lock);
    }

    ULONGLONG now_cache = GetTickCount64();
    for (int i = 0; i < PID_CACHE_SIZE; i++)
    {
        AcquireSRWLockExclusive(&lock);
        PID_CACHE_ENTRY **entry_ptr = &pid_cache[i];
        while (*entry_ptr != NULL)
        {
            if (now_cache - (*entry_ptr)->timestamp > 10000)
            {
                PID_CACHE_ENTRY *to_free = *entry_ptr;
                *entry_ptr = (*entry_ptr)->next;
                ReleaseSRWLockExclusive(&lock);
                free(to_free);
                AcquireSRWLockExclusive(&lock);
            }
            else
            {
                entry_ptr = &(*entry_ptr)->next;
            }
        }
        ReleaseSRWLockExclusive(&lock);
    }

    AcquireSRWLockExclusive(&lock);
    int logged_count = 0;
    LOGGED_CONNECTION *temp = logged_connections;
    while (temp != NULL) { logged_count++; temp = temp->next; }

    if (logged_count > 100)
    {
        temp = logged_connections;
        for (int i = 0; i < 99 && temp != NULL; i++)
            temp = temp->next;

        if (temp != NULL)
        {
            LOGGED_CONNECTION *to_free_list = temp->next;
            temp->next = NULL;
            while (to_free_list != NULL)
            {
                LOGGED_CONNECTION *next = to_free_list->next;
                free(to_free_list);
                to_free_list = next;
            }
        }
    }
    ReleaseSRWLockExclusive(&lock);
}

// Check if connection already logged (deduplication)
BOOL is_connection_already_logged(DWORD pid, UINT32 dest_ip, UINT16 dest_port, RuleAction action)
{
    BOOL found = FALSE;
    AcquireSRWLockShared(&lock);

    LOGGED_CONNECTION *logged = logged_connections;
    while (logged != NULL)
    {
        if (logged->pid == pid &&
            logged->dest_ip == dest_ip &&
            logged->dest_port == dest_port &&
            logged->action == action)
        {
            found = TRUE;
            break;
        }
        logged = logged->next;
    }

    ReleaseSRWLockShared(&lock);
    return found;
}

void add_logged_connection(DWORD pid, UINT32 dest_ip, UINT16 dest_port, RuleAction action)
{
    if (g_log_every_connection) return;   // not de-duplicating: nothing to remember

    AcquireSRWLockExclusive(&lock);

    // Use the running counter instead of re-walking the whole list on every add.
    if (g_logged_count >= 100)
    {
        LOGGED_CONNECTION *temp = logged_connections;
        for (int i = 0; i < 98 && temp != NULL; i++)
            temp = temp->next;

        if (temp != NULL && temp->next != NULL)
        {
            LOGGED_CONNECTION *to_free_list = temp->next;
            temp->next = NULL;

            int freed = 0;
            ReleaseSRWLockExclusive(&lock);
            while (to_free_list != NULL)
            {
                LOGGED_CONNECTION *next = to_free_list->next;
                free(to_free_list);
                to_free_list = next;
                freed++;
            }
            AcquireSRWLockExclusive(&lock);
            g_logged_count -= freed;
        }
    }

    LOGGED_CONNECTION *logged = (LOGGED_CONNECTION *)malloc(sizeof(LOGGED_CONNECTION));
    if (logged != NULL)
    {
        logged->pid = pid;
        logged->dest_ip = dest_ip;
        logged->dest_port = dest_port;
        logged->action = action;
        logged->next = logged_connections;
        logged_connections = logged;
        g_logged_count++;
    }

    ReleaseSRWLockExclusive(&lock);
}

void clear_logged_connections(void)
{
    AcquireSRWLockExclusive(&lock);

    while (logged_connections != NULL)
    {
        LOGGED_CONNECTION *to_free = logged_connections;
        logged_connections = logged_connections->next;
        free(to_free);
    }
    g_logged_count = 0;

    ReleaseSRWLockExclusive(&lock);
}

// ---- "Log every connection" ----
// Off (default): the Connections log shows a connection once per (process, destination, port, action), see
// is_connection_already_logged(). On: every new TCP connection is logged (the caller asks only on the SYN), and a UDP
// flow - identified by process, local port, destination and action - is logged once, and again only after it has been
// silent for 30 s, so a busy UDP flow or a blocked sender does not flood the log.
volatile BOOL g_log_every_connection = FALSE;

#define UDP_LOGFLOW_SIZE     512
#define UDP_LOGFLOW_QUIET_MS 30000
typedef struct { BOOL used; DWORD pid; UINT32 dkey; UINT16 sport, dport; UINT8 action; ULONGLONG t; } UDP_LOGFLOW;
static UDP_LOGFLOW g_udp_logflow[UDP_LOGFLOW_SIZE];

BOOL connection_log_wanted(DWORD pid, UINT32 dest_key, UINT16 dest_port, UINT16 src_port, BOOL is_udp, RuleAction action)
{
    if (!g_log_every_connection)
        return !is_connection_already_logged(pid, dest_key, dest_port, action);
    if (!is_udp)
        return TRUE;

    ULONGLONG now = GetTickCount64();
    BOOL want = TRUE;
    int slot = -1, oldest = 0;
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < UDP_LOGFLOW_SIZE; i++)
    {
        UDP_LOGFLOW *f = &g_udp_logflow[i];
        if (!f->used) { if (slot < 0) slot = i; continue; }
        if (f->pid == pid && f->dkey == dest_key && f->sport == src_port && f->dport == dest_port && f->action == (UINT8)action)
        {
            want = (now - f->t) >= UDP_LOGFLOW_QUIET_MS;     // same flow: only after a quiet period
            f->t = now;
            ReleaseSRWLockExclusive(&lock);
            return want;
        }
        if (f->t < g_udp_logflow[oldest].t) oldest = i;
    }
    if (slot < 0) slot = oldest;                              // table full: recycle the longest-silent flow
    UDP_LOGFLOW *n = &g_udp_logflow[slot];
    n->used = TRUE; n->pid = pid; n->dkey = dest_key; n->sport = src_port; n->dport = dest_port; n->action = (UINT8)action; n->t = now;
    ReleaseSRWLockExclusive(&lock);
    return want;
}
