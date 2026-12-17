// test_abi_verge.c - C ABI contract and dynamic DLL loader verification for Clash Verge Rev integration.
// Verifies:
//   1. Compile-time struct sizes, field offsets, and enum values of all FFI-shared types.
//   2. Dynamic LoadLibraryExW + GetProcAddress resolution of all 26 ProxyBridgeCore.dll exports.
//   3. Runtime FFI calls without GUI or Service: ProxyConfig add/edit/delete, SetLocalBypassPorts,
//      ReplaceApplicationRules (atomic replace + invalid rejection), MatchesProcess, ApplicationRunning,
//      GetApplicationStats, and repeated LoadLibrary / FreeLibrary lifecycle cleanup.
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include "../src/ProxyBridge.h"
#include "pbtest.h"

/* ---- Compile-time ABI contract assertions (must stay unchanged for Clash Verge Rev Rust FFI) ---- */
#ifdef _WIN64
_Static_assert(sizeof(PB_APPLICATION_RULE) == 48, "PB_APPLICATION_RULE x64 size changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, id) == 0, "PB_APPLICATION_RULE.id offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, action) == 4, "PB_APPLICATION_RULE.action offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, process) == 8, "PB_APPLICATION_RULE.process offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, target_hosts) == 16, "PB_APPLICATION_RULE.target_hosts offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, target_ports) == 24, "PB_APPLICATION_RULE.target_ports offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, target_domains) == 32, "PB_APPLICATION_RULE.target_domains offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, protocol) == 40, "PB_APPLICATION_RULE.protocol offset changed");
#else
_Static_assert(sizeof(PB_APPLICATION_RULE) == 28, "PB_APPLICATION_RULE x86 size changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, id) == 0, "PB_APPLICATION_RULE.id offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, action) == 4, "PB_APPLICATION_RULE.action offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, process) == 8, "PB_APPLICATION_RULE.process offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, target_hosts) == 12, "PB_APPLICATION_RULE.target_hosts offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, target_ports) == 16, "PB_APPLICATION_RULE.target_ports offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, target_domains) == 20, "PB_APPLICATION_RULE.target_domains offset changed");
_Static_assert(offsetof(PB_APPLICATION_RULE, protocol) == 24, "PB_APPLICATION_RULE.protocol offset changed");
#endif

_Static_assert(sizeof(PB_APPLICATION_STATS) == 48, "PB_APPLICATION_STATS size changed");
_Static_assert(offsetof(PB_APPLICATION_STATS, sent) == 0, "PB_APPLICATION_STATS.sent offset changed");
_Static_assert(offsetof(PB_APPLICATION_STATS, received) == 8, "PB_APPLICATION_STATS.received offset changed");
_Static_assert(offsetof(PB_APPLICATION_STATS, established) == 16, "PB_APPLICATION_STATS.established offset changed");
_Static_assert(offsetof(PB_APPLICATION_STATS, failed) == 24, "PB_APPLICATION_STATS.failed offset changed");
_Static_assert(offsetof(PB_APPLICATION_STATS, connect_ms) == 32, "PB_APPLICATION_STATS.connect_ms offset changed");
_Static_assert(offsetof(PB_APPLICATION_STATS, active) == 40, "PB_APPLICATION_STATS.active offset changed");

_Static_assert(sizeof(ProxyType) == 4 && PROXY_TYPE_HTTP == 0 && PROXY_TYPE_SOCKS5 == 1 && PROXY_TYPE_CHAIN == 2, "ProxyType ABI changed");
_Static_assert(sizeof(RuleAction) == 4 && RULE_ACTION_PROXY == 0 && RULE_ACTION_DIRECT == 1 && RULE_ACTION_BLOCK == 2, "RuleAction ABI changed");
_Static_assert(sizeof(RuleProtocol) == 4 && RULE_PROTOCOL_TCP == 0 && RULE_PROTOCOL_UDP == 1 && RULE_PROTOCOL_BOTH == 2, "RuleProtocol ABI changed");
_Static_assert(sizeof(BOOL) == 4 && PB_APPLICATION_RULE_MAX_ID == 65535u, "BOOL or PB_APPLICATION_RULE_MAX_ID ABI changed");

