// test_rules_match.c - the individual matchers of the rule engine (src\pb_rules.c) and the rule list API:
//   IPv4 / IPv6 patterns, port lists, process patterns (names, paths, wildcards), domain patterns and lists,
//   rule ordering (first match wins, fully wildcard process rules last), Add/Edit/Delete/Move validation.
#include "pb_internal.h"
#include "pbtest.h"

static UINT32 ip4(const char* s) { struct in_addr a; inet_pton(AF_INET, s, &a); return a.S_un.S_addr; }
static BOOL v6(const char* pat, const char* addr) { UINT8 a[16]; inet_pton(AF_INET6, addr, a); return match_ip_pattern_v6(pat, a); }
static RuleAction m4(const char* proc, const char* ip, int port) { UINT32 id = 0; return match_rule(proc, ip4(ip), (UINT16)port, FALSE, &id); }

static volatile LONG g_stats_stress_stop = 0;

static DWORD WINAPI stats_writer_thread(LPVOID arg)
{
    UINT32 id = (UINT32)(uintptr_t)arg;
    LONG gen = application_rule_gen(id);
    for (int i = 0; i < 2000; i++)
    {
        application_connected_gen(id, gen, 3);
        application_bytes_gen(id, gen, TRUE, 10);
        application_bytes_gen(id, gen, FALSE, 20);
        application_closed_gen(id, gen);
        application_udp_session_open(id, gen, 2);
        application_udp_send_failed(id, gen);
        application_udp_session_close(id, gen);
    }
    return 0;
}

static DWORD WINAPI stats_reader_thread(LPVOID arg)
{
    (void)arg;
    const UINT32 ids[3] = { 50, 51, 52 };
    PB_APPLICATION_STATS st[3];
    while (!InterlockedCompareExchange(&g_stats_stress_stop, 0, 0))
    {
        if (ProxyBridge_GetApplicationStats(ids, st, 3))
        {
            for (int i = 0; i < 3; i++)
            {
                /* Never underflow (no huge UINT64 wraparound) */
                if (st[i].active > 1000000ull) InterlockedExchange(&g_stats_stress_stop, 2);
            }
        }
    }
    return 0;
}

