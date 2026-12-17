// test_conntrack.c - the connection table (src\pb_conntrack.c) and the Connections-log rules.
//   - issue #209: a TCP flow and a UDP flow (or IPv4 and IPv6) on the same local port are separate entries
//   - "Log every connection": default de-duplication, every TCP connection, one row per UDP flow
// Linked from the real core sources; no driver is opened.
#include "pb_internal.h"
#include "pbtest.h"

static UINT32 ip4(const char* s) { struct in_addr a; inet_pton(AF_INET, s, &a); return a.S_un.S_addr; }

int main(void)
{
    UINT32 d1 = ip4("193.124.56.249"), d2 = ip4("8.8.8.8"), lanA = ip4("192.168.0.136"), lanB = ip4("10.8.0.5");
    UINT32 dip; UINT16 dport;

    /* 1. the reported case: a UDP flow on local port 55123 exists; a fresh TCP SYN uses the same numeric port */
    add_connection(55123, TRUE, lanA, d1, 41001, 0, 4242, 0);                                    /* UDP seed */
    CHECK(is_connection_tracked(55123, TRUE,  FALSE) == TRUE);
    CHECK(is_connection_tracked(55123, FALSE, FALSE) == FALSE);                         /* the TCP flow is NOT "already tracked" */
    CHECK(get_connection(55123, FALSE, &dip, &dport) == FALSE);                         /* and borrows no destination from the UDP flow */
    add_connection(55123, FALSE, lanA, d2, 41002, 0, 4242, 0);
    CHECK(get_connection(55123, TRUE,  &dip, &dport) && dip == d1 && dport == 41001);   /* UDP entry untouched */
    CHECK(get_connection(55123, FALSE, &dip, &dport) && dip == d2 && dport == 41002);   /* TCP entry independent */
    remove_connection(55123, FALSE, FALSE);
    CHECK(is_connection_tracked(55123, TRUE, FALSE) && !is_connection_tracked(55123, FALSE, FALSE));   /* removing TCP keeps UDP */
    remove_connection(55123, TRUE, FALSE);
    CHECK(!is_connection_tracked(55123, TRUE, FALSE));

    /* 2. IPv4 and IPv6 on the same numeric port */
    UINT8 s6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    UINT8 dst6[16] = {0x26, 0x06, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11};
    add_connection(50000, FALSE, lanA, d1, 443, 0, 4242, 0);
    CHECK(is_connection_tracked(50000, FALSE, FALSE) && !is_connection_tracked(50000, FALSE, TRUE));
    add_connection_v6(50000, FALSE, s6, dst6, 443, 0, 4242, 0);
    CHECK(is_connection_tracked(50000, FALSE, TRUE) && is_connection_tracked(50000, FALSE, FALSE));
    remove_connection(50000, FALSE, TRUE);
    CHECK(is_connection_tracked(50000, FALSE, FALSE) && !is_connection_tracked(50000, FALSE, TRUE));
    remove_connection(50000, FALSE, FALSE);

    /* 3. KNOWN LIMITATION (not a failure): two local addresses using the same port and protocol share one entry,
          because the local address is stored but not part of the lookup key. Reported so a future fix shows up here. */
    add_connection(51000, FALSE, lanA, d1, 443, 0, 4242, 0);
    add_connection(51000, FALSE, lanB, d2, 80, 0, 4242, 0);
    { UINT32 gd; UINT16 gp; BOOL ok = get_connection(51000, FALSE, &gd, &gp);
      printf("  note: multi-IP, same port+protocol: second flow %s the first\n", (ok && gd == d2) ? "OVERWROTE (known limitation)" : "kept separate from"); }
    remove_connection(51000, FALSE, FALSE);

    /* 4. Connections log: default = one row per (process, destination, port, action) */
    CHECK(g_log_every_connection == FALSE);
    CHECK(connection_log_wanted(100, d1, 443, 50001, FALSE, RULE_ACTION_DIRECT) == TRUE);
    add_logged_connection(100, d1, 443, RULE_ACTION_DIRECT);
    CHECK(connection_log_wanted(100, d1, 443, 50002, FALSE, RULE_ACTION_DIRECT) == FALSE);   /* same process+dest+port+action: skipped */
    CHECK(connection_log_wanted(100, d1, 443, 50003, FALSE, RULE_ACTION_PROXY) == TRUE);     /* different action: logged */
    CHECK(connection_log_wanted(101, d1, 443, 50004, FALSE, RULE_ACTION_DIRECT) == TRUE);    /* different process: logged */

    /* 5. Log every connection: every new TCP connection, one row per UDP flow */
    ProxyBridge_SetLogEveryConnection(TRUE);
    CHECK(g_log_every_connection == TRUE);
    for (int i = 0; i < 50; i++)
    {
        CHECK(connection_log_wanted(100, d1, 443, (UINT16)(51000 + i), FALSE, RULE_ACTION_DIRECT) == TRUE);
        add_logged_connection(100, d1, 443, RULE_ACTION_DIRECT);
    }
    CHECK(connection_log_wanted(100, d1, 443, 51000, FALSE, RULE_ACTION_DIRECT) == TRUE);    /* same TCP tuple again = a new connection: logged */
    CHECK(connection_log_wanted(100, d1, 53, 52000, TRUE, RULE_ACTION_DIRECT) == TRUE);      /* new UDP flow */
    CHECK(connection_log_wanted(100, d1, 53, 52000, TRUE, RULE_ACTION_DIRECT) == FALSE);     /* same flow again: not re-logged */
    CHECK(connection_log_wanted(100, d1, 53, 52000, TRUE, RULE_ACTION_DIRECT) == FALSE);     /* a repeating (e.g. blocked) sender does not flood */
    CHECK(connection_log_wanted(100, d1, 53, 52001, TRUE, RULE_ACTION_DIRECT) == TRUE);      /* other local port = another flow */
    CHECK(connection_log_wanted(100, d1, 54, 52000, TRUE, RULE_ACTION_DIRECT) == TRUE);      /* other destination port */
    CHECK(connection_log_wanted(100, d1, 53, 52000, TRUE, RULE_ACTION_BLOCK) == TRUE);       /* other action = new row */
    CHECK(connection_log_wanted(102, d1, 53, 52000, TRUE, RULE_ACTION_DIRECT) == TRUE);      /* other process */
    int logged = 0;                                                                           /* many flows: the table recycles, never crashes */
    for (int i = 0; i < 5000; i++) logged += connection_log_wanted(200, (UINT32)i, 443, (UINT16)(10000 + (i % 40000)), TRUE, RULE_ACTION_DIRECT) ? 1 : 0;
    CHECK(logged == 5000);

    /* 6. back to the default: de-duplication works again from a clean slate */
    ProxyBridge_SetLogEveryConnection(FALSE);
    CHECK(connection_log_wanted(300, d1, 443, 1, FALSE, RULE_ACTION_DIRECT) == TRUE);
    add_logged_connection(300, d1, 443, RULE_ACTION_DIRECT);
    CHECK(connection_log_wanted(300, d1, 443, 2, FALSE, RULE_ACTION_DIRECT) == FALSE);

    /* 7. live connections: proxied UDP flows, their owner and byte counters */
    { PB_FLOW f[PB_FLOWS_MAX];
      UINT8 d6[16] = {0x26, 0x06, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11};
      CHECK(udp_flows_snapshot(f, PB_FLOWS_MAX) == 0);                                       /* nothing tracked yet */
      add_connection(60001, TRUE, lanA, d1, 3478, 5, 1111, 31);                                  /* proxied UDP flow, owner pid 1111 */
      add_connection(60002, FALSE, lanA, d2, 443, 5, 2222, 32);                                  /* TCP is shown by the relay, not from here */
      add_connection_v6(60003, TRUE, s6, d6, 443, 6, 3333, 33);
      CHECK(udp_flows_snapshot(f, PB_FLOWS_MAX) == 2);
      int v4 = -1, v6 = -1; for (int i = 0; i < 2; i++) { if (f[i].is_ipv6) v6 = i; else v4 = i; }
      CHECK(v4 >= 0 && v6 >= 0);
      if (v4 >= 0) CHECK(f[v4].is_udp && f[v4].pid == 1111 && f[v4].proxy_config_id == 5 && f[v4].rule_id == 31 && f[v4].port == 3478 && memcmp(f[v4].dest, &d1, 4) == 0 && f[v4].sent == 0 && f[v4].received == 0 && f[v4].age_ms == 0xFFFFFFFFu);
      if (v6 >= 0) CHECK(f[v6].rule_id == 33 && f[v6].pid == 3333 && f[v6].port == 443 && memcmp(f[v6].dest, d6, 16) == 0 && f[v6].id != f[v4].id);
      UINT64 id4 = f[v4].id;

      UINT32 xd; UINT16 xp; UINT32 cfg = 0, rule = 0; DWORD pid = 0;                                    /* app -> proxy: counted by the lookup the relay already does */
      CHECK(get_connection_full_x(60001, TRUE, &xd, &xp, &cfg, &pid, &rule, 1200) && xd == d1 && xp == 3478 && cfg == 5 && pid == 1111 && rule == 31);
      CHECK(get_connection_full_x(60001, TRUE, &xd, &xp, &cfg, &pid, &rule, 300));
      UINT8 dd6[16]; CHECK(get_connection_full_v6_x(60003, TRUE, dd6, &xp, &cfg, &pid, &rule, 77) && pid == 3333);
      UINT32 c6 = 0, r6 = 0; DWORD p6 = 0; UINT64 fid6 = 0; UINT8 app6[16];                    /* proxy -> app on IPv6 */
      CHECK(udp_flow_get(60003, TRUE, 0, 5000, &c6, &p6, &r6, NULL, &fid6, NULL, NULL, app6) && c6 == 6 && p6 == 3333 && r6 == 33 && fid6 > 0 && memcmp(app6, s6, 16) == 0);
      UINT8 app4[16] = {0};                                                                    /* the relay's lookup: proxy, owner, rule, flow_id, app address */
      UINT32 r4 = 0; UINT64 fid4 = 0;
      CHECK(udp_flow_get(60001, FALSE, 0, 0, &cfg, &pid, &r4, NULL, &fid4, NULL, NULL, app4) && cfg == 5 && pid == 1111 && r4 == 31 && fid4 > 0 && memcmp(app4, &lanA, 4) == 0);
      CHECK(!udp_flow_acct(60001, FALSE, fid4 + 999, 0, 1234));                                /* mismatched flow_id must NOT pollute bytes */
      CHECK(!udp_flow_get(60002, FALSE, 0, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)); /* a TCP flow on that port is not a UDP flow */
      CHECK(!udp_flow_get(60001, TRUE, 0, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL));  /* nor is the IPv4 flow an IPv6 one */
      CHECK(udp_flows_snapshot(f, PB_FLOWS_MAX) == 2);
      for (int i = 0; i < 2; i++)
      {
          if (!f[i].is_ipv6) CHECK(f[i].id == id4 && f[i].sent == 1500 && f[i].received == 0);
          else               CHECK(f[i].sent == 77 && f[i].received == 5000);
      }
      CHECK(get_connection_full(60001, TRUE, &xd, &xp, &cfg) && xd == d1);                    /* the old entry point still works and counts nothing */
      CHECK(udp_flows_snapshot(f, 1) == 1);                                                   /* the caller's limit is respected */
      CHECK(udp_flows_snapshot(f, 0) == 0);
      remove_connection(60001, TRUE, FALSE); remove_connection(60002, FALSE, FALSE); remove_connection(60003, TRUE, TRUE);
      CHECK(udp_flows_snapshot(f, PB_FLOWS_MAX) == 0); }

    /* a flow that has been silent for longer than the live window is no longer listed */
    { PB_FLOW f[4];
      add_connection(60010, TRUE, lanA, d1, 53, 0, 1, 0);
      CHECK(udp_flows_snapshot(f, 4) == 1);
      AcquireSRWLockExclusive(&lock);
      for (CONNECTION_INFO* c = connection_hash_table[60010 % CONNECTION_HASH_SIZE]; c; c = c->next)
          if (c->src_port == 60010) c->last_activity = GetTickCount64() - (UDP_FLOW_LIVE_MS + 5000);
      ReleaseSRWLockExclusive(&lock);
      CHECK(udp_flows_snapshot(f, 4) == 0);
      remove_connection(60010, TRUE, FALSE); }

    /* ---- Round 2: UDP socket lifecycle (BIND/CLOSE/EndpointId), retarget rule re-eval, local IP change, DIRECT cache invalidation ---- */
    {
        sockmap_udp_reset();
        sockmap_udp_set_test_mode(TRUE);
        UINT32 srcA = inet_addr("192.168.1.10");
        UINT32 srcB = inet_addr("192.168.1.20");
        UINT32 dst1 = inet_addr("1.1.1.1");
        UINT32 dst2 = inet_addr("8.8.8.8");
        UINT8  ipA[16] = {0}, ipB[16] = {0};
        memcpy(ipA, &srcA, 4); memcpy(ipB, &srcB, 4);

        /* 1. Socket BIND -> lookup -> conntrack -> fast-path HIT -> retarget returns FALSE (forces rule re-eval!) */
        sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_BIND, 1001, 4100, FALSE, ipA, 55100);
        DWORD lp = 0; UINT64 ep = 0; LONG sg = 0;
        CHECK(sockmap_udp_lookup(55100, FALSE, ipA, &lp, &ep, &sg) && lp == 4100 && ep == 1001 && sg != 0);
        add_connection(55100, TRUE, srcA, dst1, 443, 5, 4100, 10);
        UINT64 fid1 = 0, ep1 = 0; LONG sg1 = 0;
        CHECK(udp_flow_get(55100, FALSE, 0, 0, NULL, NULL, NULL, NULL, &fid1, &ep1, &sg1, NULL) && fid1 > 0 && ep1 == 1001 && sg1 == sg);
        CHECK(udp_flow_validate(55100, FALSE, srcA, NULL, dst1, NULL, 443));      /* same socket, same target -> fast-path HIT */
        CHECK(!udp_flow_validate(55100, FALSE, srcA, NULL, dst2, NULL, 53));      /* retarget -> MUST return FALSE so rules re-evaluate! */

        /* Same live socket retargeting to dst2 under the SAME proxy/rule preserves flow_id (Open NAT intact) */
        add_connection(55100, TRUE, srcA, dst2, 53, 5, 4100, 10);
        UINT64 fid_same = 0;
        CHECK(udp_flow_get(55100, FALSE, 0, 0, NULL, NULL, NULL, NULL, &fid_same, NULL, NULL, NULL) && fid_same == fid1);
        CHECK(udp_flow_validate(55100, FALSE, srcA, NULL, dst2, NULL, 53));

        /* Local IP change on the same port MUST miss & evict */
        CHECK(!udp_flow_validate(55100, FALSE, srcB, NULL, dst2, NULL, 53));
        CHECK(!udp_flow_is_alive(55100, FALSE, fid1, 4100, 1001, ipA));

        /* 2. Same PID closes socket 1001 and recreates socket 1002 on the exact same port:
              CLOSE immediately evicts conntrack, invalidates DIRECT cache, and fails udp_flow_is_alive! */
        add_connection(55100, TRUE, srcA, dst1, 443, 5, 4100, 10);
        udp_direct_remember(FALSE, &srcA, &dst2, 55100, 53);
        CHECK(udp_direct_cached(FALSE, &srcA, &dst2, 55100, 53));
        CHECK(!udp_direct_cached(FALSE, &srcB, &dst2, 55100, 53));               /* different local IP misses DIRECT cache */
        CHECK(udp_flow_get(55100, FALSE, 0, 0, NULL, NULL, NULL, NULL, &fid1, &ep1, &sg1, NULL));
        CHECK(udp_flow_is_alive(55100, FALSE, fid1, 4100, 1001, ipA));

        sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_CLOSE, 1001, 4100, FALSE, ipA, 55100);
        CHECK(!udp_flow_is_alive(55100, FALSE, fid1, 4100, 1001, ipA));          /* evicted on CLOSE */
        CHECK(!sockmap_udp_is_valid(55100, FALSE, ipA, 4100, 1001, sg1));        /* EndpointId 1001 gone */
        CHECK(!udp_direct_cached(FALSE, &srcA, &dst2, 55100, 53));               /* DIRECT cache invalidated on CLOSE */

        /* New socket 1002 (even same PID 4100!) binds 55100 -> gets new EndpointId & new sock_gen */
        sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_BIND, 1002, 4100, FALSE, ipA, 55100);
        CHECK(!sockmap_udp_is_valid(55100, FALSE, ipA, 4100, 1001, sg1));        /* old EndpointId still invalid */
        CHECK(sockmap_udp_lookup(55100, FALSE, ipA, &lp, &ep, &sg) && ep == 1002 && sg != sg1);

        /* 3. IPv6 DIRECT cache & socket CLOSE invalidation */
        UINT8 s6a[16] = {0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        UINT8 s6b[16] = {0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2};
        UINT8 d6a[16] = {0x26,0x06,0x47,0,0,0,0,0,0,0,0,0,0,0,0x11,0x11};
        sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_BIND, 2001, 4200, TRUE, s6a, 55200);
        udp_direct_remember(TRUE, s6a, d6a, 55200, 443);
        CHECK(udp_direct_cached(TRUE, s6a, d6a, 55200, 443));
        CHECK(!udp_direct_cached(TRUE, s6b, d6a, 55200, 443));                   /* IPv6 local IP change misses */
        sockmap_process_udp_event(WINDIVERT_EVENT_SOCKET_CLOSE, 2001, 4200, TRUE, s6a, 55200);
        CHECK(!udp_direct_cached(TRUE, s6a, d6a, 55200, 443));                   /* IPv6 CLOSE invalidates DIRECT cache */

        sockmap_udp_reset();
        sockmap_udp_set_test_mode(FALSE);
    }

    return pbtest_done("test_conntrack");
}