typedef BOOL   (*PFN_Start)(void);
typedef BOOL   (*PFN_Stop)(void);
typedef int    (*PFN_GetEngineState)(void);
typedef BOOL   (*PFN_ReplaceApplicationRules)(const PB_APPLICATION_RULE *, UINT32);
typedef BOOL   (*PFN_GetApplicationStats)(const UINT32 *, PB_APPLICATION_STATS *, UINT32);
typedef BOOL   (*PFN_MatchesProcess)(const char *, const char *);
typedef BOOL   (*PFN_ApplicationRunning)(void);
typedef UINT32 (*PFN_AddProxyConfig)(ProxyType, const char *, UINT16, const char *, const char *, BOOL);
typedef BOOL   (*PFN_EditProxyConfig)(UINT32, ProxyType, const char *, UINT16, const char *, const char *, BOOL);
typedef BOOL   (*PFN_DeleteProxyConfig)(UINT32);
typedef void   (*PFN_SetLocalBypassPorts)(const UINT16 *, UINT32);

static const char *const kRequiredExports[] = {
    "ProxyBridge_AddProxyConfig",
    "ProxyBridge_AddRule",
    "ProxyBridge_ApplicationRunning",
    "ProxyBridge_ClearConnectionLogs",
    "ProxyBridge_DeleteProxyConfig",
    "ProxyBridge_DeleteRule",
    "ProxyBridge_DisableRule",
    "ProxyBridge_EditProxyConfig",
    "ProxyBridge_EditRule",
    "ProxyBridge_EnableRule",
    "ProxyBridge_GetApplicationStats",
    "ProxyBridge_GetEngineState",
    "ProxyBridge_GetFlows",
    "ProxyBridge_GetRulePosition",
    "ProxyBridge_MatchesProcess",
    "ProxyBridge_MoveRuleToPosition",
    "ProxyBridge_ReplaceApplicationRules",
    "ProxyBridge_SetConnectionCallback",
    "ProxyBridge_SetEnabled",
    "ProxyBridge_SetLocalBypassPorts",
    "ProxyBridge_SetLogCallback",
    "ProxyBridge_SetLogEveryConnection",
    "ProxyBridge_SetTrafficLoggingEnabled",
    "ProxyBridge_Start",
    "ProxyBridge_Stop",
    "ProxyBridge_TestProxyConfig",
    "ProxyBridge_TestProxyConfigEx",
};

