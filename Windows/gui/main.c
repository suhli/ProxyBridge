// ProxyBridge GUI.
//
// Drives ProxyBridgeCore.dll and reads/writes %APPDATA%\ProxyBridge settings.json +
// *.pbprofile files.
//
// Threading: DLL log/connection callbacks fire on native threads; each formats a line and
// PostMessage()s a heap wide-string to the UI thread, which appends it and frees it.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <tlhelp32.h>
#include <commctrl.h>
#include <commdlg.h>
#define COBJMACROS
#include <shobjidl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <stdio.h>
#include <stdlib.h>
#include "res/resource.h"
#include "api/pb_api.h"
#include "api/pb_ipc.h"
#include "profile/profile.h"
#include "loc/loc.h"
#include "modern/stats_manager.h"
#include "modern/d2d_renderer.h"
#include "modern/window_osd.h"
#include "modern/overlay_dispatcher.h"
#include "modern/floating_capsule.h"
#include "modern/main_window_modern.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "uxtheme.lib")

// dark theme
#define C_BG      RGB(0x1E, 0x1E, 0x1E)   // window / edit background
#define C_PANEL   RGB(0x25, 0x25, 0x26)   // strip background
#define C_TEXT    RGB(0xD4, 0xD4, 0xD4)
#define C_DIM     RGB(0x8A, 0x8A, 0x8A)
#define C_TAB     RGB(0x2D, 0x2D, 0x30)   // inactive tab
#define C_TABSEL  RGB(0x1E, 0x1E, 0x1E)   // active tab (matches content)
#define C_TABHOT  RGB(0x3E, 0x3E, 0x42)   // hovered tab
#define C_ACCENT  RGB(0x00, 0x7A, 0xCC)   // active-tab top strip
#define C_MENU    RGB(0x2D, 0x2D, 0x30)
#define C_MENUHOT RGB(0x3E, 0x3E, 0x46)
#define C_LINE    RGB(0x3F, 0x3F, 0x46)
#define C_WARN    RGB(0xD7, 0xA5, 0x22)   // amber hint for the UDP note

static HBRUSH g_brBg, g_brPanel, g_brTab, g_brTabSel, g_brTabHot, g_brAccent, g_brMenu, g_brMenuHot;
static int    g_tabHot = -1;   // hovered tab index (owner-draw)
static BOOL   g_uiIsDark = TRUE;
static HBRUSH g_brModernBg = NULL;
static HBRUSH g_brModernCard = NULL;
static RECT   g_rcSearchCard = {0};
static RECT   g_rcLogCard = {0};
static BOOL   g_searchFocused = FALSE;
static int    g_curLogSubTab = 0;

static COLORREF UiClrBg(void)   { return g_uiIsDark ? MODERN_RGB_BG_DARK   : MODERN_RGB_BG_LIGHT; }
static COLORREF UiClrCard(void) { return g_uiIsDark ? MODERN_RGB_CARD_DARK : MODERN_RGB_CARD_LIGHT; }
static COLORREF UiClrText(void) { return g_uiIsDark ? MODERN_RGB_TEXT_DARK : MODERN_RGB_TEXT_LIGHT; }
static COLORREF UiClrDim(void)  { return g_uiIsDark ? RGB(0x9A, 0xA0, 0xAA) : RGB(0x6B, 0x72, 0x80); }
static COLORREF UiClrLine(void) { return g_uiIsDark ? C_LINE                : RGB(0xDC, 0xE1, 0xE8); }

// Undocumented immersive-menu messages (as used by Windows Terminal's dark-mode shim).
#define WM_UAHDRAWMENU     0x0091
#define WM_UAHDRAWMENUITEM 0x0092
typedef union { struct { DWORD cx, cy; } rgsizeBar[2]; struct { DWORD cx, cy; } rgsizePopup[4]; } UAHMENUITEMMETRICS;
typedef struct { DWORD rgcx[4]; DWORD fUpdateMaxWidths : 2; } UAHMENUPOPUPMETRICS;
typedef struct { HMENU hmenu; HDC hdc; DWORD dwFlags; } UAHMENU;
typedef struct { int iPosition; UAHMENUITEMMETRICS umim; UAHMENUPOPUPMETRICS umpm; } UAHMENUITEM;
typedef struct { DRAWITEMSTRUCT dis; UAHMENU um; UAHMENUITEM umi; } UAHDRAWMENUITEM;

// uxtheme.dll dark-mode ordinals (1903+). Loaded dynamically.
typedef enum { APPMODE_DEFAULT, APPMODE_ALLOWDARK, APPMODE_FORCEDARK, APPMODE_FORCELIGHT, APPMODE_MAX } PreferredAppMode;
typedef PreferredAppMode (WINAPI *fnSetPreferredAppMode)(PreferredAppMode);
typedef BOOL (WINAPI *fnAllowDarkModeForWindow)(HWND, BOOL);
typedef void (WINAPI *fnFlushMenuThemes)(void);

#define WM_APP_LOG   (WM_APP + 1)
#define WM_APP_CONN  (WM_APP + 2)
#define WM_APP_TRAY  (WM_APP + 3)
#define WM_APP_TESTLINE (WM_APP + 4)   // proxy-checker worker -> one log line
#define WM_APP_TESTDONE (WM_APP + 5)   // proxy-checker worker -> testing finished

#define APP_TITLE     L"ProxyBridge"
#define WND_CLASS     L"ProxyBridgeNativeMainWnd"
#define MAX_LOG_CHARS 60000

// globals
static PBApi     g_api;
static HWND      g_hMain, g_hTab, g_hConnLog, g_hActLog;
static HWND      g_hConnSearch, g_hConnClear, g_hActSearch, g_hActClear;
static HFONT     g_hIcon;                 // Segoe MDL2 Assets glyph font for the menu-bar icons
static HFONT     g_hMenuFont;             // menu-bar font (owner-drawn top items => taller bar)
static RECT      g_rcTbSet, g_rcTbRules;  // menu-bar icon hit-rects (window-relative)
static int       g_tbHot = -1;            // hovered menu-bar icon: 0 = settings, 1 = rules
#define MENUBAR_EXTRA 12                  // extra height added to the menu row
#define IDC_CONN_SEARCH 3001
#define IDC_CONN_CLEAR  3002
#define IDC_ACT_SEARCH  3003
#define IDC_ACT_CLEAR          3004
#define IDM_SET_OSD_SETTINGS   3090
#define IDM_SET_CAPSULE_TOGGLE 3091

// Per-log line store so the search box can filter without losing lines. New lines append to
// the edit only when they match the active filter; changing the filter re-renders from here.
#define LOG_MAX_LINES 4000
#define LOG_PEND_MAX  8000
typedef struct {
    HWND     edit;
    wchar_t* lines[LOG_MAX_LINES];
    int      count;
    wchar_t  filter[128];
    wchar_t* pend[LOG_PEND_MAX];   // queued by native callback threads, drained by the UI timer
    int      pendCount;
    CRITICAL_SECTION lock;
} LogStore;
static LogStore g_connStore, g_actStore;
#define TIMER_LOG   1              // batched log-flush timer
#define TIMER_STATS 3              // 1000ms PID stats & process-tree aggregation timer
static int g_idleTicks = 0;        // consecutive idle flushes (for working-set trim)
static HFONT     g_hMono, g_hUi;

// Text scale. g_dpi is the system DPI (the app is system-DPI aware, so nothing is scaled for
// us); g_zoom is the user's extra text-size percentage (Settings > Text Size, Ctrl+wheel,
// Ctrl +/-/0). Fonts and the main-window layout metrics go through Sc() so the UI stays
// readable on high-DPI screens and can be enlarged on any screen.
static int g_dpi = 96, g_zoom = 100;
static int Sc(int px) { return MulDiv(px, g_dpi * g_zoom, 96 * 100); }
static HINSTANCE g_hInst;
static NOTIFYICONDATAW g_tray;
static BOOL      g_trayAdded = FALSE;
static UINT      g_wmTaskbarCreated = 0;   // shell broadcast when the taskbar reappear
static BOOL      g_reallyExit = FALSE;
static BOOL      g_started = FALSE;

static PBProfile g_profile;
static ModernUiConfig g_modernCfg;
static wchar_t   g_activeProfile[PB_NAME_MAX] = L"Default";
static BOOL      g_trafficLog = TRUE, g_closeToTray = TRUE;
static BOOL      g_proxyEnabled = TRUE;   // main switch; not saved: ProxyBridge always starts enabled
static BOOL      g_startup = FALSE;   // "Run at Startup" (schtasks logon task)
static BOOL      g_logEvery = FALSE;   // log every new connection (no de-duplication); saved per profile
static BOOL      g_autoClear = TRUE;  // auto-clear logs past a line threshold to save memory
#define AUTO_CLEAR_LINES 500
static PBFilter  g_flt[PB_MAX_FILTER];  // connection-log filter snapshot (read by native cb)
static int       g_fltCount = 0;

static wchar_t   g_profNames[64][PB_NAME_MAX];
static int       g_profCount = 0;
static wchar_t   g_nameResult[PB_NAME_MAX];
static HMENU     g_switchMenu = NULL;   // the Profile > Switch submenu (rebuilt on demand)

// small helpers
static void W2Ux(const wchar_t* w, char* out, int cch)
{
    if (cch <= 0) return;
    out[0] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w ? w : L"", -1, out, cch, NULL, NULL)) out[0] = 0;   // too small: empty, never unterminated
}