static DWORD WINAPI stats_churn_thread(LPVOID arg)
{
    (void)arg;
    const PB_APPLICATION_RULE with52[] = {
        { 50, RULE_ACTION_PROXY, "w50.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
        { 51, RULE_ACTION_PROXY, "w51.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
        { 52, RULE_ACTION_PROXY, "w52.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
    };
    const PB_APPLICATION_RULE without52[] = {
        { 50, RULE_ACTION_PROXY, "w50.exe", "1.1.1.1", "*", "*", RULE_PROTOCOL_BOTH },
        { 51, RULE_ACTION_PROXY, "w51.exe", "2.2.2.2", "*", "*", RULE_PROTOCOL_BOTH },
    };
    for (int i = 0; i < 200 && !InterlockedCompareExchange(&g_stats_stress_stop, 0, 0); i++)
    {
        ProxyBridge_ReplaceApplicationRules(without52, 2);
        ProxyBridge_ReplaceApplicationRules(with52, 3);
    }
    return 0;
}

int main(void)
{
    /* ================= IPv4 patterns ================= */
    CHECK(match_ip_pattern("192.168.1.1", ip4("192.168.1.1")) && !match_ip_pattern("192.168.1.1", ip4("192.168.1.2")));
    CHECK(match_ip_pattern("192.168.*.*", ip4("192.168.77.8")) && !match_ip_pattern("192.168.*.*", ip4("192.169.1.1")));
    CHECK(match_ip_pattern("*.*.*.*", ip4("8.8.4.4")) && match_ip_pattern("*", ip4("8.8.4.4")) && match_ip_pattern(NULL, ip4("8.8.4.4")));
    CHECK(match_ip_pattern("10.*.*.7", ip4("10.1.2.7")) && !match_ip_pattern("10.*.*.7", ip4("10.1.2.8")));
    CHECK(!match_ip_pattern("10.0.0.5-10.0.0.9", ip4("10.0.0.4")) && match_ip_pattern("10.0.0.5-10.0.0.9", ip4("10.0.0.5")) &&
          match_ip_pattern("10.0.0.5-10.0.0.9", ip4("10.0.0.9")) && !match_ip_pattern("10.0.0.5-10.0.0.9", ip4("10.0.0.10")));      /* inclusive */
    CHECK(match_ip_pattern("10.1.0.0-10.5.255.255", ip4("10.3.9.9")) && !match_ip_pattern("10.1.0.0-10.5.255.255", ip4("10.6.0.0")));   /* crosses octets */
    CHECK(!match_ip_pattern("10.0.0.9-10.0.0.5", ip4("10.0.0.7")));                                                                    /* reversed range */
    CHECK(!match_ip_pattern("10.0.0", ip4("10.0.0.1")) && !match_ip_pattern("", ip4("10.0.0.1")) && !match_ip_pattern("abc", ip4("1.1.1.1")));
    { char longp[400]; memset(longp, '1', 399); longp[399] = 0; CHECK(!match_ip_pattern(longp, ip4("1.1.1.1"))); }                      /* oversize: no crash */
    CHECK(match_ip_list("192.168.1.1;10.0.0.1", ip4("10.0.0.1")) && !match_ip_list("192.168.1.1;10.0.0.1", ip4("11.0.0.1")));
    CHECK(match_ip_list("192.168.1.1; 10.0.0.1", ip4("10.0.0.1")));                                                                   /* a blank after ';' is fine */
    CHECK(match_ip_list("", ip4("1.1.1.1")) && match_ip_list("*", ip4("1.1.1.1")));
    CHECK(!match_ip_list(";", ip4("1.1.1.1")));                                                                                       /* only separators: matches nothing (the GUI turns this into "*") */

    /* IPv4 CIDR */
    CHECK(match_ip_pattern("10.0.0.0/8", ip4("10.1.2.3")) && match_ip_pattern("10.0.0.0/8", ip4("10.255.255.255")) && match_ip_pattern("10.0.0.0/8", ip4("10.0.0.0")));
    CHECK(!match_ip_pattern("10.0.0.0/8", ip4("11.0.0.1")) && !match_ip_pattern("10.0.0.0/8", ip4("9.255.255.255")));
    CHECK(match_ip_pattern("192.168.1.128/25", ip4("192.168.1.200")) && match_ip_pattern("192.168.1.128/25", ip4("192.168.1.255")) &&
          !match_ip_pattern("192.168.1.128/25", ip4("192.168.1.127")) && !match_ip_pattern("192.168.1.128/25", ip4("192.168.2.200")));    /* not on an octet boundary */
    CHECK(match_ip_pattern("172.16.0.0/12", ip4("172.31.255.255")) && !match_ip_pattern("172.16.0.0/12", ip4("172.32.0.0")));
    CHECK(match_ip_pattern("1.2.3.4/32", ip4("1.2.3.4")) && !match_ip_pattern("1.2.3.4/32", ip4("1.2.3.5")));                       /* /32 = one address */
    CHECK(match_ip_pattern("0.0.0.0/0", ip4("8.8.8.8")) && match_ip_pattern("0.0.0.0/0", ip4("255.255.255.255")));                    /* /0 = everything */
    CHECK(match_ip_pattern("10.1.2.3/8", ip4("10.99.0.1")));                                                                         /* host bits in the address are ignored */
    CHECK(!match_ip_pattern("10.0.0.0/33", ip4("10.0.0.1")) && !match_ip_pattern("10.0.0.0/-1", ip4("10.0.0.1")) && !match_ip_pattern("10.0.0.0/", ip4("10.0.0.1")) &&
          !match_ip_pattern("10.0.0.0/8x", ip4("10.0.0.1")) && !match_ip_pattern("10.0.0/8", ip4("10.0.0.1")) && !match_ip_pattern("300.0.0.0/8", ip4("10.0.0.1")) &&
          !match_ip_pattern("10.*.*.*/8", ip4("10.0.0.1")) && !match_ip_pattern("/8", ip4("10.0.0.1")));                             /* malformed: matches nothing */
    CHECK(match_ip_list("10.0.0.0/8;192.168.0.0/16;172.16.0.0-172.31.255.255", ip4("192.168.44.1")) &&
          match_ip_list("10.0.0.0/8;192.168.0.0/16;172.16.0.0-172.31.255.255", ip4("172.20.0.1")) &&
          !match_ip_list("10.0.0.0/8;192.168.0.0/16;172.16.0.0-172.31.255.255", ip4("8.8.8.8")));                                    /* CIDR, range and list together */
    { UINT32 c = ProxyBridge_AddRule("cidr.exe", "10.0.0.0/8", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE);
      CHECK(c != 0 && m4("cidr.exe", "10.200.1.1", 443) == RULE_ACTION_BLOCK && m4("cidr.exe", "11.0.0.1", 443) == RULE_ACTION_DIRECT);   /* through a real rule */
      ProxyBridge_DeleteRule(c); }

    /* ================= IPv6 patterns ================= */
    CHECK(v6("::1", "::1") && !v6("::1", "::2") && v6("*", "2001:db8::5"));
    CHECK(v6("2001:db8::/32", "2001:db8:ffff::1") && !v6("2001:db8::/32", "2001:db9::1"));
    CHECK(v6("fe80::/10", "fe80::1") && v6("fe80::/10", "febf::1") && !v6("fe80::/10", "fec0::1"));
    CHECK(v6("::/0", "2a00::1") && v6("::1/128", "::1") && !v6("::1/128", "::2") && !v6("::/129", "::1"));
    CHECK(v6("2001:db8::1-2001:db8::ff", "2001:db8::80") && !v6("2001:db8::1-2001:db8::ff", "2001:db8::100"));
    CHECK(!v6("10.0.0.0", "::1") && !v6("garbage:::", "::1"));                                                                       /* IPv4 patterns never match IPv6 */
    { char longp[300]; memset(longp, 'a', 299); longp[299] = 0; longp[3] = ':'; CHECK(!v6(longp, "::1")); }                           /* oversize: no crash */

    /* ================= ports ================= */
    CHECK(match_port_pattern("80", 80) && !match_port_pattern("80", 81) && match_port_pattern("*", 5));
    CHECK(match_port_pattern("8000-9000", 8000) && match_port_pattern("8000-9000", 9000) && match_port_pattern("8000-9000", 8500) &&
          !match_port_pattern("8000-9000", 7999) && !match_port_pattern("8000-9000", 9001));
    CHECK(match_port_list("80;443;8000-9000", 443) && match_port_list("80,443", 443) && match_port_list("80; 443", 443) && !match_port_list("80;443", 8080));
    CHECK(match_port_list("", 1) && match_port_list("*", 65535));

    /* ================= process patterns ================= */
    CHECK(wildcard_match("*steam*", "mysteamclient.exe") && wildcard_match("fire*.exe", "FireFox.EXE") && wildcard_match("*.bin", "a.bin"));
    CHECK(!wildcard_match("fire*.exe", "chrome.exe") && wildcard_match("**", "x") && wildcard_match("*", "") && !wildcard_match("a", "") && wildcard_match("a*b*c", "aXXbYYc"));
    CHECK(match_process_pattern("chrome.exe", "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"));                         /* name matches the file name of a path */
    CHECK(match_process_pattern("CHROME.EXE", "chrome.exe") && !match_process_pattern("chrome.exe", "chromedriver.exe"));
    CHECK(match_process_pattern("C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe", "c:\\program files\\google\\chrome\\application\\chrome.exe"));
    CHECK(!match_process_pattern("C:\\Other\\chrome.exe", "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"));              /* a path pattern must match the whole path */
    CHECK(match_process_pattern("C:\\Program Files\\*\\chrome.exe", "C:\\Program Files\\Google\\chrome.exe"));
    CHECK(match_process_pattern("*", "anything.exe") && match_process_pattern(NULL, "anything.exe"));
    CHECK(match_process_list("firefox.exe;chrome.exe", "chrome.exe") && match_process_list("firefox.exe, chrome.exe", "chrome.exe") && !match_process_list("firefox.exe;edge.exe", "chrome.exe"));
    CHECK(match_process_list("\"C:\\Program Files\\App\\my app.exe\"", "C:\\Program Files\\App\\my app.exe"));                         /* quoted path with a space */
    CHECK(match_process_list("  chrome.exe  ", "chrome.exe") && match_process_list("", "x.exe") && match_process_list("*", "x.exe") && match_process_list(NULL, "x.exe"));
    { char many[8192]; size_t o = 0; for (int i = 0; i < 700; i++) o += sprintf_s(many + o, sizeof many - o, "app%d.exe;", i); strcat_s(many, sizeof many, "target.exe");
      CHECK(match_process_list(many, "target.exe") && match_process_list(many, "app5.exe") && !match_process_list(many, "nope.exe")); }   /* list longer than the stack buffer */

    /* ================= domain patterns ================= */
    CHECK(match_domain_pattern("github.com", "GitHub.com") && !match_domain_pattern("github.com", "api.github.com"));
    CHECK(match_domain_pattern("*.github.com", "api.github.com") && match_domain_pattern("*.github.com", "github.com"));              /* the apex matches too */
    CHECK(!match_domain_pattern("*.github.com", "evilgithub.com") && !match_domain_pattern("*.github.com", "github.com.evil.org"));
    CHECK(match_domain_pattern("*google*", "www.google.co.uk") && match_domain_pattern("*", "x") && match_domain_pattern("", "x"));
    CHECK(!match_domain_pattern("github.com", "") && !match_domain_pattern("github.com", NULL));                                      /* unknown name: only "*" matches */
    CHECK(match_domain_list("a.com;*.b.org;c.net", "x.b.org") && match_domain_list("a.com, c.net", "c.net") && !match_domain_list("a.com;c.net", "d.net"));
    CHECK(match_domain_list("", NULL) && match_domain_list("*", NULL) && !match_domain_list("a.com", NULL));
    { static char many[16384]; size_t o = 0; for (int i = 0; i < 600; i++) o += sprintf_s(many + o, sizeof many - o, "host%d.example.org;", i); strcat_s(many, sizeof many, "*.last.example");
      CHECK(match_domain_list(many, "x.last.example") && match_domain_list(many, "host42.example.org") && !match_domain_list(many, "host9999.example.org")); }

    /* ================= rule list API ================= */
    CHECK(ProxyBridge_AddRule(NULL, "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_DIRECT, 0, FALSE) == 0);                            /* a rule needs a process */
    CHECK(ProxyBridge_AddRule("", "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_DIRECT, 0, FALSE) == 0);
    CHECK(!ProxyBridge_EditRule(0, "a.exe", "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_DIRECT, 0, FALSE));
    CHECK(!ProxyBridge_EditRule(99999, "a.exe", "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_DIRECT, 0, FALSE));
    CHECK(!ProxyBridge_EditRule(1, NULL, "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_DIRECT, 0, FALSE));
    CHECK(!ProxyBridge_DeleteRule(99999) && !ProxyBridge_EnableRule(99999) && !ProxyBridge_DisableRule(99999));
    CHECK(ProxyBridge_GetRulePosition(99999) == 0);

    /* a rule with NULL/empty target lists is a wildcard rule (stored as "*") */
    { UINT32 w = ProxyBridge_AddRule("wild.exe", NULL, NULL, NULL, RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE);
      CHECK(w != 0 && m4("wild.exe", "8.8.8.8", 443) == RULE_ACTION_BLOCK); ProxyBridge_DeleteRule(w); }

    /* protocol filter: a TCP-only rule ignores UDP flows and vice versa */
    { UINT32 t = ProxyBridge_AddRule("p.exe", "*", "*", "*", RULE_PROTOCOL_TCP, RULE_ACTION_BLOCK, 0, FALSE);
      UINT32 id = 0;
      CHECK(match_rule("p.exe", ip4("1.1.1.1"), 53, FALSE, &id) == RULE_ACTION_BLOCK && match_rule("p.exe", ip4("1.1.1.1"), 53, TRUE, &id) == RULE_ACTION_DIRECT);
      ProxyBridge_DeleteRule(t); }

    /* ordering: first matching rule in the list wins; a fully wildcard "*" process rule is only used last */
    { UINT32 a = ProxyBridge_AddRule("chrome.exe", "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_PROXY, 0, FALSE);
      UINT32 b = ProxyBridge_AddRule("chrome.exe", "10.*.*.*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_DIRECT, 0, FALSE);
      CHECK(ProxyBridge_GetRulePosition(a) == 1 && ProxyBridge_GetRulePosition(b) == 2);
      CHECK(m4("chrome.exe", "10.1.1.1", 80) == RULE_ACTION_PROXY);                                  /* A first: it covers everything */
      CHECK(ProxyBridge_MoveRuleToPosition(b, 1) == TRUE);
      CHECK(ProxyBridge_GetRulePosition(b) == 1 && ProxyBridge_GetRulePosition(a) == 2);
      CHECK(m4("chrome.exe", "10.1.1.1", 80) == RULE_ACTION_DIRECT && m4("chrome.exe", "8.8.8.8", 80) == RULE_ACTION_PROXY);
      UINT32 wcard = ProxyBridge_AddRule("*", "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE);   /* added last, matches every program */
      CHECK(m4("chrome.exe", "8.8.8.8", 80) == RULE_ACTION_PROXY);                                  /* specific rules still win */
      CHECK(m4("other.exe", "8.8.8.8", 80) == RULE_ACTION_BLOCK);                                   /* everything else falls to it */
      ProxyBridge_MoveRuleToPosition(wcard, 1);
      CHECK(m4("chrome.exe", "8.8.8.8", 80) == RULE_ACTION_PROXY);                                  /* ... even when it is listed first */
      ProxyBridge_MoveRuleToPosition(a, 99);                                                         /* an out-of-range position must not corrupt the list */
      UINT32 pa = ProxyBridge_GetRulePosition(a), pb = ProxyBridge_GetRulePosition(b), pw = ProxyBridge_GetRulePosition(wcard);
      CHECK(pa >= 1 && pa <= 3 && pb >= 1 && pb <= 3 && pw >= 1 && pw <= 3 && pa != pb && pb != pw && pa != pw);
      ProxyBridge_DeleteRule(a); ProxyBridge_DeleteRule(b); ProxyBridge_DeleteRule(wcard);
      CHECK(m4("chrome.exe", "8.8.8.8", 80) == RULE_ACTION_DIRECT); }

    /* very long target lists are accepted and stored without truncation */
    { char hosts[20000]; size_t o = 0; for (int i = 0; i < 1500; i++) o += sprintf_s(hosts + o, sizeof hosts - o, "10.%d.%d.1;", i / 250, i % 250);
      UINT32 big = ProxyBridge_AddRule("longlist.exe", hosts, "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE);
      CHECK(big != 0 && m4("longlist.exe", "10.5.249.1", 1) == RULE_ACTION_BLOCK && m4("longlist.exe", "10.5.249.2", 1) == RULE_ACTION_DIRECT);
      ProxyBridge_DeleteRule(big); }

    /* a long Applications list (many programs, ~7000 characters) is kept whole and still matches its last entry */
    { char procs[8192]; size_t o = 0; for (int i = 0; i < 600; i++) o += sprintf_s(procs + o, sizeof procs - o, "prog%03d.exe;", i);
      sprintf_s(procs + o, sizeof procs - o, "lastone.exe");
      UINT32 id = ProxyBridge_AddRule(procs, "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE);
      CHECK(id != 0 && m4("lastone.exe", "8.8.8.8", 80) == RULE_ACTION_BLOCK && m4("prog300.exe", "8.8.8.8", 80) == RULE_ACTION_BLOCK && m4("lastone2.exe", "8.8.8.8", 80) == RULE_ACTION_DIRECT);
      ProxyBridge_DeleteRule(id); }

    /* a list that cannot fit is refused, never cut in the middle of a program name */
    { static char huge[MAX_RULE_PROCESS_LIST + 16]; memset(huge, 'a', sizeof huge - 1); huge[sizeof huge - 1] = 0;
      CHECK(ProxyBridge_AddRule(huge, "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE) == 0);
      UINT32 ok = ProxyBridge_AddRule("ok.exe", "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE);
      CHECK(ok != 0 && !ProxyBridge_EditRule(ok, huge, "*", "*", "*", RULE_PROTOCOL_BOTH, RULE_ACTION_BLOCK, 0, FALSE) && m4("ok.exe", "8.8.8.8", 80) == RULE_ACTION_BLOCK);
      ProxyBridge_DeleteRule(ok); }

    {
        const PB_APPLICATION_RULE rules[] = {
            {0, RULE_ACTION_DIRECT, "engine.exe", "*", "*", "*", RULE_PROTOCOL_BOTH},
            {7, RULE_ACTION_BLOCK, "*", "*", "*", "*", RULE_PROTOCOL_BOTH},
            {8, RULE_ACTION_DIRECT, "browser.exe", "*", "*", "*", RULE_PROTOCOL_BOTH},
        };
        CHECK(ProxyBridge_ReplaceApplicationRules(rules, 3));
        CHECK(m4("engine.exe", "8.8.8.8", 443) == RULE_ACTION_DIRECT);
        CHECK(m4("browser.exe", "8.8.8.8", 443) == RULE_ACTION_BLOCK && g_tl_rule_id == 7);
        const PB_APPLICATION_RULE invalid[] = {{7, RULE_ACTION_PROXY, "", "*", "*", "*", RULE_PROTOCOL_BOTH}};
        CHECK(!ProxyBridge_ReplaceApplicationRules(invalid, 1));
        CHECK(m4("browser.exe", "8.8.8.8", 443) == RULE_ACTION_BLOCK);
        application_connected(7, 12);
        application_bytes(7, TRUE, 100);
        application_bytes(7, FALSE, 200);
        application_closed(7);
        CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
        CHECK(m4("browser.exe", "8.8.8.8", 443) == RULE_ACTION_DIRECT);
        PB_APPLICATION_STATS stats;
        UINT32 id = 7;
        CHECK(ProxyBridge_GetApplicationStats(&id, &stats, 1));
        CHECK(stats.sent == 100 && stats.received == 200 && stats.established == 1 &&
              stats.connect_ms == 12 && stats.active == 0);

        /* Application mode fail-closed semantics:
           - missing/invalid proxy -> BLOCK (TCP & UDP)
           - HTTP proxy on UDP -> BLOCK (TCP stays PROXY)
           - CHAIN proxy on UDP -> BLOCK (TCP stays PROXY while hops exist; broken chain -> BLOCK on TCP & UDP)
           - SOCKS5 proxy on TCP & UDP -> PROXY
           - unmatched app -> DIRECT
           - explicit DIRECT -> DIRECT; explicit BLOCK -> BLOCK
           - non-application mode restores upstream DIRECT fallback */
        CHECK(usable_action(RULE_ACTION_PROXY, 0, FALSE) == RULE_ACTION_BLOCK);
        CHECK(usable_action(RULE_ACTION_PROXY, 0, TRUE)  == RULE_ACTION_BLOCK);
        CHECK(usable_action(RULE_ACTION_PROXY, 9999, FALSE) == RULE_ACTION_BLOCK);
        CHECK(usable_action(RULE_ACTION_PROXY, 9999, TRUE)  == RULE_ACTION_BLOCK);

        UINT32 http_id   = ProxyBridge_AddProxyConfig(PROXY_TYPE_HTTP,   "127.0.0.1", 8080, "", "", FALSE);
        UINT32 socks5_id = ProxyBridge_AddProxyConfig(PROXY_TYPE_SOCKS5, "127.0.0.1", 1080, "", "", FALSE);
        char chain_list[32];
        snprintf(chain_list, sizeof(chain_list), "%u,%u", socks5_id, http_id);
        UINT32 chain_id  = ProxyBridge_AddProxyConfig(PROXY_TYPE_CHAIN,  chain_list, 1, "", "", FALSE);
        CHECK(http_id > 0 && socks5_id > 0 && chain_id > 0);

        CHECK(usable_action(RULE_ACTION_PROXY, http_id,   FALSE) == RULE_ACTION_PROXY);
        CHECK(usable_action(RULE_ACTION_PROXY, http_id,   TRUE)  == RULE_ACTION_BLOCK);   /* HTTP cannot carry UDP -> fail-closed BLOCK */
        CHECK(usable_action(RULE_ACTION_PROXY, socks5_id, FALSE) == RULE_ACTION_PROXY);
        CHECK(usable_action(RULE_ACTION_PROXY, socks5_id, TRUE)  == RULE_ACTION_PROXY);
        CHECK(usable_action(RULE_ACTION_PROXY, chain_id,  FALSE) == RULE_ACTION_PROXY);
        CHECK(usable_action(RULE_ACTION_PROXY, chain_id,  TRUE)  == RULE_ACTION_BLOCK);   /* CHAIN cannot carry UDP -> fail-closed BLOCK */

        /* Deleting a hop breaks the chain -> fail-closed BLOCK on both TCP and UDP in application mode */
        CHECK(ProxyBridge_DeleteProxyConfig(http_id));
        CHECK(usable_action(RULE_ACTION_PROXY, chain_id, FALSE) == RULE_ACTION_BLOCK);
        CHECK(usable_action(RULE_ACTION_PROXY, chain_id, TRUE)  == RULE_ACTION_BLOCK);

        /* Non-application mode restores upstream DIRECT fallback for unsupported UDP / broken chain / missing proxy */
        g_application_mode = FALSE;
        http_id = ProxyBridge_AddProxyConfig(PROXY_TYPE_HTTP, "127.0.0.1", 8080, "", "", FALSE);
        CHECK(usable_action(RULE_ACTION_PROXY, http_id,  TRUE)  == RULE_ACTION_DIRECT);
        CHECK(usable_action(RULE_ACTION_PROXY, chain_id, FALSE) == RULE_ACTION_DIRECT);
        CHECK(usable_action(RULE_ACTION_PROXY, chain_id, TRUE)  == RULE_ACTION_DIRECT);
        CHECK(usable_action(RULE_ACTION_PROXY, 9999,     FALSE) == RULE_ACTION_DIRECT);

        /* Verify IPv4 & IPv6 rule matching + dynamic replacement + UDP cache invalidation in application mode */
        const PB_APPLICATION_RULE app_only[] = {
            {0, RULE_ACTION_DIRECT, "mihomo.exe", "*", "*", "*", RULE_PROTOCOL_BOTH},
            {11, RULE_ACTION_PROXY, "app_a.exe", "*", "*", "*", RULE_PROTOCOL_BOTH},
            {12, RULE_ACTION_BLOCK, "app_b.exe", "*", "*", "*", RULE_PROTOCOL_UDP},
        };
        CHECK(ProxyBridge_ReplaceApplicationRules(app_only, 3));
        UINT32 dst4 = inet_addr("8.8.8.8");
        UINT8  dst6[16] = { 0x20, 0x01, 0x48, 0x60, 0,0,0,0, 0,0,0,0, 0,0,0x88,0x88 };
        CHECK(m4("mihomo.exe", "8.8.8.8", 443) == RULE_ACTION_DIRECT);
        CHECK(m4("unmatched.exe", "8.8.8.8", 443) == RULE_ACTION_DIRECT);
        CHECK(m4("app_a.exe", "8.8.8.8", 443) == RULE_ACTION_PROXY && g_tl_rule_id == 11);
        CHECK(match_rule_v6("app_a.exe", dst6, 443, TRUE, NULL) == RULE_ACTION_PROXY && g_tl_rule_id == 11);
        CHECK(match_rule_v6("app_b.exe", dst6, 443, TRUE, NULL) == RULE_ACTION_BLOCK && g_tl_rule_id == 12);
        CHECK(match_rule_v6("unmatched.exe", dst6, 443, TRUE, NULL) == RULE_ACTION_DIRECT);

        /* Cached UDP DIRECT decisions and tracked UDP flows must be invalidated immediately on rule or proxy change */
        UINT32 lb4 = htonl(INADDR_LOOPBACK);
        UINT8  lb6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        udp_direct_remember(FALSE, &lb4, &dst4, 54321, 53);
        udp_direct_remember(TRUE,  lb6,  dst6,  54322, 443);
        CHECK(udp_direct_cached(FALSE, &lb4, &dst4, 54321, 53));
        CHECK(udp_direct_cached(TRUE,  lb6,  dst6,  54322, 443));
        add_connection(54323, TRUE, lb4, dst4, 443, socks5_id, 1001, 11);
        CHECK(udp_flow_validate(54323, FALSE, lb4, NULL, dst4, NULL, 443));

        CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
        CHECK(!udp_direct_cached(FALSE, &lb4, &dst4, 54321, 53));
        CHECK(!udp_direct_cached(TRUE,  lb6,  dst6,  54322, 443));
        CHECK(!udp_flow_validate(54323, FALSE, lb4, NULL, dst4, NULL, 443));

        /* Proxy edit also invalidates stale UDP direct & flow caches */
        udp_direct_remember(FALSE, &lb4, &dst4, 54321, 53);
        add_connection(54324, TRUE, lb4, dst4, 443, socks5_id, 1001, 11);
        CHECK(ProxyBridge_EditProxyConfig(socks5_id, PROXY_TYPE_HTTP, "127.0.0.1", 8081, "", "", FALSE));
        CHECK(!udp_direct_cached(FALSE, &lb4, &dst4, 54321, 53));
        CHECK(!udp_flow_validate(54324, FALSE, lb4, NULL, dst4, NULL, 443));

        CHECK(ProxyBridge_DeleteProxyConfig(chain_id));
        CHECK(ProxyBridge_DeleteProxyConfig(http_id));
        CHECK(ProxyBridge_DeleteProxyConfig(socks5_id));

        /* ---- P2-2: Stats semantics, rule edit vs reuse, underflow clamping, UDP send fail separation, concurrency ---- */
        {
            const PB_APPLICATION_RULE r1[] = {
                { 40, RULE_ACTION_PROXY, "edit_keep.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
                { 41, RULE_ACTION_PROXY, "retire_me.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
            };
            CHECK(ProxyBridge_ReplaceApplicationRules(r1, 2));
            LONG g40 = application_rule_gen(40);
            LONG g41 = application_rule_gen(41);
            CHECK(g40 > 0 && g41 > 0);

            application_connected_gen(40, g40, 15);
            application_bytes_gen(40, g40, TRUE, 500);
            application_udp_session_open(40, g40, 5);
            application_udp_send_failed(40, g40);
            application_udp_send_failed(40, g40);

            application_connected_gen(41, g41, 20);
            application_bytes_gen(41, g41, TRUE, 700);

            /* Normal in-place edit of rule 40 (still present) MUST preserve counters & generation;
               omitting rule 41 retires it while keeping final stats readable. */
            const PB_APPLICATION_RULE r2[] = {
                { 40, RULE_ACTION_PROXY, "edit_keep.exe", "8.8.8.8", "443", "*", RULE_PROTOCOL_BOTH },
            };
            CHECK(ProxyBridge_ReplaceApplicationRules(r2, 1));
            CHECK(application_rule_gen(40) == g40);
            {
                UINT32 ids[2] = { 40, 41 };
                PB_APPLICATION_STATS st[2] = {0};
                CHECK(ProxyBridge_GetApplicationStats(ids, st, 2));
                /* Rule 40: 1 TCP + 1 UDP session active == 2, failed == 0 (udp_send_failed kept separate!) */
                CHECK(st[0].sent == 500 && st[0].established == 2 && st[0].active == 2 && st[0].failed == 0 && st[0].connect_ms == 20);
                CHECK(application_udp_active_count(40) == 1 && application_udp_send_failed_count(40) == 2);
                /* Rule 41 retired: stats still readable */
                CHECK(st[1].sent == 700 && st[1].established == 1 && st[1].active == 1);
            }

            /* Reusing retired rule ID 41 resets all counters and bumps generation! */
            const PB_APPLICATION_RULE r3[] = {
                { 40, RULE_ACTION_PROXY, "edit_keep.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
                { 41, RULE_ACTION_PROXY, "brand_new_41.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
            };
            CHECK(ProxyBridge_ReplaceApplicationRules(r3, 2));
            LONG g41_new = application_rule_gen(41);
            CHECK(g41_new != g41);

            /* Late-closing old connection / bytes / failed carrying old gen g41 MUST be ignored */
            application_bytes_gen(41, g41, TRUE, 9999);
            application_failed_gen(41, g41);
            application_closed_gen(41, g41);
            application_udp_session_close(41, g41);
            {
                UINT32 id41 = 41; PB_APPLICATION_STATS st41 = {0};
                CHECK(ProxyBridge_GetApplicationStats(&id41, &st41, 1));
                CHECK(st41.sent == 0 && st41.received == 0 && st41.established == 0 && st41.failed == 0 && st41.active == 0);
            }

            /* Verify g_tl_rule_gen is captured atomically with matched rule node under g_rules_lock */
            CHECK(m4("edit_keep.exe", "8.8.8.8", 443) == RULE_ACTION_PROXY && g_tl_rule_id == 40 && g_tl_rule_gen == g40);
            CHECK(m4("brand_new_41.exe", "8.8.8.8", 443) == RULE_ACTION_PROXY && g_tl_rule_id == 41 && g_tl_rule_gen == g41_new);
            CHECK(m4("unmatched.exe", "8.8.8.8", 443) == RULE_ACTION_DIRECT && g_tl_rule_id == 0 && g_tl_rule_gen == 0);

            /* Close rule 40's sessions + extra spurious closes -> active clamps at 0 (no underflow!) */
            application_closed_gen(40, g40);
            application_udp_session_close(40, g40);
            application_closed_gen(40, g40);
            application_udp_session_close(40, g40);
            {
                UINT32 id40 = 40; PB_APPLICATION_STATS st40 = {0};
                CHECK(ProxyBridge_GetApplicationStats(&id40, &st40, 1));
                CHECK(st40.active == 0 && application_udp_active_count(40) == 0);
            }

            /* Concurrency stress: parallel writers on rules 50 & 51 + concurrent readers + rule 52 retire/reuse churn */
            const PB_APPLICATION_RULE rs[] = {
                { 50, RULE_ACTION_PROXY, "w50.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
                { 51, RULE_ACTION_PROXY, "w51.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
                { 52, RULE_ACTION_PROXY, "w52.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
            };
            CHECK(ProxyBridge_ReplaceApplicationRules(rs, 3));
            InterlockedExchange(&g_stats_stress_stop, 0);
            HANDLE wt[4], rt[2], ct;
            wt[0] = CreateThread(NULL, 0, stats_writer_thread, (LPVOID)(uintptr_t)50, 0, NULL);
            wt[1] = CreateThread(NULL, 0, stats_writer_thread, (LPVOID)(uintptr_t)50, 0, NULL);
            wt[2] = CreateThread(NULL, 0, stats_writer_thread, (LPVOID)(uintptr_t)51, 0, NULL);
            wt[3] = CreateThread(NULL, 0, stats_writer_thread, (LPVOID)(uintptr_t)51, 0, NULL);
            rt[0] = CreateThread(NULL, 0, stats_reader_thread, NULL, 0, NULL);
            rt[1] = CreateThread(NULL, 0, stats_reader_thread, NULL, 0, NULL);
            ct    = CreateThread(NULL, 0, stats_churn_thread, NULL, 0, NULL);
            WaitForMultipleObjects(4, wt, TRUE, 15000);
            WaitForSingleObject(ct, 15000);
            LONG saw_err = InterlockedCompareExchange(&g_stats_stress_stop, 1, 0);
            WaitForMultipleObjects(2, rt, TRUE, 15000);
            for (int i = 0; i < 4; i++) CloseHandle(wt[i]);
            CloseHandle(rt[0]); CloseHandle(rt[1]); CloseHandle(ct);
            CHECK(saw_err == 0);
            {
                /* Rules 50 & 51 were edited in-place (never retired), so 2 writers x 2000 iters MUST sum deterministically! */
                UINT32 ids[2] = { 50, 51 };
                PB_APPLICATION_STATS st[2] = {0};
                CHECK(ProxyBridge_GetApplicationStats(ids, st, 2));
                for (int k = 0; k < 2; k++)
                {
                    CHECK(st[k].sent == 40000 && st[k].received == 80000 &&
                          st[k].established == 8000 && st[k].failed == 0 &&
                          st[k].connect_ms == 20000 && st[k].active == 0);
                    CHECK(application_udp_send_failed_count(ids[k]) == 4000 && application_udp_active_count(ids[k]) == 0);
                }
            }
            CHECK(ProxyBridge_ReplaceApplicationRules(NULL, 0));
        }

        g_application_mode = FALSE;
    }

    return pbtest_done("test_rules_match");
}