static void verify_dll_cycle(const wchar_t *dllPath, BOOL startEngine)
{
    HMODULE mod = LoadLibraryExW(dllPath, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(mod != NULL);
    if (!mod) return;

    for (size_t i = 0; i < ARRAYSIZE(kRequiredExports); i++)
        CHECK(GetProcAddress(mod, kRequiredExports[i]) != NULL);

    PFN_Start                   pStart   = (PFN_Start)(void *)GetProcAddress(mod, "ProxyBridge_Start");
    PFN_Stop                    pStop    = (PFN_Stop)(void *)GetProcAddress(mod, "ProxyBridge_Stop");
    PFN_GetEngineState          pState   = (PFN_GetEngineState)(void *)GetProcAddress(mod, "ProxyBridge_GetEngineState");
    PFN_ReplaceApplicationRules pReplace = (PFN_ReplaceApplicationRules)(void *)GetProcAddress(mod, "ProxyBridge_ReplaceApplicationRules");
    PFN_GetApplicationStats     pStats   = (PFN_GetApplicationStats)(void *)GetProcAddress(mod, "ProxyBridge_GetApplicationStats");
    PFN_MatchesProcess          pMatch   = (PFN_MatchesProcess)(void *)GetProcAddress(mod, "ProxyBridge_MatchesProcess");
    PFN_ApplicationRunning      pRunning = (PFN_ApplicationRunning)(void *)GetProcAddress(mod, "ProxyBridge_ApplicationRunning");
    PFN_AddProxyConfig          pAddCfg  = (PFN_AddProxyConfig)(void *)GetProcAddress(mod, "ProxyBridge_AddProxyConfig");
    PFN_EditProxyConfig         pEditCfg = (PFN_EditProxyConfig)(void *)GetProcAddress(mod, "ProxyBridge_EditProxyConfig");
    PFN_DeleteProxyConfig       pDelCfg  = (PFN_DeleteProxyConfig)(void *)GetProcAddress(mod, "ProxyBridge_DeleteProxyConfig");
    PFN_SetLocalBypassPorts     pBypass  = (PFN_SetLocalBypassPorts)(void *)GetProcAddress(mod, "ProxyBridge_SetLocalBypassPorts");

    CHECK(!pRunning());
    CHECK(pState() == 0);
    CHECK(!pStop());

    /* Proxy config lifecycle (plain proxies + chain) */
    UINT32 id1 = pAddCfg(PROXY_TYPE_SOCKS5, "127.0.0.1", 7890, "", "", TRUE);
    UINT32 id2 = pAddCfg(PROXY_TYPE_HTTP, "127.0.0.1", 7891, "", "", FALSE);
    CHECK(id1 > 0 && id2 > 0 && id1 != id2);
    CHECK(pEditCfg(id1, PROXY_TYPE_SOCKS5, "127.0.0.1", 7897, "u", "p", TRUE));
    char chain_spec[32];
    snprintf(chain_spec, sizeof(chain_spec), "%u,%u", id1, id2);
    UINT32 idChain = pAddCfg(PROXY_TYPE_CHAIN, chain_spec, 1, "", "", FALSE);
    CHECK(idChain > 0);
    CHECK(pDelCfg(idChain));

    /* Local bypass ports update and clear */
    const UINT16 ports[] = { 7890, 7897, 7897, 0, 9090 };
    pBypass(ports, 5);
    pBypass(NULL, 0);

    /* Process matcher */
    CHECK(pMatch("chrome.exe;msedge.exe", "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"));
    CHECK(!pMatch("chrome.exe", "firefox.exe"));
    CHECK(!pMatch(NULL, "chrome.exe"));

    /* Atomic application rule replace + validation + stats query */
    const PB_APPLICATION_RULE rules[] = {
        { 0, RULE_ACTION_DIRECT, "mihomo.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
        { 42, RULE_ACTION_PROXY, "chrome.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
        { 43, RULE_ACTION_BLOCK, "telemetry.exe", "*", "*", "*", RULE_PROTOCOL_UDP },
    };
    CHECK(pReplace(rules, 3));
    const PB_APPLICATION_RULE bad[] = {
        { 0, RULE_ACTION_PROXY, "mihomo.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },   /* ID 0 must be DIRECT */
    };
    CHECK(!pReplace(bad, 1));
    const PB_APPLICATION_RULE bad2[] = {
        { 42, RULE_ACTION_PROXY, "chrome.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },
        { 0, RULE_ACTION_DIRECT, "mihomo.exe", "*", "*", "*", RULE_PROTOCOL_BOTH },  /* ID 0 must be index 0 */
    };
    CHECK(!pReplace(bad2, 2));

    UINT32 qids[2] = { 42, 43 };
    PB_APPLICATION_STATS st[2];
    memset(st, 0xAA, sizeof(st));
    CHECK(pStats(qids, st, 2));
    CHECK(st[0].sent == 0 && st[0].received == 0 && st[0].established == 0 && st[0].failed == 0 && st[0].connect_ms == 0 && st[0].active == 0);
    CHECK(st[1].sent == 0 && st[1].received == 0 && st[1].active == 0);
    UINT32 badId = 0;
    CHECK(!pStats(&badId, st, 1));

    CHECK(pReplace(NULL, 0));
    if (startEngine)
    {
        /* Explicit opt-in real engine lifecycle check (requires Administrator + WinDivert in isolated environment) */
        CHECK(pStart());
        CHECK(pRunning());
        CHECK(!pStart());   /* duplicate Start while running must be rejected */
        Sleep(250);
        CHECK(pStop());
        CHECK(!pRunning());
        CHECK(!pStop());    /* second Stop while already stopped returns FALSE */
    }
    CHECK(pDelCfg(id2) && pDelCfg(id1));
    CHECK(FreeLibrary(mod));
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t pathBuf[MAX_PATH] = {0};
    const wchar_t *dllPath = NULL;
    BOOL startEngine = FALSE;
    for (int i = 1; i < argc; i++)
    {
        if (wcscmp(argv[i], L"--start-engine") == 0)
            startEngine = TRUE;
        else if (argv[i][0] && dllPath == NULL)
            dllPath = argv[i];
    }
    if (dllPath == NULL)
    {
        DWORD n = GetModuleFileNameW(NULL, pathBuf, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
        {
            while (n > 0 && pathBuf[n - 1] != L'\\' && pathBuf[n - 1] != L'/') n--;
            pathBuf[n] = L'\0';
            wcsncat_s(pathBuf, MAX_PATH, L"ProxyBridgeCore.dll", _TRUNCATE);
            dllPath = pathBuf;
        }
        else
        {
            dllPath = L"ProxyBridgeCore.dll";
        }
    }
    for (int cycle = 0; cycle < 3; cycle++)
        verify_dll_cycle(dllPath, startEngine);
    return pbtest_done("test_abi_verge");
}