static wchar_t* U2Wdup(const char* s)
{
    if (!s) s = "";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static int ProtoIdx(const wchar_t* s)  { if (!_wcsicmp(s, L"UDP")) return 1; if (!_wcsicmp(s, L"BOTH")) return 2; return 0; }
static int ActionIdx(const wchar_t* s) { if (!_wcsicmp(s, L"DIRECT")) return 1; if (!_wcsicmp(s, L"BLOCK")) return 2; return 0; }
static const wchar_t* ProtoName(int i)  { return i == 1 ? L"UDP" : i == 2 ? L"BOTH" : L"TCP"; }

// log panel + connection filters (split out)
static void CfgSummary(const PBConfig* c, wchar_t* out, int cch);   // defined below, the Flows tab uses it
#include "ui/logview.h"
#include "ui/flows.h"

// forward decls
static void SaveActive(void);
static void SyncModernFromProfile(void);
static void SyncModernToProfile(void);
static void ApplyModernThemeAll(HWND hwnd);
static void SyncMainTabVisibility(void);
static void RebuildThemeBrushes(BOOL isDark);
static void InitDarkMode(HWND hwnd);
static void DrawMenuBar2(HWND hwnd);
static UINT32 ResolveNativeCfg(UINT32 storedId);
static UINT32 EffectiveDefaultCfg(void);
static void ResyncDefaultRules(void);
static UINT32 EngineAddCfg(const PBConfig* c);
static BOOL   EngineEditCfg(const PBConfig* c);
static void ApplyConfigs(void);
static void ApplyRules(void);
static void UnapplyProfile(void);
static void SwitchToProfile(const wchar_t* name);
static void RebuildProfileMenu(HWND hwnd);
static void UpdateTitle(void);
static void SyncMenuChecks(HWND hwnd);
static void BuildMainMenu(HWND hwnd);
static void ApplyZoom(HWND hwnd);
static void RelocalizeUI(HWND hwnd);
static UINT32 EngineAddRule(PBRule* r);
static void EngineEditRule(PBRule* r);
INT_PTR CALLBACK ServersDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK ServerEditDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK RulesDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK RuleEditDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK FiltersDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK FilterEditDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK NameDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK AboutDlgProc(HWND, UINT, WPARAM, LPARAM);

// DLL callbacks (native thread)
static void PBLogCb(const char* message)
{
    if (!g_hMain) return;
    wchar_t* body = U2Wdup(message);
    if (!body) return;
    wchar_t ts[16]; GetTimePrefix(ts, 16);
    size_t n = wcslen(ts) + wcslen(body) + 3;
    wchar_t* line = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (line) { _snwprintf_s(line, n, _TRUNCATE, L"%s%s\r\n", ts, body); LogStoreQueue(&g_actStore, line); }
    free(body);
}

static void PBConnCb(const char* proc, DWORD pid, const char* ip, unsigned short port, const char* info)
{
    if (!g_hMain || !g_trafficLog) return;
    wchar_t *wp = U2Wdup(proc), *wi = U2Wdup(ip), *wf = U2Wdup(info);
    // Connection-log filters: derive protocol/action from the proxy_info and drop non-matches.
    if (g_fltCount > 0)
    {
        wchar_t wport[16]; _snwprintf_s(wport, 16, _TRUNCATE, L"%u", port);
        const wchar_t* proto  = (info && strstr(info, "(UDP)")) ? L"UDP" : L"TCP";
        const wchar_t* action = (info && _strnicmp(info, "Direct", 6) == 0) ? L"Direct"
                              : (info && _strnicmp(info, "Block",  5) == 0) ? L"Blocked" : L"Proxy";
        // the engine sends "name (ip)" when it knows the name: the IP filter must still see the bare IP
        const wchar_t* fip = wi ? wi : L"";
        const wchar_t* open = wcsrchr(fip, L'(');
        wchar_t ipOnly[64];
        if (open && open > fip && open[-1] == L' ') { lstrcpynW(ipOnly, open + 1, 64); size_t l = wcslen(ipOnly); if (l && ipOnly[l - 1] == L')') ipOnly[l - 1] = 0; fip = ipOnly; }
        if (!PassesLogFilters(wp ? wp : L"", fip, wport, proto, action))
        { free(wp); free(wi); free(wf); return; }
    }
    wchar_t ts[16]; GetTimePrefix(ts, 16);
    size_t n = 64 + (wp ? wcslen(wp) : 0) + (wi ? wcslen(wi) : 0) + (wf ? wcslen(wf) : 0);
    wchar_t* line = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (line)
    {
        _snwprintf_s(line, n, _TRUNCATE, L"%s%s (PID:%lu) -> %s:%u  via %s\r\n",
                   ts, wp ? wp : L"?", pid, wi ? wi : L"?", port, wf ? wf : L"?");
        LogStoreQueue(&g_connStore, line);
    }
    free(wp); free(wi); free(wf);
}

// profile apply / persist
static void SaveActive(void) { PB_ProfileSave(g_activeProfile, &g_profile); }

static UINT32 EffectiveDefaultCfg(void) { return PB_EffectiveDefaultCfg(&g_profile); }

// Send the rules that follow the default again, after the default (or the server list) changed.
static void ResyncDefaultRules(void)
{
    for (int i = 0; i < g_profile.ruleCount; i++)
        if (_wcsicmp(g_profile.rule[i].action, L"PROXY") == 0 && g_profile.rule[i].cfgStoredId == 0 && g_profile.rule[i].nativeId)
            EngineEditRule(&g_profile.rule[i]);
}

// The engine id for a rule's proxy. 0 stays "the engine's first proxy" (no proxy chosen yet). A proxy or chain that
// is gone, or that could not be added to the engine (a missing hop), gets an id no config has: the rule goes direct.
#define PB_NO_PROXY 0xFFFFFFFFu
static UINT32 ResolveNativeCfg(UINT32 storedId)
{
    if (storedId == 0) storedId = EffectiveDefaultCfg();
    for (int i = 0; i < g_profile.cfgCount; i++)
        if (g_profile.cfg[i].storedId == storedId) return g_profile.cfg[i].nativeId ? g_profile.cfg[i].nativeId : PB_NO_PROXY;
    return storedId ? PB_NO_PROXY : 0;
}

// "host:port", or for a chain the names of its proxies joined with " > ".
static void CfgSummary(const PBConfig* c, wchar_t* out, int cch)
{
    if (!PB_IS_CHAIN(c)) { _snwprintf_s(out, cch, _TRUNCATE, L"%s:%s", c->host, c->port); return; }
    out[0] = 0;
    for (int k = 0; k < c->chainN; k++)
    {
        const wchar_t* nm = L"?";
        for (int i = 0; i < g_profile.cfgCount; i++)
            if (g_profile.cfg[i].storedId == c->chain[k]) { nm = g_profile.cfg[i].name[0] ? g_profile.cfg[i].name : g_profile.cfg[i].host; break; }
        size_t used = wcslen(out);
        _snwprintf_s(out + used, cch - used, _TRUNCATE, L"%s%s", k ? L" > " : L"", nm);
    }
}

// The engine knows a chain by the engine ids of its hops ("3,1,2"). FALSE when a hop is not in the engine.
static BOOL ChainEngineList(const PBConfig* c, char* out, size_t cch)
{
    out[0] = 0;
    if (c->chainN < 2) return FALSE;
    for (int k = 0; k < c->chainN; k++)
    {
        UINT32 nid = 0;
        for (int i = 0; i < g_profile.cfgCount; i++)
            if (g_profile.cfg[i].storedId == c->chain[k] && !PB_IS_CHAIN(&g_profile.cfg[i])) nid = g_profile.cfg[i].nativeId;
        if (!nid) return FALSE;
        size_t used = strlen(out);
        _snprintf_s(out + used, cch - used, _TRUNCATE, "%s%u", k ? "," : "", (unsigned)nid);
    }
    return TRUE;
}

// Add / edit one proxy or chain in the engine. Returns the engine id (0 = failed) / success.
static UINT32 EngineAddCfg(const PBConfig* c)
{
    char h[256], u[256], p[256];
    if (PB_IS_CHAIN(c))
    {
        char ids[128];
        return ChainEngineList(c, ids, sizeof(ids)) ? g_api.AddProxyConfig(PB_PROXY_CHAIN, ids, 1, "", "", FALSE) : 0;
    }
    W2Ux(c->host, h, sizeof(h)); W2Ux(c->user, u, sizeof(u)); W2Ux(c->pass, p, sizeof(p));
    return g_api.AddProxyConfig((_wcsicmp(c->type, L"HTTP") == 0) ? PB_PROXY_HTTP : PB_PROXY_SOCKS5,
                                h, (unsigned short)_wtoi(c->port), u, p, c->sendDomain ? TRUE : FALSE);
}
static BOOL EngineEditCfg(const PBConfig* c)
{
    char h[256], u[256], p[256];
    if (PB_IS_CHAIN(c))
    {
        char ids[128];
        return ChainEngineList(c, ids, sizeof(ids)) && g_api.EditProxyConfig(c->nativeId, PB_PROXY_CHAIN, ids, 1, "", "", FALSE);
    }
    W2Ux(c->host, h, sizeof(h)); W2Ux(c->user, u, sizeof(u)); W2Ux(c->pass, p, sizeof(p));
    return g_api.EditProxyConfig(c->nativeId, (_wcsicmp(c->type, L"HTTP") == 0) ? PB_PROXY_HTTP : PB_PROXY_SOCKS5,
                                 h, (unsigned short)_wtoi(c->port), u, p, c->sendDomain ? TRUE : FALSE);
}

static void ApplyConfigs(void)
{
    // proxies first, then chains: a chain is sent as the engine ids of its proxies
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < g_profile.cfgCount; i++)
        {
            PBConfig* c = &g_profile.cfg[i];
            if (PB_IS_CHAIN(c) != (pass == 1)) continue;
            c->nativeId = EngineAddCfg(c);
            if (c->storedId == 0) c->storedId = PB_AllocConfigId(&g_profile);
        }
}

// The UTF-8 strings of one rule, in a single heap block (worst case 3 bytes per UTF-16 unit, so nothing is
// ever cut). The GUI keeps IPs and domain names in one list; the engine takes them as two.
typedef struct { char proc[PB_APPS_MAX * 3 + 4]; char ports[128 * 3 + 4]; char ips[PB_HOSTS_MAX * 3 + 4]; char doms[PB_HOSTS_MAX * 3 + 4]; } EngineStr;

static EngineStr* EngineStrings(const PBRule* r)
{
    EngineStr* s = (EngineStr*)malloc(sizeof(*s));
    size_t n = wcslen(r->hosts) + 2;
    wchar_t* wi = (wchar_t*)malloc(n * sizeof(wchar_t));
    wchar_t* wd = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (!s || !wi || !wd) { free(s); free(wi); free(wd); return NULL; }
    PB_HostsSplit(r->hosts, wi, n, wd, n);
    W2Ux(r->proc, s->proc, sizeof(s->proc)); W2Ux(r->ports, s->ports, sizeof(s->ports));
    W2Ux(wi, s->ips, sizeof(s->ips)); W2Ux(wd, s->doms, sizeof(s->doms));
    free(wi); free(wd);
    return s;
}

static void ApplyRules(void)
{
    for (int i = 0; i < g_profile.ruleCount; i++)
    {
        PBRule* r = &g_profile.rule[i];
        EngineStr* s = EngineStrings(r);
        if (!s) continue;
        r->nativeId = g_api.AddRule(s->proc, s->ips, s->ports, s->doms,
                                    (PBRuleProtocol)ProtoIdx(r->proto), (PBRuleAction)ActionIdx(r->action),
                                    ResolveNativeCfg(r->cfgStoredId), r->localhost != 0);
        if (r->nativeId && !r->enabled) g_api.DisableRule(r->nativeId);
        free(s);
    }
}

// Add one rule to the engine, returning its (stable) native id. Enable state applied too.
static UINT32 EngineAddRule(PBRule* r)
{
    EngineStr* s = EngineStrings(r);
    if (!s) return 0;
    UINT32 id = g_api.AddRule(s->proc, s->ips, s->ports, s->doms,
                              (PBRuleProtocol)ProtoIdx(r->proto), (PBRuleAction)ActionIdx(r->action),
                              ResolveNativeCfg(r->cfgStoredId), r->localhost != 0);
    if (id && !r->enabled) g_api.DisableRule(id);
    free(s);
    return id;
}
// Edit an existing rule in place - keeps the same native id and list position.
static void EngineEditRule(PBRule* r)
{
    EngineStr* s = EngineStrings(r);
    if (!s) return;
    g_api.EditRule(r->nativeId, s->proc, s->ips, s->ports, s->doms,
                   (PBRuleProtocol)ProtoIdx(r->proto), (PBRuleAction)ActionIdx(r->action),
                   ResolveNativeCfg(r->cfgStoredId), r->localhost != 0);
    if (r->enabled) g_api.EnableRule(r->nativeId); else g_api.DisableRule(r->nativeId);
    free(s);
}

static void UnapplyProfile(void)
{
    for (int i = 0; i < g_profile.ruleCount; i++) if (g_profile.rule[i].nativeId) g_api.DeleteRule(g_profile.rule[i].nativeId);
    for (int i = 0; i < g_profile.cfgCount; i++) if (g_profile.cfg[i].nativeId) g_api.DeleteProxyConfig(g_profile.cfg[i].nativeId);
}

static void SwitchToProfile(const wchar_t* name)
{
    UnapplyProfile();
    PB_SetActiveProfile(name);
    lstrcpynW(g_activeProfile, name, PB_NAME_MAX);
    PB_ProfileLoad(name, &g_profile);
    g_trafficLog = g_profile.trafficLogging;
    g_closeToTray = g_profile.closeToTray;
    g_autoClear = g_profile.autoClearLogs;
    g_logEvery = g_profile.logEveryConnection != 0;
    if (g_profile.fontZoom != g_zoom) { g_zoom = g_profile.fontZoom; ApplyZoom(g_hMain); }
    SyncModernFromProfile();
    OverlayDispatcher_SetConfig(&g_modernCfg);
    FloatingCapsule_ApplyConfig(&g_modernCfg);
    ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
    ModernMain_RefreshRules(&g_profile);
    ApplyModernThemeAll(g_hMain);
    ApplyFilterSnapshot();
    g_api.SetTrafficLoggingEnabled(g_trafficLog);
    g_api.SetLogEveryConnection(g_logEvery);
    ApplyConfigs();
    ApplyRules();
    SyncMenuChecks(g_hMain);
    RebuildProfileMenu(g_hMain);
    UpdateTitle();
}

