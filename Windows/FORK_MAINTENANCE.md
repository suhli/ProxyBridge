# ProxyBridge Fork Maintenance Guide (`verge-integration`)

## 1. Branch Purpose & Upstream Baseline

- **Branch**: `verge-integration` (Clash Verge Rev embedded Core DLL kernel — independent from `windows-ui-ehance`; contains no custom GUI, RTSS, or floating capsule modules).
- **Upstream Baseline**: `InterceptSuite/ProxyBridge` tag `v4.4.0_Windows` (`3e611b87a0aee2fcee79966b5c498d7b7c83fcc0`).
- **Consumer**: Clash Verge Rev loads `ProxyBridgeCore.dll` dynamically via Rust FFI without launching ProxyBridge's GUI or Windows Service.

## 2. C ABI Compatibility Contract

All 26 exported C symbols (21 upstream + 5 Clash Verge Rev extensions) must retain identical names, calling convention (`__cdecl`), parameter types, return types, and struct layouts:

- Custom exports:
  - `ProxyBridge_ReplaceApplicationRules(const PB_APPLICATION_RULE *rules, UINT32 count)`
  - `ProxyBridge_GetApplicationStats(const UINT32 *ids, PB_APPLICATION_STATS *out, UINT32 count)`
  - `ProxyBridge_MatchesProcess(const char *pattern, const char *image)`
  - `ProxyBridge_ApplicationRunning(void)`
  - `ProxyBridge_SetLocalBypassPorts(const UINT16 *ports, UINT32 count)`
- Shared FFI structs (verified at compile time in `Windows/tests/test_abi_verge.c`):
  - `PB_APPLICATION_RULE`: `sizeof == 48` (x64) / `28` (x86); offsets (x64): `id@0`, `action@4`, `process@8`, `target_hosts@16`, `target_ports@24`, `target_domains@32`, `protocol@40`.
  - `PB_APPLICATION_STATS`: `sizeof == 48`; offsets: `sent@0`, `received@8`, `established@16`, `failed@24`, `connect_ms@32`, `active@40`.
  - Enums: `ProxyType` (`HTTP=0, SOCKS5=1, CHAIN=2`), `RuleAction` (`PROXY=0, DIRECT=1, BLOCK=2`), `RuleProtocol` (`TCP=0, UDP=1, BOTH=2`), all 4-byte `int`.

Never alter existing ABI struct layouts or function signatures; introduce new functions for any future FFI extensions.

## 3. Custom Integration Points with Upstream Core

| Area | Files | Integration Details |
|---|---|---|
| Application Rule Engine | `Windows/src/pb_rules.c`, `pb_proxy.c` | `ProxyBridge_ReplaceApplicationRules` swaps `rules_list` atomically under `g_rules_lock`, sets `g_application_mode = TRUE`, enforces rule ID 0 = leading `DIRECT` exclusion. `usable_action()` returns `RULE_ACTION_BLOCK` (fail-closed) when a `PROXY` rule has no valid proxy config in `g_application_mode`, while unmatched apps remain `RULE_ACTION_DIRECT` and non-app mode preserves upstream `RULE_ACTION_DIRECT`. |
| Local Port Bypass & Anti-Loopback | `Windows/src/ProxyBridge.c` | `ProxyBridge_SetLocalBypassPorts` updates lock-free `g_local_bypass_ports[8]`; combined with `is_local_host_v4/v6`, `is_proxy_server_endpoint_v4/v6`, `udp_own_port()`, and private LAN DNS (`:53`) bypass across IPv4/IPv6 TCP and UDP packet paths. `PROXY_TYPE_CHAIN` placeholder ports are excluded from local proxy port checks. |
| Application Stats (TCP + UDP + Chains) | `Windows/src/pb_relay.c`, `pb_udp.c`, `pb_conntrack.c` | `application_stats[PB_APPLICATION_RULE_MAX_ID + 1]` tracks `sent`, `received`, `established`, `failed`, `connect_ms`, `active`. TCP counts on IOCP `relay_worker` / fallback `one_way_relay` and `connection_handler` (including `chain_tunnel` failures returning `1`). UDP counts payload bytes (`n - hdr_len`) in `pb_udp.c` `from_app()`/`to_app()`, active UDP flows via `application_udp_active()`, and drops ambiguous shared-association replies in `shared_to_app()` when `g_application_mode` is set. |
| Lifecycle | `Windows/src/ProxyBridge.c` | `ProxyBridge_ApplicationRunning()` verifies WinDivert handle + proxy & packet threads are `STILL_ACTIVE`. `ProxyBridge_Stop()` returns `FALSE` in `g_application_mode` if worker/handler threads or active relays did not drain cleanly. |
| CMake Core Build | `Windows/CMakeLists.txt` | Mirrors the exact core source list (`ProxyBridge.c pb_util.c pb_process.c pb_rules.c pb_proxy.c pb_dns.c pb_socks5.c pb_http.c pb_conntrack.c pb_relay.c pb_udp.c pb_sockmap.c src/core.rc`), preprocessor definitions, MSVC static CRT (`/MT`/`/MTd`), `/guard:cf`, and link libraries (`WinDivert.lib ws2_32 iphlpapi advapi32`) from `Windows/compile.ps1`. |

## 4. Local Build, ABI Check & Regression Tests

```powershell
# Standalone CMake Core DLL build (matches Clash Verge Rev integration)
cmake -S Windows -B build\verge-cmake-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DWINDIVERT_ROOT=C:/WinDivert-2.2.2-A
cmake --build build\verge-cmake-release

# Verify DLL export symbols
dumpbin /exports build\verge-cmake-release\ProxyBridgeCore.dll

# Full unit + ABI + static checks suite (19 test programs)
Push-Location Windows
.\tests\run_tests.ps1
Pop-Location
```

## 5. Checklist for Future Upstream Upgrades

1. Sync `Windows/CMakeLists.txt` source list, defines, and link libraries with any new files in `Windows/compile.ps1`.
2. Re-verify `usable_action()` fail-closed behavior in `g_application_mode` and ensure unmatched apps still default to `DIRECT`.
3. Re-verify `ProxyBridge.c` bypasses `g_local_bypass_ports` and local proxy ports on ALL IPv4/IPv6 TCP and UDP paths alongside upstream `udp_own_port()`.
4. Re-verify `pb_udp.c` and `pb_relay.c` call `application_bytes`, `application_connected`, `application_failed`, `application_closed`, and preserve shared-UDP ambiguous-reply drop in `g_application_mode`.
5. Run CMake Release + Debug builds, `dumpbin /exports`, `test_abi_verge`, `run_tests.ps1`, and MSVC `/analyze` before updating Clash Verge Rev's submodule pointer.