static void UpdateTitle(void)
{
    wchar_t t[160]; _snwprintf_s(t, 160, _TRUNCATE, L"%s - %s%s", APP_TITLE, g_activeProfile, g_proxyEnabled ? L"" : T(S_TITLE_PAUSED));
    SetWindowTextW(g_hMain, t);
}

// Add an owner-drawn top-level menu item (so the menu row can be taller). The label pointer
// (a stable T() string) is kept as item data (for WM_DRAWITEM) and as the string (so Alt
// mnemonics still work).
static void AppendTopMenu(HMENU bar, HMENU sub, const wchar_t* label)
{
    MENUITEMINFOW mii; ZeroMemory(&mii, sizeof(mii)); mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_FTYPE | MIIM_SUBMENU | MIIM_DATA | MIIM_STRING;
    mii.fType = MFT_OWNERDRAW;
    mii.hSubMenu = sub;
    mii.dwItemData = (ULONG_PTR)label;
    mii.dwTypeData = (LPWSTR)label;
    mii.cch = (UINT)lstrlenW(label);
    InsertMenuItemW(bar, GetMenuItemCount(bar), TRUE, &mii);
}

static void SyncModernFromProfile(void)
{
    ModernUiConfig_Defaults(&g_modernCfg);
    g_modernCfg.themeMode      = g_profile.themeMode;
    g_modernCfg.capsuleEnabled = g_profile.capsuleEnabled != 0;
    g_modernCfg.capsuleTopmost = g_profile.capsuleTopmost != 0;
    g_modernCfg.capsuleX       = g_profile.capsuleHasPos ? g_profile.capsuleX : MODERN_POS_UNSET;
    g_modernCfg.capsuleY       = g_profile.capsuleHasPos ? g_profile.capsuleY : MODERN_POS_UNSET;
    g_modernCfg.osdEnabled     = g_profile.osdEnabled != 0;
    g_modernCfg.osdCompactMode = g_profile.osdCompactMode != 0;
    g_modernCfg.rtssEnabled    = g_profile.rtssEnabled != 0;
    g_modernCfg.osdAnchor      = g_profile.osdAnchor;
    g_modernCfg.osdOffsetX     = g_profile.osdOffsetX;
    g_modernCfg.osdOffsetY     = g_profile.osdOffsetY;
    g_modernCfg.osdOpacity       = g_profile.osdOpacity;
    g_modernCfg.osdSizePx        = g_profile.osdSizePx;
    g_modernCfg.osdFontWeight    = g_profile.osdFontWeight;
    g_modernCfg.osdBgTransparent = g_profile.osdBgTransparent != 0;
    g_modernCfg.osdUseCustomBg   = g_profile.osdUseCustomBg != 0;
    g_modernCfg.osdBgColor       = g_profile.osdBgColor;
    g_modernCfg.osdUseCustomText = g_profile.osdUseCustomText != 0;
    g_modernCfg.osdTextColor     = g_profile.osdTextColor;
    ModernUiConfig_Sanitize(&g_modernCfg);
}

static void SyncModernToProfile(void)
{
    ModernUiConfig_Sanitize(&g_modernCfg);
    g_profile.themeMode      = g_modernCfg.themeMode;
    g_profile.capsuleEnabled = g_modernCfg.capsuleEnabled ? 1 : 0;
    g_profile.capsuleTopmost = g_modernCfg.capsuleTopmost ? 1 : 0;
    g_profile.capsuleHasPos  = (g_modernCfg.capsuleX != MODERN_POS_UNSET && g_modernCfg.capsuleY != MODERN_POS_UNSET) ? 1 : 0;
    g_profile.capsuleX       = g_profile.capsuleHasPos ? g_modernCfg.capsuleX : 0;
    g_profile.capsuleY       = g_profile.capsuleHasPos ? g_modernCfg.capsuleY : 0;
    g_profile.osdEnabled     = g_modernCfg.osdEnabled ? 1 : 0;
    g_profile.osdCompactMode = g_modernCfg.osdCompactMode ? 1 : 0;
    g_profile.rtssEnabled    = g_modernCfg.rtssEnabled ? 1 : 0;
    g_profile.osdAnchor      = g_modernCfg.osdAnchor;
    g_profile.osdOffsetX     = g_modernCfg.osdOffsetX;
    g_profile.osdOffsetY     = g_modernCfg.osdOffsetY;
    g_profile.osdOpacity       = g_modernCfg.osdOpacity;
    g_profile.osdSizePx        = g_modernCfg.osdSizePx;
    g_profile.osdFontWeight    = g_modernCfg.osdFontWeight;
    g_profile.osdBgTransparent = g_modernCfg.osdBgTransparent ? 1 : 0;
    g_profile.osdUseCustomBg   = g_modernCfg.osdUseCustomBg ? 1 : 0;
    g_profile.osdBgColor       = g_modernCfg.osdBgColor & 0x00FFFFFFu;
    g_profile.osdUseCustomText = g_modernCfg.osdUseCustomText ? 1 : 0;
    g_profile.osdTextColor     = g_modernCfg.osdTextColor & 0x00FFFFFFu;
}

static BOOL MainRuleResolver(const wchar_t* appName, wchar_t* ruleOut, size_t ruleCch, void* user)
{
    (void)user;
    return ModernMain_ResolveRuleForApp(&g_profile, appName, ruleOut, ruleCch);
}

static void ApplyModernThemeAll(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd)) return;
    g_uiIsDark = D2d_ResolveDarkMode(g_modernCfg.themeMode);
    RebuildThemeBrushes(g_uiIsDark);
    if (g_brModernBg) DeleteObject(g_brModernBg);
    g_brModernBg = CreateSolidBrush(UiClrBg());
    if (g_brModernCard) DeleteObject(g_brModernCard);
    g_brModernCard = CreateSolidBrush(UiClrCard());

    InitDarkMode(hwnd);
    ModernMain_ApplyTheme(hwnd, g_uiIsDark);
    const wchar_t* expTheme = g_uiIsDark ? L"DarkMode_Explorer" : L"Explorer";
    const wchar_t* cfdTheme = g_uiIsDark ? L"DarkMode_CFD"      : L"Explorer";
    if (g_hConnLog)    SetWindowTheme(g_hConnLog,    expTheme, NULL);
    if (g_hActLog)     SetWindowTheme(g_hActLog,     expTheme, NULL);
    if (g_hTab)        SetWindowTheme(g_hTab,        expTheme, NULL);
    if (g_hConnSearch) SetWindowTheme(g_hConnSearch, cfdTheme, NULL);
    if (g_hActSearch)  SetWindowTheme(g_hActSearch,  cfdTheme, NULL);
    if (g_hConnClear)  SetWindowTheme(g_hConnClear,  expTheme, NULL);
    if (g_hActClear)   SetWindowTheme(g_hActClear,   expTheme, NULL);
    if (g_hFlowsClear) SetWindowTheme(g_hFlowsClear, expTheme, NULL);
    if (g_hFlows)
    {
        COLORREF bg  = g_uiIsDark ? MODERN_RGB_CARD_DARK : MODERN_RGB_CARD_LIGHT;
        COLORREF txt = g_uiIsDark ? MODERN_RGB_TEXT_DARK : MODERN_RGB_TEXT_LIGHT;
        ListView_SetBkColor(g_hFlows, bg);
        ListView_SetTextBkColor(g_hFlows, bg);
        ListView_SetTextColor(g_hFlows, txt);
        SetWindowTheme(g_hFlows, expTheme, NULL);
        InvalidateRect(g_hFlows, NULL, TRUE);
    }
    FloatingCapsule_ApplyConfig(&g_modernCfg);
    OverlayDispatcher_SetConfig(&g_modernCfg);
    WindowOsd_SyncSettingsTheme();
    RedrawWindow(hwnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    DrawMenuBar2(hwnd);
}

static void OnModernOsdCfgChanged(const ModernUiConfig* cfg, void* user)
{
    (void)user;
    if (!cfg) return;
    g_modernCfg = *cfg;
    SyncModernToProfile();
    SaveActive();
    OverlayDispatcher_SetConfig(&g_modernCfg);
    FloatingCapsule_ApplyConfig(&g_modernCfg);
    ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
}

static void OnModernMainAction(ModernMainAction action, int param, void* user)
{
    (void)user;
    switch (action)
    {
    case MODERN_ACT_TOGGLE_PROXY:
        SendMessageW(g_hMain, WM_COMMAND, IDM_PROXY_ENABLE, 0);
        break;
    case MODERN_ACT_TOGGLE_CAPSULE:
        g_modernCfg.capsuleEnabled = !g_modernCfg.capsuleEnabled;
        SyncModernToProfile(); SaveActive();
        FloatingCapsule_ApplyConfig(&g_modernCfg);
        ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
        SyncMenuChecks(g_hMain);
        break;
    case MODERN_ACT_TOGGLE_OSD:
        g_modernCfg.osdEnabled = !g_modernCfg.osdEnabled;
        SyncModernToProfile(); SaveActive();
        OverlayDispatcher_SetConfig(&g_modernCfg);
        FloatingCapsule_ApplyConfig(&g_modernCfg);
        ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
        break;
    case MODERN_ACT_CYCLE_THEME:
        g_modernCfg.themeMode = (g_modernCfg.themeMode + 1) % 3;
        SyncModernToProfile(); SaveActive();
        ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
        ApplyModernThemeAll(g_hMain);
        break;
    case MODERN_ACT_OPEN_TELEMETRY:
        WindowOsd_ShowSettingsWindow(g_hMain, &g_modernCfg, OnModernOsdCfgChanged, NULL);
        break;
    case MODERN_ACT_OPEN_SERVERS:
        DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_SERVERS), g_hMain, ServersDlgProc);
        ModernMain_RefreshRules(&g_profile);
        break;
    case MODERN_ACT_TAB_CHANGED:
        SyncMainTabVisibility();
        if (param == MODERN_MAIN_TAB_RULES) ModernMain_RefreshRules(&g_profile);
        break;
    case MODERN_ACT_RULE_ADD:
    {
        if (g_profile.ruleCount >= PB_MAX_RULE) { MessageBoxW(g_hMain, L"Rule limit reached.", APP_TITLE, MB_OK); break; }
        PBRule r; ZeroMemory(&r, sizeof(r));
        lstrcpynW(r.name, L"ProxyBridge Rule", 128);
        lstrcpynW(r.proc, L"*", PB_APPS_MAX); lstrcpynW(r.hosts, L"*", PB_HOSTS_MAX);
        lstrcpynW(r.ports, L"*", 128); lstrcpynW(r.proto, L"BOTH", 8); lstrcpynW(r.action, L"PROXY", 16);
        r.enabled = 1;
        if (DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_RULE), g_hMain, RuleEditDlgProc, (LPARAM)&r) == 1)
        {
            UINT32 id = EngineAddRule(&r);
            if (id) { r.nativeId = id; g_profile.rule[g_profile.ruleCount++] = r; SaveActive(); ModernMain_RefreshRules(&g_profile); OverlayDispatcher_SetConfig(&g_modernCfg); }
            else MessageBoxW(g_hMain, T(S_ERR_ADDRULE), APP_TITLE, MB_OK | MB_ICONERROR);
        }
        break;
    }
    case MODERN_ACT_RULE_EDIT:
    {
        if (param < 0 || param >= g_profile.ruleCount) break;
        PBRule r = g_profile.rule[param];
        if (DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_RULE), g_hMain, RuleEditDlgProc, (LPARAM)&r) == 1)
        {
            g_profile.rule[param] = r;
            EngineEditRule(&r);
            SaveActive();
            ModernMain_RefreshRules(&g_profile);
            OverlayDispatcher_SetConfig(&g_modernCfg);
        }
        break;
    }
    case MODERN_ACT_RULE_TOGGLE:
    {
        if (param < 0 || param >= g_profile.ruleCount) break;
        PBRule* r = &g_profile.rule[param];
        r->enabled = !r->enabled;
        if (r->nativeId) { if (r->enabled) g_api.EnableRule(r->nativeId); else g_api.DisableRule(r->nativeId); }
        SaveActive();
        ModernMain_RefreshRules(&g_profile);
        OverlayDispatcher_SetConfig(&g_modernCfg);
        break;
    }
    case MODERN_ACT_RULE_UP:
    case MODERN_ACT_RULE_DOWN:
    {
        int dst = (action == MODERN_ACT_RULE_UP) ? (param - 1) : (param + 1);
        if (param < 0 || param >= g_profile.ruleCount || dst < 0 || dst >= g_profile.ruleCount) break;
        PBRule tmp = g_profile.rule[param];
        g_profile.rule[param] = g_profile.rule[dst];
        g_profile.rule[dst]   = tmp;
        if (g_profile.rule[dst].nativeId) g_api.MoveRuleToPosition(g_profile.rule[dst].nativeId, (UINT32)(dst + 1));
        SaveActive();
        ModernMain_RefreshRules(&g_profile);
        OverlayDispatcher_SetConfig(&g_modernCfg);
        break;
    }
    case MODERN_ACT_RULE_DELETE:
    {
        if (param < 0 || param >= g_profile.ruleCount) break;
        if (g_profile.rule[param].nativeId) g_api.DeleteRule(g_profile.rule[param].nativeId);
        for (int i = param; i < g_profile.ruleCount - 1; i++) g_profile.rule[i] = g_profile.rule[i + 1];
        g_profile.ruleCount--;
        SaveActive();
        ModernMain_RefreshRules(&g_profile);
        OverlayDispatcher_SetConfig(&g_modernCfg);
        break;
    }
    }
}

static void OnCapsulePosChanged(int x, int y, void* user)
{
    (void)user;
    g_modernCfg.capsuleX = x;
    g_modernCfg.capsuleY = y;
    SyncModernToProfile();
    SaveActive();
}

static void OnCapsuleAction(FloatingCapsuleAction action, void* user)
{
    (void)user;
    switch (action)
    {
    case CAPSULE_ACTION_TOGGLE_PROXY:
        SendMessageW(g_hMain, WM_COMMAND, IDM_PROXY_ENABLE, 0);
        break;
    case CAPSULE_ACTION_TOGGLE_TOPMOST:
        g_modernCfg.capsuleTopmost = !g_modernCfg.capsuleTopmost;
        SyncModernToProfile(); SaveActive();
        FloatingCapsule_ApplyConfig(&g_modernCfg);
        break;
    case CAPSULE_ACTION_TOGGLE_OSD:
        g_modernCfg.osdEnabled = !g_modernCfg.osdEnabled;
        SyncModernToProfile(); SaveActive();
        OverlayDispatcher_SetConfig(&g_modernCfg);
        FloatingCapsule_ApplyConfig(&g_modernCfg);
        break;
    case CAPSULE_ACTION_OPEN_OSD_SETTINGS:
        WindowOsd_ShowSettingsWindow(g_hMain, &g_modernCfg, OnModernOsdCfgChanged, NULL);
        break;
    case CAPSULE_ACTION_SHOW_MAIN:
        ShowWindow(g_hMain, SW_SHOW);
        ShowWindow(g_hMain, SW_RESTORE);
        SetForegroundWindow(g_hMain);
        break;
    case CAPSULE_ACTION_HIDE_CAPSULE:
        g_modernCfg.capsuleEnabled = FALSE;
        SyncModernToProfile(); SaveActive();
        FloatingCapsule_ApplyConfig(&g_modernCfg);
        SyncMenuChecks(g_hMain);
        break;
    case CAPSULE_ACTION_EXIT_APP:
        g_reallyExit = TRUE;
        DestroyWindow(g_hMain);
        break;
    }
}

// Builds the whole menu bar from the string table so a language switch can rebuild it live.
static void BuildMainMenu(HWND hwnd)
{
    HMENU bar = CreateMenu();

    HMENU proxy = CreatePopupMenu();
    AppendMenuW(proxy, MF_STRING, IDM_PROXY_ENABLE,   T(S_M_ENABLE));       // main on/off switch
    AppendMenuW(proxy, MF_SEPARATOR, 0, NULL);
    AppendMenuW(proxy, MF_STRING, IDM_PROXY_SETTINGS, T(S_M_PROXY_SETTINGS));
    AppendMenuW(proxy, MF_STRING, IDM_PROXY_RULES,    T(S_M_PROXY_RULES));
    AppendMenuW(proxy, MF_STRING, IDM_LOG_FILTERS,    T(S_M_LOGFILTERS));
    AppendMenuW(proxy, MF_SEPARATOR, 0, NULL);
    AppendMenuW(proxy, MF_STRING, IDM_TRAY_EXIT,      T(S_M_EXIT));
    AppendTopMenu(bar, proxy, T(S_M_PROXY));

    HMENU profile = CreatePopupMenu();
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_NEW,    T(S_M_NEWPROFILE));
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_RENAME, T(S_M_RENAME));
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_DELETE, T(S_M_DELPROFILE));
    AppendMenuW(profile, MF_SEPARATOR, 0, NULL);
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_IMPORT, T(S_M_IMPORT));
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_EXPORT, T(S_M_EXPORT));
    AppendMenuW(profile, MF_SEPARATOR, 0, NULL);
    g_switchMenu = CreatePopupMenu();
    AppendMenuW(profile, MF_POPUP, (UINT_PTR)g_switchMenu, T(S_M_SWITCH));
    AppendTopMenu(bar, profile, T(S_M_PROFILE));

    HMENU settings = CreatePopupMenu();
    AppendMenuW(settings, MF_STRING, IDM_SET_TRAFFICLOG,  T(S_M_TRAFFIC));
    AppendMenuW(settings, MF_STRING, IDM_SET_CLOSETOTRAY, T(S_M_TRAY));
    AppendMenuW(settings, MF_STRING, IDM_SET_STARTUP,     T(S_M_STARTUP));
    AppendMenuW(settings, MF_STRING, IDM_SET_AUTOCLEAR,   T(S_M_AUTOCLEAR));
    AppendMenuW(settings, MF_STRING, IDM_SET_LOGALL,      T(S_M_LOGALL));
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
    AppendMenuW(settings, MF_STRING, IDM_SET_OSD_SETTINGS,   g_lang == 1 ? L"统计..." : L"Telemetry...");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
    AppendMenuW(settings, MF_STRING, IDM_ZOOM_IN,    T(S_M_ZOOM_IN));
    AppendMenuW(settings, MF_STRING, IDM_ZOOM_OUT,   T(S_M_ZOOM_OUT));
    AppendMenuW(settings, MF_STRING, IDM_ZOOM_RESET, T(S_M_ZOOM_RESET));
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
    HMENU lang = CreatePopupMenu();
    AppendMenuW(lang, MF_STRING, IDM_LANG_EN, T(S_M_LANG_EN));
    AppendMenuW(lang, MF_STRING, IDM_LANG_ZH, T(S_M_LANG_ZH));
    AppendMenuW(settings, MF_POPUP, (UINT_PTR)lang, T(S_M_LANG));
    AppendTopMenu(bar, settings, T(S_M_SETTINGS));

    HMENU help = CreatePopupMenu();
    AppendMenuW(help, MF_STRING, IDM_HELP_DOCS,   T(S_M_DOCS));
    AppendMenuW(help, MF_STRING, IDM_HELP_UPDATE, T(S_M_UPDATE));
    AppendMenuW(help, MF_SEPARATOR, 0, NULL);
    AppendMenuW(help, MF_STRING, IDM_HELP_ABOUT,  T(S_M_ABOUT));
    AppendTopMenu(bar, help, T(S_M_HELP));

    HMENU old = GetMenu(hwnd);
    SetMenu(hwnd, bar);
    if (old) DestroyMenu(old);
}

static void RebuildProfileMenu(HWND hwnd)
{
    if (!g_switchMenu) return;
    while (GetMenuItemCount(g_switchMenu) > 0) DeleteMenu(g_switchMenu, 0, MF_BYPOSITION);
    g_profCount = PB_ProfileList(g_profNames, 64);
    for (int i = 0; i < g_profCount; i++)
    {
        UINT flags = MF_STRING | (_wcsicmp(g_profNames[i], g_activeProfile) == 0 ? MF_CHECKED : 0);
        AppendMenuW(g_switchMenu, flags, (UINT_PTR)(IDM_PROFILE_SWITCH_BASE + i), g_profNames[i]);
    }
    if (g_profCount == 0) AppendMenuW(g_switchMenu, MF_STRING | MF_GRAYED, IDM_PROFILE_SWITCH_BASE, L"-");
    DrawMenuBar(hwnd);
}

// Rebuild everything that carries text after a language change.
static void RelocalizeUI(HWND hwnd)
{
    BuildMainMenu(hwnd);
    RebuildProfileMenu(hwnd);
    SyncMenuChecks(hwnd);
    TCITEMW ti; ti.mask = TCIF_TEXT;
    ti.pszText = (LPWSTR)T(S_TAB_CONN); TabCtrl_SetItem(g_hTab, 0, &ti);
    ti.pszText = (LPWSTR)T(S_TAB_ACT);  TabCtrl_SetItem(g_hTab, 1, &ti);
    ti.pszText = (LPWSTR)T(S_TAB_FLOWS); TabCtrl_SetItem(g_hTab, 2, &ti);
    FlowsSetColumns();
    SetWindowTextW(g_hFlowsClear, T(S_FL_CLEAR));
    // The tab strip, the Clear buttons and the search cue banners all carry localized
    // text too - refresh them here so a language switch updates them without a restart.
    SetWindowTextW(g_hConnClear, T(S_BTN_CLEARLOGS));
    SetWindowTextW(g_hActClear,  T(S_BTN_CLEARLOGS));
    SendMessageW(g_hConnSearch, EM_SETCUEBANNER, TRUE, (LPARAM)T(S_SEARCH_CUE));
    SendMessageW(g_hActSearch,  EM_SETCUEBANNER, TRUE, (LPARAM)T(S_SEARCH_CUE));
    InvalidateRect(g_hTab, NULL, TRUE);
    ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
    ModernMain_RefreshRules(&g_profile);
    UpdateTitle();
    DrawMenuBar(hwnd);
}

// single-instance + Run at Startup (split out)
#include "ui/startup.h"

// tray / layout / menu-checks
static void TrayAdd(HWND hwnd)
{
    ZeroMemory(&g_tray, sizeof(g_tray));
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = hwnd; g_tray.uID = 1;
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_tray.uCallbackMessage = WM_APP_TRAY;
    g_tray.hIcon = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                     GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    lstrcpynW(g_tray.szTip, APP_TITLE, ARRAYSIZE(g_tray.szTip));
    // NIM_ADD fails if the shell's tray is not ready yet
    // broadcast re-adds the icon once the taskbar actually appears
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_tray);
}
static void TrayUpdateTip(void)
{
    if (!g_trayAdded) return;
    _snwprintf_s(g_tray.szTip, ARRAYSIZE(g_tray.szTip), _TRUNCATE, L"%s%s", APP_TITLE, g_proxyEnabled ? L"" : T(S_TITLE_PAUSED));
    g_tray.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
}
static void TrayRemove(void) { if (g_trayAdded) { Shell_NotifyIconW(NIM_DELETE, &g_tray); g_trayAdded = FALSE; } }
static void ShowMainWindow(HWND hwnd) { ShowWindow(hwnd, SW_SHOW); ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }

// Creates the three main-window fonts at the current DPI * zoom. Existing handles are left
// alone so the caller can swap them onto the controls first and delete the old ones after.
static void MakeFonts(void)
{
    g_hUi   = CreateFontW(-Sc(16), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_hMono = CreateFontW(-Sc(16), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                          FIXED_PITCH | FF_MODERN, L"Consolas");
    g_hIcon = CreateFontW(-Sc(18), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
}

static void LayoutMain(HWND hwnd);
static void DrawMenuBar2(HWND hwnd);
static void SaveActive(void);

// Applies g_zoom: new fonts onto every control, relayout, then free the old fonts.
static void ApplyZoom(HWND hwnd)
{
    HFONT oUi = g_hUi, oMono = g_hMono, oIcon = g_hIcon;
    MakeFonts();
    SendMessageW(g_hTab,        WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    SendMessageW(g_hConnLog,    WM_SETFONT, (WPARAM)g_hMono, TRUE);
    SendMessageW(g_hActLog,     WM_SETFONT, (WPARAM)g_hMono, TRUE);
    SendMessageW(g_hFlows,      WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    SendMessageW(g_hFlowsClear, WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    SendMessageW(g_hConnSearch, WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    SendMessageW(g_hActSearch,  WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    SendMessageW(g_hConnClear,  WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    SendMessageW(g_hActClear,   WM_SETFONT, (WPARAM)g_hUi,   TRUE);
    if (oUi)   DeleteObject(oUi);
    if (oMono) DeleteObject(oMono);
    if (oIcon) DeleteObject(oIcon);
    LayoutMain(hwnd);
    InvalidateRect(hwnd, NULL, TRUE);
    RedrawWindow(hwnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN);
    DrawMenuBar2(hwnd);
}

// pct: absolute percentage, clamped to 60..300.
static void SetZoom(HWND hwnd, int pct)
{
    if (pct < 60) pct = 60;
    if (pct > 300) pct = 300;
    if (pct == g_zoom) return;
    g_zoom = pct;
    g_profile.fontZoom = pct;
    ApplyZoom(hwnd);
    SaveActive();
}

// Ctrl + mouse wheel / Ctrl + '+' '-' '0' on the log boxes and search fields.
static LRESULT CALLBACK ZoomSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    HWND main = (HWND)ref;
    if (m == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(w) & MK_CONTROL))
    {
        int d = GET_WHEEL_DELTA_WPARAM(w);
        if (d != 0) SetZoom(main, g_zoom + (d > 0 ? 10 : -10));
        return 0;
    }
    if (m == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000))
    {
        if (w == VK_ADD || w == VK_OEM_PLUS)       { SetZoom(main, g_zoom + 10); return 0; }
        if (w == VK_SUBTRACT || w == VK_OEM_MINUS) { SetZoom(main, g_zoom - 10); return 0; }
        if (w == L'0' || w == VK_NUMPAD0)          { SetZoom(main, 100);         return 0; }
    }
    return DefSubclassProc(h, m, w, l);
}

static void LayoutMain(HWND hwnd)
{
    RECT rc; GetClientRect(hwnd, &rc);
    int tab2Top = 0;
    ModernMain_Layout(hwnd, rc.right, rc.bottom, &tab2Top);

    int padX = Sc(14);
    int tabH = Sc(32);
    int tabW = rc.right - padX * 2 - Sc(236);
    if (tabW < Sc(180)) tabW = rc.right - padX * 2;
    if (tabW < 40) tabW = 40;
    MoveWindow(g_hTab, padX, tab2Top, tabW, tabH, TRUE);

    int top = tab2Top + tabH + Sc(10);
    int barH = Sc(34), clearW = Sc(132), gap = Sc(10);
    int searchW = rc.right - padX * 2 - clearW - gap;
    if (searchW < 40) searchW = 40;
    int logTop = top + barH + Sc(10);
    int logH = rc.bottom - logTop - Sc(12); if (logH < 0) logH = 0;
    int logW = rc.right - padX * 2; if (logW < 0) logW = 0;

    // Rounded SPA card rects for search input and log/flows viewport
    SetRect(&g_rcSearchCard, padX, top, padX + searchW, top + barH);
    SetRect(&g_rcLogCard,    padX, logTop, padX + logW, logTop + logH);

    int editH = Sc(19);
    if (editH > barH - 6) editH = barH - 6;
    if (editH < 12) editH = 12;
    int editY = top + (barH - editH) / 2;
    int editW = searchW - Sc(20); if (editW < 20) editW = 20;

    int cardInX = 8, cardInY = 6;
    int innerLogW = logW - cardInX * 2; if (innerLogW < 0) innerLogW = 0;
    int innerLogH = logH - cardInY * 2; if (innerLogH < 0) innerLogH = 0;

    MoveWindow(g_hConnSearch, padX + Sc(10), editY, editW, editH, TRUE);
    MoveWindow(g_hActSearch,  padX + Sc(10), editY, editW, editH, TRUE);
    MoveWindow(g_hConnClear,  padX + searchW + gap, top, clearW, barH, TRUE);
    MoveWindow(g_hActClear,   padX + searchW + gap, top, clearW, barH, TRUE);
    MoveWindow(g_hConnLog,    padX + cardInX, logTop + cardInY, innerLogW, innerLogH, TRUE);
    MoveWindow(g_hActLog,     padX + cardInX, logTop + cardInY, innerLogW, innerLogH, TRUE);
    MoveWindow(g_hFlowsClear, padX, top, clearW, barH, TRUE);
    MoveWindow(g_hFlows,      padX + cardInX, logTop + cardInY, innerLogW, innerLogH, TRUE);
    InvalidateRect(hwnd, NULL, FALSE);
}
static void SyncMainTabVisibility(void)
{
    BOOL onLogs = (ModernMain_GetTab() == MODERN_MAIN_TAB_LOGS);
    ShowWindow(g_hTab, onLogs ? SW_SHOW : SW_HIDE);
    int c = (onLogs && g_curLogSubTab == 0) ? SW_SHOW : SW_HIDE;
    int a = (onLogs && g_curLogSubTab == 1) ? SW_SHOW : SW_HIDE;
    int f = (onLogs && g_curLogSubTab == 2) ? SW_SHOW : SW_HIDE;
    ShowWindow(g_hFlows, f); ShowWindow(g_hFlowsClear, f);
    FlowsActivate(g_hMain, onLogs && g_curLogSubTab == 2);
    ShowWindow(g_hConnLog, c); ShowWindow(g_hConnSearch, c); ShowWindow(g_hConnClear, c);
    ShowWindow(g_hActLog,  a); ShowWindow(g_hActSearch,  a); ShowWindow(g_hActClear,  a);
    if (g_hMain) InvalidateRect(g_hMain, NULL, FALSE);
}
static void SelectTab(int idx)
{
    if (idx < 0) idx = 0;
    if (idx > 2) idx = 2;
    g_curLogSubTab = idx;
    if (g_hTab) TabCtrl_SetCurSel(g_hTab, idx);
    if (ModernMain_GetTab() != MODERN_MAIN_TAB_LOGS)
        ModernMain_SetTab(MODERN_MAIN_TAB_LOGS);
    SyncMainTabVisibility();
}
static void SyncMenuChecks(HWND hwnd)
{
    HMENU m = GetMenu(hwnd);
    CheckMenuItem(m, IDM_PROXY_ENABLE,    MF_BYCOMMAND | (g_proxyEnabled ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_TRAFFICLOG,  MF_BYCOMMAND | (g_trafficLog ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_CLOSETOTRAY, MF_BYCOMMAND | (g_closeToTray? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_STARTUP,     MF_BYCOMMAND | (g_startup    ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_AUTOCLEAR,   MF_BYCOMMAND | (g_autoClear  ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_LOGALL,         MF_BYCOMMAND | (g_logEvery   ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_CAPSULE_TOGGLE, MF_BYCOMMAND | (g_modernCfg.capsuleEnabled ? MF_CHECKED : MF_UNCHECKED));
    int zh = (_wcsicmp(g_profile.language, L"zh") == 0);
    CheckMenuItem(m, IDM_LANG_EN, MF_BYCOMMAND | (zh ? MF_UNCHECKED : MF_CHECKED));
    CheckMenuItem(m, IDM_LANG_ZH, MF_BYCOMMAND | (zh ? MF_CHECKED : MF_UNCHECKED));
}

// file dialogs
static BOOL PickFile(HWND owner, BOOL save, wchar_t* path, int cch)
{
    OPENFILENAMEW ofn; ZeroMemory(&ofn, sizeof(ofn));
    path[0] = 0;
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"ProxyBridge Profile (*.pbprofile)\0*.pbprofile\0All Files\0*.*\0";
    ofn.lpstrFile = path; ofn.nMaxFile = cch;
    ofn.lpstrDefExt = L"pbprofile";
    ofn.Flags = save ? (OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST)
                     : (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST);
    return save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
}

// dark theme helpers (split out)
#include "ui/theme.h"
// update checker (split out)
#include "ui/update.h"

// Fully paints the (non-client, owner-drawn) menu bar dark: fills the bar, redraws each
// top-item label, and draws the two quick-access glyph icons right after the last item.
// Records the icon rects for hit-testing. Called on WM_NCPAINT / WM_NCACTIVATE / WM_SIZE.
static void DrawMenuBar2(HWND hwnd)
{
    if (!g_hMenuFont) return;
    HMENU bar = GetMenu(hwnd);
    MENUBARINFO mbi; mbi.cbSize = sizeof(mbi);
    if (!bar || !GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) return;
    RECT wr; GetWindowRect(hwnd, &wr);
    RECT br = mbi.rcBar; OffsetRect(&br, -wr.left, -wr.top);
    int barH = br.bottom - br.top;
    if (barH <= 0) return;

    HDC dc = GetWindowDC(hwnd);
    FillRect(dc, &br, g_brMenu);                       // whole bar dark

    HFONT of = (HFONT)SelectObject(dc, g_hMenuFont);
    SetBkMode(dc, TRANSPARENT);
    int count = GetMenuItemCount(bar);
    int lastRight = br.left + 8;
    for (int i = 0; i < count; i++)
    {
        RECT ir; if (!GetMenuItemRect(hwnd, bar, i, &ir)) continue;
        OffsetRect(&ir, -wr.left, -wr.top);
        wchar_t txt[64] = {0};
        MENUITEMINFOW mii; mii.cbSize = sizeof(mii); mii.fMask = MIIM_STRING;
        mii.dwTypeData = txt; mii.cch = 64;
        GetMenuItemInfoW(bar, i, TRUE, &mii);
        SetTextColor(dc, UiClrText());
        DrawTextW(dc, txt, -1, &ir, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_HIDEPREFIX);
        if (ir.right > lastRight) lastRight = ir.right;
    }

    int iw = barH;                                     // square icon cells
    int startX = lastRight + 10;
    SetRect(&g_rcTbSet,   startX,          br.top, startX + iw,          br.top + barH);
    SetRect(&g_rcTbRules, startX + iw + 2, br.top, startX + iw + 2 + iw, br.top + barH);
    SelectObject(dc, g_hIcon);
    const wchar_t* glyph[2] = { L"\xE713", L"\xE8FD" }; // gear, list
    RECT* r[2] = { &g_rcTbSet, &g_rcTbRules };
    for (int i = 0; i < 2; i++)
    {
        ModernMain_PaintMenuPillDC(dc, r[i], g_tbHot == i, FALSE);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, (g_tbHot == i) ? UiClrText() : UiClrDim());
        DrawTextW(dc, glyph[i], -1, r[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, of);
    ReleaseDC(hwnd, dc);
}

// main window proc
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_wmTaskbarCreated && g_wmTaskbarCreated) { TrayAdd(hwnd); return 0; }

    switch (msg)
    {
    case WM_CREATE:
    {
        g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        ChangeWindowMessageFilterEx(hwnd, g_wmTaskbarCreated, MSGFLT_ALLOW, NULL);
        MakeFonts();
        g_hTab = CreateWindowExW(0, WC_TABCONTROLW, NULL,
                                 WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | TCS_OWNERDRAWFIXED,
                                 0, 0, 0, 0, hwnd, NULL, g_hInst, NULL);
        SendMessageW(g_hTab, WM_SETFONT, (WPARAM)g_hUi, TRUE);
        TCITEMW ti; ti.mask = TCIF_TEXT;
        ti.pszText = (LPWSTR)T(S_TAB_CONN); TabCtrl_InsertItem(g_hTab, 0, &ti);
        ti.pszText = (LPWSTR)T(S_TAB_ACT);  TabCtrl_InsertItem(g_hTab, 1, &ti);
        ti.pszText = (LPWSTR)T(S_TAB_FLOWS); TabCtrl_InsertItem(g_hTab, 2, &ti);
        FlowsCreate(hwnd);
        if (g_hFlows)
        {
            SetWindowLongW(g_hFlows, GWL_STYLE, GetWindowLongW(g_hFlows, GWL_STYLE) & ~WS_BORDER);
            SetWindowLongW(g_hFlows, GWL_EXSTYLE, GetWindowLongW(g_hFlows, GWL_EXSTYLE) & ~WS_EX_CLIENTEDGE);
            SetWindowPos(g_hFlows, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
        SendMessageW(g_hFlows, WM_SETFONT, (WPARAM)g_hUi, TRUE);
        SendMessageW(g_hFlowsClear, WM_SETFONT, (WPARAM)g_hUi, TRUE);

        DWORD es = WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL;
        g_hConnLog = CreateWindowExW(0, L"EDIT", NULL, es | WS_VISIBLE, 0, 0, 0, 0, hwnd, NULL, g_hInst, NULL);
        g_hActLog  = CreateWindowExW(0, L"EDIT", NULL, es,               0, 0, 0, 0, hwnd, NULL, g_hInst, NULL);
        SendMessageW(g_hConnLog, WM_SETFONT, (WPARAM)g_hMono, TRUE);
        SendMessageW(g_hActLog,  WM_SETFONT, (WPARAM)g_hMono, TRUE);
        SendMessageW(g_hConnLog, EM_SETLIMITTEXT, MAX_LOG_CHARS * 2, 0);
        SendMessageW(g_hActLog,  EM_SETLIMITTEXT, MAX_LOG_CHARS * 2, 0);

        // Per-tab search box + Clear button, one set per log.
        DWORD ss = WS_CHILD | ES_AUTOHSCROLL;
        g_hConnSearch = CreateWindowExW(0, L"EDIT", NULL, ss, 0,0,0,0, hwnd, (HMENU)IDC_CONN_SEARCH, g_hInst, NULL);
        g_hActSearch  = CreateWindowExW(0, L"EDIT", NULL, ss, 0,0,0,0, hwnd, (HMENU)IDC_ACT_SEARCH,  g_hInst, NULL);
        g_hConnClear  = CreateWindowExW(0, L"BUTTON", T(S_BTN_CLEARLOGS), WS_CHILD | BS_PUSHBUTTON | WS_TABSTOP, 0,0,0,0, hwnd, (HMENU)IDC_CONN_CLEAR, g_hInst, NULL);
        g_hActClear   = CreateWindowExW(0, L"BUTTON", T(S_BTN_CLEARLOGS), WS_CHILD | BS_PUSHBUTTON | WS_TABSTOP, 0,0,0,0, hwnd, (HMENU)IDC_ACT_CLEAR,  g_hInst, NULL);
        SendMessageW(g_hConnSearch, WM_SETFONT, (WPARAM)g_hUi, TRUE);
        SendMessageW(g_hActSearch,  WM_SETFONT, (WPARAM)g_hUi, TRUE);
        SendMessageW(g_hConnClear,  WM_SETFONT, (WPARAM)g_hUi, TRUE);
        SendMessageW(g_hActClear,   WM_SETFONT, (WPARAM)g_hUi, TRUE);
        SendMessageW(g_hConnSearch, EM_SETCUEBANNER, TRUE, (LPARAM)T(S_SEARCH_CUE));
        SendMessageW(g_hActSearch,  EM_SETCUEBANNER, TRUE, (LPARAM)T(S_SEARCH_CUE));
        SetWindowSubclass(g_hConnLog,    ZoomSubclass, 1, (DWORD_PTR)hwnd);
        SetWindowSubclass(g_hActLog,     ZoomSubclass, 1, (DWORD_PTR)hwnd);
        SetWindowSubclass(g_hConnSearch, ZoomSubclass, 1, (DWORD_PTR)hwnd);
        SetWindowSubclass(g_hActSearch,  ZoomSubclass, 1, (DWORD_PTR)hwnd);
        LogStoreInit(&g_connStore, g_hConnLog);
        LogStoreInit(&g_actStore,  g_hActLog);
        SetTimer(hwnd, TIMER_LOG, 200, NULL);   // batch log updates ~5x/sec
        StatsManager_Init();
        StatsManager_SetRuleResolver(MainRuleResolver, NULL);
        SyncModernFromProfile();
        D2d_Init();
        ModernMain_Init(hwnd, g_hInst, g_dpi, &g_modernCfg, OnModernMainAction, NULL);
        ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
        ModernMain_RefreshRules(&g_profile);
        OverlayDispatcher_Init(g_hInst, &g_modernCfg);
        FloatingCapsule_Init(g_hInst, &g_modernCfg, OnCapsuleAction, OnCapsulePosChanged, NULL);
        FloatingCapsule_SetProxyEnabled(g_proxyEnabled);
        SetTimer(hwnd, TIMER_STATS, STATS_POLL_INTERVAL_MS, NULL);

        // Menu-bar quick-access icons are drawn on the (non-client) menu bar in WM_NCPAINT;
        // this is their glyph font. The menu-bar font is used to owner-draw the top-level
        // items so the menu row can be a bit taller.
        NONCLIENTMETRICSW ncm; ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
            g_hMenuFont = CreateFontIndirectW(&ncm.lfMenuFont);

        // Dark/Light adaptive theme + unified Web-SPA rounded controls (segmented tabs & pill buttons).
        ModernMain_StyleTabStrip(g_hTab);
        ModernMain_StyleButton(g_hConnClear,  MODERN_BTN_DANGER);
        ModernMain_StyleButton(g_hActClear,   MODERN_BTN_DANGER);
        ModernMain_StyleButton(g_hFlowsClear, MODERN_BTN_DANGER);
        ApplyModernThemeAll(hwnd);

        ModernMain_SetTab(MODERN_MAIN_TAB_APPS);
        LayoutMain(hwnd);
        SyncMainTabVisibility();
        return 0;
    }
    case WM_SIZE:  LayoutMain(hwnd); DrawMenuBar2(hwnd); return 0;
    case WM_SETTINGCHANGE:
        if (g_modernCfg.themeMode == MODERN_THEME_SYSTEM)
            ApplyModernThemeAll(hwnd);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_brModernBg ? g_brModernBg : g_brBg);
        BOOL showSearch = (g_curLogSubTab == 0 || g_curLogSubTab == 1);
        ModernMain_PaintActiveBodyCards(hdc, &g_rcSearchCard, showSearch, g_searchFocused, &g_rcLogCard);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)
        {
            int d = GET_WHEEL_DELTA_WPARAM(wp);
            if (d != 0) SetZoom(hwnd, g_zoom + (d > 0 ? 10 : -10));
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORSTATIC:
    {
        HDC dc = (HDC)wp;
        HWND ctl = (HWND)lp;
        BOOL isCardEdit = (ctl == g_hConnSearch || ctl == g_hActSearch ||
                           ctl == g_hConnLog    || ctl == g_hActLog);
        COLORREF textClr = UiClrText();
        COLORREF bgClr   = isCardEdit ? UiClrCard() : UiClrBg();
        SetTextColor(dc, textClr);
        SetBkColor(dc, bgClr);
        if (isCardEdit && g_brModernCard) return (LRESULT)g_brModernCard;
        return (LRESULT)(g_brModernBg ? g_brModernBg : g_brBg);
    }
    case WM_MEASUREITEM:
    {
        MEASUREITEMSTRUCT* mis = (MEASUREITEMSTRUCT*)lp;
        if (mis->CtlType == ODT_MENU)
        {
            const wchar_t* s = (const wchar_t*)mis->itemData;
            wchar_t clean[64]; int j = 0;                 // measure visible text (drop '&')
            for (const wchar_t* p = s; p && *p && j < 63; p++) if (*p != L'&') clean[j++] = *p;
            clean[j] = 0;
            HDC dc = GetDC(hwnd);
            HFONT of = (HFONT)SelectObject(dc, g_hMenuFont ? g_hMenuFont : g_hUi);
            SIZE sz = {0}; GetTextExtentPoint32W(dc, clean, j, &sz);
            TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
            SelectObject(dc, of); ReleaseDC(hwnd, dc);
            mis->itemWidth  = sz.cx + 16;                 // tight, normal-looking padding
            mis->itemHeight = tm.tmHeight + MENUBAR_EXTRA; // taller row
            return TRUE;
        }
        break;
    }
    case WM_DRAWITEM:
    {
        LPDRAWITEMSTRUCT d = (LPDRAWITEMSTRUCT)lp;
        if (d->CtlType == ODT_MENU)   // hover state while a top menu is highlighted
        {
            const wchar_t* txt = (const wchar_t*)d->itemData;
            BOOL hot = (d->itemState & (ODS_SELECTED | ODS_HOTLIGHT)) != 0;
            ModernMain_PaintMenuPillDC(d->hDC, &d->rcItem, hot, FALSE);
            SetBkMode(d->hDC, TRANSPARENT);
            SetTextColor(d->hDC, UiClrText());
            HFONT of = (HFONT)SelectObject(d->hDC, g_hMenuFont ? g_hMenuFont : g_hUi);
            UINT f = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
            if (d->itemState & ODS_NOACCEL) f |= DT_HIDEPREFIX;
            DrawTextW(d->hDC, txt ? txt : L"", -1, &d->rcItem, f);
            SelectObject(d->hDC, of);
            return TRUE;
        }
        if (d->CtlType == ODT_TAB || d->hwndItem == g_hTab)
        {
            BOOL sel = (d->itemState & ODS_SELECTED) != 0;
            BOOL hot = ((int)d->itemID == g_tabHot);
            FillRect(d->hDC, &d->rcItem, sel ? g_brTabSel : (hot ? g_brTabHot : g_brTab));
            if (sel)
            {
                RECT top = d->rcItem; top.bottom = top.top + 2;
                FillRect(d->hDC, &top, g_brAccent);
            }
            wchar_t txt[64] = {0};
            TCITEMW ti; ti.mask = TCIF_TEXT; ti.pszText = txt; ti.cchTextMax = 64;
            TabCtrl_GetItem(g_hTab, d->itemID, &ti);
            SetBkMode(d->hDC, TRANSPARENT);
            SetTextColor(d->hDC, sel ? UiClrText() : UiClrDim());
            DrawTextW(d->hDC, txt, -1, &d->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return TRUE;
        }
        return 0;
    }
    case WM_UAHDRAWMENU:
    {
        UAHMENU* pum = (UAHMENU*)lp;
        MENUBARINFO mbi; mbi.cbSize = sizeof(mbi);
        GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi);
        RECT wr; GetWindowRect(hwnd, &wr);
        RECT r = mbi.rcBar; OffsetRect(&r, -wr.left, -wr.top);
        FillRect(pum->hdc, &r, g_brMenu);
        return TRUE;
    }
    case WM_UAHDRAWMENUITEM:
    {
        UAHDRAWMENUITEM* pmi = (UAHDRAWMENUITEM*)lp;
        wchar_t txt[128] = {0};
        MENUITEMINFOW mii; mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING; mii.dwTypeData = txt; mii.cch = 128;
        GetMenuItemInfoW(pmi->um.hmenu, (UINT)pmi->umi.iPosition, TRUE, &mii);
        BOOL hot = (pmi->dis.itemState & (ODS_HOTLIGHT | ODS_SELECTED)) != 0;
        ModernMain_PaintMenuPillDC(pmi->um.hdc, &pmi->dis.rcItem, hot, FALSE);
        SetBkMode(pmi->um.hdc, TRANSPARENT);
        SetTextColor(pmi->um.hdc,
                     (pmi->dis.itemState & (ODS_GRAYED | ODS_DISABLED)) ? UiClrDim() : UiClrText());
        DrawTextW(pmi->um.hdc, txt, -1, &pmi->dis.rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_NCACTIVATE:
    case WM_NCPAINT:
    {
        LRESULT r = DefWindowProcW(hwnd, msg, wp, lp);
        PaintMenuBottomLine(hwnd);
        DrawMenuBar2(hwnd);
        return r;
    }
    case WM_NCMOUSEMOVE:
    {
        RECT wr; GetWindowRect(hwnd, &wr);
        POINT p = { GET_X_LPARAM(lp) - wr.left, GET_Y_LPARAM(lp) - wr.top };
        int hot = PtInRect(&g_rcTbSet, p) ? 0 : (PtInRect(&g_rcTbRules, p) ? 1 : -1);
        if (hot != g_tbHot)
        {
            g_tbHot = hot; DrawMenuBar2(hwnd);
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0 };
            TrackMouseEvent(&tme);
        }
        break;
    }
    case WM_NCMOUSELEAVE:
        if (g_tbHot != -1) { g_tbHot = -1; DrawMenuBar2(hwnd); }
        break;
    case WM_NCLBUTTONDOWN:
    {
        RECT wr; GetWindowRect(hwnd, &wr);
        POINT p = { GET_X_LPARAM(lp) - wr.left, GET_Y_LPARAM(lp) - wr.top };
        if (PtInRect(&g_rcTbSet, p))   { SendMessageW(hwnd, WM_COMMAND, IDM_PROXY_SETTINGS, 0); return 0; }
        if (PtInRect(&g_rcTbRules, p)) { SendMessageW(hwnd, WM_COMMAND, IDM_PROXY_RULES, 0);    return 0; }
        break;
    }
    case WM_NOTIFY:
    {
        LRESULT mr = 0;
        if (ModernMain_HandleNotify(lp, &mr)) return mr;
        LPNMHDR nh = (LPNMHDR)lp;
        if (nh->hwndFrom == g_hFlows) return FlowsNotify(lp);
        if (nh->hwndFrom == g_hTab && nh->code == TCN_SELCHANGE) SelectTab(TabCtrl_GetCurSel(g_hTab));
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_STATS) { if (g_started && g_api.GetPidStats) StatsManager_Tick(g_api.GetPidStats, g_proxyEnabled); return 0; }
        if (wp == TIMER_FLOWS) { if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) FlowsPollAsync(); return 0; }   // only while the Live Connections tab is open
        if (wp == TIMER_LOG)
        {
            int processed = LogStoreFlush(&g_connStore) + LogStoreFlush(&g_actStore);
            // When traffic has been idle for a couple of seconds, hand freed pages back to the
            // OS so memory drops after a burst instead of staying pinned in the working set.
            if (processed == 0) { if (++g_idleTicks == 10) SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); }
            else g_idleTicks = 0;
        }
        return 0;
    case WM_APP_UPDATE:
    {
        UpdInfo* info = (UpdInfo*)lp;
        BOOL ok = (wp & 1) != 0, manual = (wp & 2) != 0;
        if (info)
        {
            if (ok && info->available)
                DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_UPDATE), hwnd, UpdateDlgProc, (LPARAM)info);
            else if (manual)
                MessageBoxW(hwnd, ok ? T(S_UPD_LATEST) : T(S_UPD_ERR), T(S_UPD_TITLE), MB_OK | MB_ICONINFORMATION);
            free(info);
        }
        return 0;
    }
    case WM_APP_FLOWS: FlowsOnResult((UINT32)wp); return 0;
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_LBUTTONDBLCLK) ShowMainWindow(hwnd);
        else if (LOWORD(lp) == WM_RBUTTONUP)
        {
            POINT pt; GetCursorPos(&pt);
            HMENU pm = CreatePopupMenu();
            AppendMenuW(pm, MF_STRING, IDM_TRAY_SHOW, T(S_TRAY_SHOW));
            AppendMenuW(pm, MF_STRING | (g_proxyEnabled ? MF_CHECKED : MF_UNCHECKED), IDM_PROXY_ENABLE, T(S_M_ENABLE));
            AppendMenuW(pm, MF_STRING | (g_modernCfg.capsuleEnabled ? MF_CHECKED : MF_UNCHECKED), IDM_SET_CAPSULE_TOGGLE,
                        g_lang == 1 ? L"显示桌面悬浮胶囊" : L"Show Floating Capsule");
            if (g_profCount > 1)   // same ids as Profile > Switch, so WM_COMMAND handles both
            {
                HMENU sw = CreatePopupMenu();
                for (int i = 0; i < g_profCount; i++)
                    AppendMenuW(sw, MF_STRING | (_wcsicmp(g_profNames[i], g_activeProfile) == 0 ? MF_CHECKED : 0),
                                (UINT_PTR)(IDM_PROFILE_SWITCH_BASE + i), g_profNames[i]);
                AppendMenuW(pm, MF_POPUP, (UINT_PTR)sw, T(S_M_SWITCH));   // freed with pm
            }
            AppendMenuW(pm, MF_SEPARATOR, 0, NULL);
            AppendMenuW(pm, MF_STRING, IDM_TRAY_EXIT, T(S_TRAY_EXIT));
            SetForegroundWindow(hwnd);
            TrackPopupMenu(pm, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
            DestroyMenu(pm);
        }
        return 0;

    case WM_COMMAND:
    {
        LRESULT mr = 0;
        if (ModernMain_HandleCommand(wp, lp, &mr)) return mr;
        WORD id = LOWORD(wp);
        if (id >= IDM_PROFILE_SWITCH_BASE && id < IDM_PROFILE_SWITCH_BASE + g_profCount)
        {
            int i = id - IDM_PROFILE_SWITCH_BASE;
            if (_wcsicmp(g_profNames[i], g_activeProfile) != 0) SwitchToProfile(g_profNames[i]);
            return 0;
        }
        switch (id)
        {
        case IDC_FLOWS_CLEAR:    FlowsClearClosed(); return 0;
        case IDM_PROXY_SETTINGS: DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_SERVERS), hwnd, ServersDlgProc); ModernMain_RefreshRules(&g_profile); return 0;
        case IDM_PROXY_RULES:    DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_RULES),   hwnd, RulesDlgProc);   ModernMain_RefreshRules(&g_profile); OverlayDispatcher_SetConfig(&g_modernCfg); return 0;
        case IDM_PROXY_ENABLE:
            g_proxyEnabled = !g_proxyEnabled;
            g_api.SetEnabled(g_proxyEnabled);
            FloatingCapsule_SetProxyEnabled(g_proxyEnabled);
            ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
            UpdateTitle(); TrayUpdateTip(); SyncMenuChecks(hwnd);
            return 0;
        case IDM_SET_TRAFFICLOG:
            g_trafficLog = !g_trafficLog; g_profile.trafficLogging = g_trafficLog;
            g_api.SetTrafficLoggingEnabled(g_trafficLog); SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_CLOSETOTRAY:
            g_closeToTray = !g_closeToTray; g_profile.closeToTray = g_closeToTray;
            SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_STARTUP:
            g_startup = !g_startup; StartupSet(g_startup);
            g_startup = StartupIsEnabled();   // reflect the real state
            SyncMenuChecks(hwnd); return 0;
        case IDM_SET_LOGALL:
            g_logEvery = !g_logEvery; g_profile.logEveryConnection = g_logEvery;
            g_api.SetLogEveryConnection(g_logEvery); SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_AUTOCLEAR:
            g_autoClear = !g_autoClear; g_profile.autoClearLogs = g_autoClear;
            SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_CAPSULE_TOGGLE:
            g_modernCfg.capsuleEnabled = !g_modernCfg.capsuleEnabled;
            SyncModernToProfile(); SaveActive();
            FloatingCapsule_ApplyConfig(&g_modernCfg);
            ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1);
            SyncMenuChecks(hwnd);
            return 0;
        case IDM_SET_OSD_SETTINGS:
            WindowOsd_ShowSettingsWindow(hwnd, &g_modernCfg, OnModernOsdCfgChanged, NULL);
            return 0;
        case IDM_ZOOM_IN:    SetZoom(hwnd, g_zoom + 10); return 0;
        case IDM_ZOOM_OUT:   SetZoom(hwnd, g_zoom - 10); return 0;
        case IDM_ZOOM_RESET: SetZoom(hwnd, 100);         return 0;
        case IDM_LOG_FILTERS:
            if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_FILTERS), hwnd, FiltersDlgProc))
            {
                ApplyFilterSnapshot(); SaveActive();
                LogStoreClear(&g_connStore);   // re-populate under the new filter set
            }
            return 0;
        case IDM_PROFILE_RENAME:
            if (_wcsicmp(g_activeProfile, L"Default") == 0)
            { MessageBoxW(hwnd, T(S_INFO_NORENAMEDEFAULT), APP_TITLE, MB_OK | MB_ICONINFORMATION); return 0; }
            if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_NAME), hwnd, NameDlgProc) && g_nameResult[0])
            {
                for (wchar_t* q = g_nameResult; *q; q++) if (wcschr(L"<>:\"/\\|?*", *q)) *q = L'_';
                if (_wcsicmp(g_nameResult, g_activeProfile) != 0)
                {
                    if (PB_ProfileRename(g_activeProfile, g_nameResult))
                    { lstrcpynW(g_activeProfile, g_nameResult, PB_NAME_MAX); RebuildProfileMenu(hwnd); ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1); UpdateTitle(); }
                    else MessageBoxW(hwnd, T(S_ERR_IMPORT), APP_TITLE, MB_OK | MB_ICONERROR);
                }
            }
            return 0;
        case IDM_LANG_EN: g_lang = 0; lstrcpynW(g_profile.language, L"en", 8); SaveActive(); RelocalizeUI(hwnd); return 0;
        case IDM_LANG_ZH: g_lang = 1; lstrcpynW(g_profile.language, L"zh", 8); SaveActive(); RelocalizeUI(hwnd); return 0;
        case IDC_CONN_CLEAR: LogStoreClear(&g_connStore); if (g_api.ClearConnectionLogs) g_api.ClearConnectionLogs(); return 0;
        case IDC_ACT_CLEAR:  LogStoreClear(&g_actStore); return 0;
        case IDC_CONN_SEARCH:
            if (HIWORD(wp) == EN_CHANGE)
            { GetWindowTextW(g_hConnSearch, g_connStore.filter, 128); LogStoreRebuild(&g_connStore); }
            else if (HIWORD(wp) == EN_SETFOCUS)
            { g_searchFocused = TRUE; InvalidateRect(hwnd, &g_rcSearchCard, FALSE); }
            else if (HIWORD(wp) == EN_KILLFOCUS)
            { g_searchFocused = FALSE; InvalidateRect(hwnd, &g_rcSearchCard, FALSE); }
            return 0;
        case IDC_ACT_SEARCH:
            if (HIWORD(wp) == EN_CHANGE)
            { GetWindowTextW(g_hActSearch, g_actStore.filter, 128); LogStoreRebuild(&g_actStore); }
            else if (HIWORD(wp) == EN_SETFOCUS)
            { g_searchFocused = TRUE; InvalidateRect(hwnd, &g_rcSearchCard, FALSE); }
            else if (HIWORD(wp) == EN_KILLFOCUS)
            { g_searchFocused = FALSE; InvalidateRect(hwnd, &g_rcSearchCard, FALSE); }
            return 0;
        case IDM_PROFILE_NEW:
            if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_NAME), hwnd, NameDlgProc) && g_nameResult[0])
            {
                for (wchar_t* q = g_nameResult; *q; q++) if (wcschr(L"<>:\"/\\|?*", *q)) *q = L'_';
                PBProfile* np = (PBProfile*)malloc(sizeof(PBProfile));  // too big for the stack
                if (np) { PB_ProfileDefaults(np, g_nameResult); PB_ProfileSave(g_nameResult, np); free(np); }
                SwitchToProfile(g_nameResult);
            }
            return 0;
        case IDM_PROFILE_DELETE:
            if (_wcsicmp(g_activeProfile, L"Default") == 0)
            { MessageBoxW(hwnd, T(S_INFO_NODELDEFAULT), APP_TITLE, MB_OK | MB_ICONINFORMATION); return 0; }
            {
                wchar_t toDel[PB_NAME_MAX]; lstrcpynW(toDel, g_activeProfile, PB_NAME_MAX);
                SwitchToProfile(L"Default");
                PB_ProfileDelete(toDel);
                RebuildProfileMenu(hwnd);
            }
            return 0;
        case IDM_PROFILE_IMPORT:
        {
            wchar_t src[MAX_PATH];
            if (PickFile(hwnd, FALSE, src, MAX_PATH))
            {
                wchar_t assigned[PB_NAME_MAX];
                if (PB_ProfileImport(src, assigned, PB_NAME_MAX)) SwitchToProfile(assigned);
                else MessageBoxW(hwnd, T(S_ERR_IMPORT), APP_TITLE, MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        case IDM_PROFILE_EXPORT:
        {
            wchar_t dst[MAX_PATH];
            if (PickFile(hwnd, TRUE, dst, MAX_PATH))
            {
                if (!PB_ProfileExport(g_activeProfile, dst))
                    MessageBoxW(hwnd, T(S_ERR_EXPORT), APP_TITLE, MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        case IDM_HELP_DOCS:
            ShellExecuteW(hwnd, L"open", L"https://proxybridge.interceptsuite.com/docs/", NULL, NULL, SW_SHOWNORMAL);
            return 0;
        case IDM_HELP_UPDATE:
            UpdStartCheck(hwnd, TRUE);   // manual: also reports "up to date" / errors
            return 0;
        case IDM_HELP_ABOUT:
            DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_ABOUT), hwnd, AboutDlgProc);
            return 0;
        case IDM_TRAY_SHOW: ShowMainWindow(hwnd); return 0;
        case IDM_TRAY_EXIT: g_reallyExit = TRUE; DestroyWindow(hwnd); return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        if (g_closeToTray && !g_reallyExit) { ShowWindow(hwnd, SW_HIDE); return 0; }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (g_api.Stop)
        {
            for (int attempt = 0; attempt < 3; attempt++)
            {
                if (attempt > 0) Sleep(200);
                if (g_api.Stop()) break;
                if (!g_api.GetEngineState || g_api.GetEngineState() == PB_STATE_STOPPED) break;
            }
        }
        TrayRemove();
        KillTimer(hwnd, TIMER_STATS);
        FloatingCapsule_Shutdown();
        OverlayDispatcher_Shutdown();
        ModernMain_Shutdown();
        StatsManager_Shutdown();
        D2d_Shutdown();
        if (g_brModernBg)   { DeleteObject(g_brModernBg);   g_brModernBg = NULL; }
        if (g_brModernCard) { DeleteObject(g_brModernCard); g_brModernCard = NULL; }
        KillTimer(hwnd, TIMER_LOG);
        LogStoreFree(&g_connStore);    // release buffered + pending log lines + the lock
        LogStoreFree(&g_actStore);
        if (g_hMono) DeleteObject(g_hMono);
        if (g_hUi)   DeleteObject(g_hUi);
        if (g_hIcon) DeleteObject(g_hIcon);
        if (g_hMenuFont) DeleteObject(g_hMenuFont);
        if (g_brBg)     DeleteObject(g_brBg);
        if (g_brPanel)  DeleteObject(g_brPanel);
        if (g_brTab)    DeleteObject(g_brTab);
        if (g_brTabSel) DeleteObject(g_brTabSel);
        if (g_brTabHot) DeleteObject(g_brTabHot);
        if (g_brAccent) DeleteObject(g_brAccent);
        if (g_brMenu)   DeleteObject(g_brMenu);
        if (g_brMenuHot)DeleteObject(g_brMenuHot);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
// all dialogs (split out)
#include "ui/dialogs.h"


// Connects to the engine. Normal path: the ProxyBridgeSvc service (installed once by setup)
// so this process stays unprivileged. Fallback for a portable/unzipped copy with no service:
// load ProxyBridgeCore.dll in-process, which needs elevation - relaunch elevated once.
static BOOL IsElevated(void)
{
    BOOL elevated = FALSE; HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
    {
        TOKEN_ELEVATION te; DWORD n = 0;
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &n)) elevated = te.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return elevated;
}

static BOOL ConnectEngine(BOOL forcePortable)
{
    if (!forcePortable)
    {
        int rc = PB_LoadService(&g_api);
        if (rc == PB_IPC_OK) return TRUE;

        if (rc == PB_IPC_BUSY)
        {
            MessageBoxW(NULL, L"Another ProxyBridge window (possibly in a different user session) is already "
                              L"connected to the ProxyBridge service.\nClose it and try again.",
                        APP_TITLE, MB_OK | MB_ICONWARNING);
            return FALSE;
        }
        if (rc == PB_IPC_BAD_VERSION)
        {
            if (MessageBoxW(NULL, L"The installed ProxyBridge service is a different version than this program.\n"
                                  L"Run in portable mode (Administrator) using the local ProxyBridgeCore.dll instead?",
                            APP_TITLE, MB_YESNO | MB_ICONWARNING) != IDYES)
                return FALSE;
            forcePortable = TRUE;
        }
        else if (rc == PB_IPC_DENIED)
        {
            // The service refuses this account. Offer the elevated stand-alone mode as a fallback.
            if (MessageBoxW(NULL, L"This account is not allowed to use the ProxyBridge service.\n"
                                  L"Ask an administrator to add you to the \"ProxyBridge Users\" group, then sign out and in.\n"
                                  L"Run as administrator instead?",
                            APP_TITLE, MB_YESNO | MB_ICONWARNING) != IDYES)
                return FALSE;
            forcePortable = TRUE;
        }
    }

    // No service or portable mode requested.
    if (!IsElevated())
    {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
        SHELLEXECUTEINFOW sei; ZeroMemory(&sei, sizeof(sei));
        sei.cbSize = sizeof(sei); sei.lpVerb = L"runas"; sei.lpFile = exe;
        if (forcePortable) sei.lpParameters = L"--portable";
        sei.nShow = SW_SHOWNORMAL;
        ShellExecuteExW(&sei);   // on UAC cancel just exit
        return FALSE;
    }
    if (!PB_LoadDirect(&g_api))
    {
        MessageBoxW(NULL, L"Could not load ProxyBridgeCore.dll.\n"
                          L"Make sure it is in the same folder as this executable.",
                    APP_TITLE, MB_OK | MB_ICONERROR);
        return FALSE;
    }
    return TRUE;
}

// entry point
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR cmd, int show)
{
    (void)hPrev;
    g_hInst = hInst;
    BOOL startMinimized = (cmd && wcsstr(cmd, L"--minimized") != NULL);
    BOOL forcePortable  = (cmd && wcsstr(cmd, L"--portable") != NULL);

    {
        HDC sdc = GetDC(NULL);
        if (sdc) { int d = GetDeviceCaps(sdc, LOGPIXELSY); if (d >= 96) g_dpi = d; ReleaseDC(NULL, sdc); }
    }
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_LINK_CLASS | ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);

    // Load the active profile.
    PB_GetActiveProfile(g_activeProfile, PB_NAME_MAX);
    PB_ProfileLoad(g_activeProfile, &g_profile);
    g_trafficLog  = g_profile.trafficLogging;
    g_closeToTray = g_profile.closeToTray;
    g_zoom        = g_profile.fontZoom;
    g_lang        = (_wcsicmp(g_profile.language, L"zh") == 0) ? 1 : 0;

    // Refuse to start if another GUI or the CLI is already running - they'd both drive the
    // same engine (the service accepts one client at a time) and the same relay ports.
    if (AnotherInstanceRunning())
    {
        MessageBoxW(NULL, T(S_ERR_RUNNING), APP_TITLE, MB_OK | MB_ICONWARNING);
        return 0;
    }

    if (!ConnectEngine(forcePortable))
        return 1;

    g_autoClear   = g_profile.autoClearLogs;
    g_logEvery    = g_profile.logEveryConnection != 0;
    g_startup     = StartupIsEnabled();
    ApplyFilterSnapshot();

    CreateDarkBrushes();   // needed for the window class background below

    WNDCLASSEXW wc; ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = g_brBg;
    wc.lpszClassName = WND_CLASS;
    wc.lpszMenuName = NULL;   // menu is built programmatically (localizable)
    if (!RegisterClassExW(&wc)) return 1;

    // Default window size scales with the system DPI (1200x820 at 100%) but never exceeds the
    // work area, so it is not a postage stamp on a 3072x1920 screen or off-screen on a small one.
    int winW = MulDiv(1200, g_dpi, 96), winH = MulDiv(820, g_dpi, 96);
    {
        RECT wa;
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0))
        {
            int maxW = (wa.right - wa.left) * 9 / 10, maxH = (wa.bottom - wa.top) * 9 / 10;
            if (winW > maxW) winW = maxW;
            if (winH > maxH) winH = maxH;
        }
    }
    g_hMain = CreateWindowExW(0, WND_CLASS, APP_TITLE, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              CW_USEDEFAULT, CW_USEDEFAULT, winW, winH, NULL, NULL, hInst, NULL);
    if (!g_hMain) return 1;

    // Center on the working area of the monitor the window landed on (CW_USEDEFAULT places
    // it top-left otherwise).
    {
        RECT wr; GetWindowRect(g_hMain, &wr);
        int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
        HMONITOR mon = MonitorFromWindow(g_hMain, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi; mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi))
        {
            int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2;
            int y = mi.rcWork.top  + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2;
            SetWindowPos(g_hMain, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    BuildMainMenu(g_hMain);
    DrawMenuBar(g_hMain);
    TrayAdd(g_hMain);
    SyncMenuChecks(g_hMain);
    RebuildProfileMenu(g_hMain);
    UpdateTitle();

    // Wire callbacks + toggles, add configs (before Start so the UDP relay starts), start,
    // then add rules.
    g_api.SetTrafficLoggingEnabled(g_trafficLog);
    g_api.SetLogEveryConnection(g_logEvery);
    g_api.SetEnabled(g_proxyEnabled);
    g_api.SetLogCallback(PBLogCb);
    g_api.SetConnectionCallback(PBConnCb);
    ApplyConfigs();
    g_started = g_api.Start();
    if (g_started) { ApplyRules(); ModernMain_RefreshRules(&g_profile); ModernMain_SetState(&g_modernCfg, g_proxyEnabled, g_activeProfile, PB_VER_STRW, g_lang == 1); LogStoreAdd(&g_actStore, T(S_STARTED)); }
    else LogStoreAdd(&g_actStore, T(S_STARTFAIL));

    if (startMinimized) ShowWindow(g_hMain, SW_HIDE);   // launched by the logon task
    else { ShowWindow(g_hMain, show); UpdateWindow(g_hMain); }

    // Silent update check on startup (opt-out via the notification's "Don't Ask Again").
    if (PB_GetCheckUpdates()) UpdStartCheck(g_hMain, FALSE);

    // Ctrl+Q only fires while this window is the active one, so it cannot clash with other apps.
    ACCEL quit = { FCONTROL | FVIRTKEY, 'Q', IDM_TRAY_EXIT };
    HACCEL accel = CreateAcceleratorTableW(&quit, 1);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
    {
        if (TranslateAcceleratorW(g_hMain, accel, &msg)) continue;
        if (IsDialogMessageW(g_hMain, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
