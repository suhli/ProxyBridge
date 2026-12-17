# ProxyBridge Fork Maintenance Guide (`verge-integration`)

## 1. Branch Purpose & Upstream Baseline

- **Branch**: `verge-integration` (Clash Verge Rev embedded Core DLL kernel — independent from `windows-ui-ehance`; contains no custom GUI, RTSS, or floating capsule modules).
- **Upstream Baseline**: `InterceptSuite/ProxyBridge` tag `v4.4.0_Windows` (`3e611b87a0aee2fcee79966b5c498d7b7c83fcc0`).
- **Consumer**: Clash Verge Rev loads `ProxyBridgeCore.dll` dynamically via Rust FFI without launching ProxyBridge's GUI or Windows Service.

## 2. C ABI Compatibility Contract

All 26 existing exported C symbols (21 upstream + 5 Clash Verge Rev extensions) retain identical names, calling convention (`__cdecl`), parameter types, return types, and struct layouts. Round 2 adds one backward-compatible query export (`ProxyBridge_GetEngineState(void)` -> `int`: `0=STOPPED..4=STOP_FAILED`, total 27 exports) without altering any existing export or FFI struct:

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

Never alter existing ABI struct layouts or function signatures; introduce independent new functions for any future FFI extensions.

## 3. Engine Lifecycle State Machine & Safe DLL Unload

Implemented in `Windows/src/ProxyBridge.c`, `pb_internal.h`, `pb_relay.c`, `pb_udp.c`, `pb_sockmap.c`, and `pb_util.c`:

- **State Machine (`PB_ENGINE_STATE`)**: `STOPPED` -> `STARTING` -> `RUNNING` -> `STOPPING` -> `STOPPED` | `STOP_FAILED`, serialized by `g_lifecycle_lock` (`SRWLOCK`). The worker loop flag `running` is no longer the sole lifecycle state.
- **Partial-Init Rollback**: Any startup failure (WinDivert open, relay pool start, or thread creation) rolls back already-started resources via `engine_stop_locked()` instead of leaking handles or leaving half-started workers.
- **Retryable `ProxyBridge_Stop()`**:
  - Never uses `TerminateThread()`.
  - Checks every `WaitForSingleObject()` result for packet, TCP proxy, cleanup, UDP relay, firewall, IOCP relay (`relay_pool_stop()`), and sockmap (`sockmap_stop()`) workers, plus `g_handler_threads` and `g_active_relays`.
  - Retains handles of any timed-out worker and keeps `windivert_handle`, conntrack table, and PID cache alive until **all** workers exit.
  - Transitions to `PB_ENGINE_STOP_FAILED` and returns `FALSE` on timeout; subsequent `ProxyBridge_Stop()` calls re-enter cleanup from `STOP_FAILED` and return `TRUE` once all remaining workers drain and shared resources are freed.
  - `ProxyBridge_Start()` refuses to start (`FALSE`) while in `STOP_FAILED`, preventing concurrent old/new worker corruption even if the caller prematurely cleared its own `started` flag.
- **`ProxyBridge_ApplicationRunning()`**: Returns `TRUE` only when `g_engine_state == PB_ENGINE_RUNNING`, `running == TRUE`, `windivert_handle` is valid, and packet/proxy worker handles are `STILL_ACTIVE`.
- **DLL Unload Safety (`DllMain`)**: `DLL_PROCESS_DETACH` never blocks on thread waits or Winsock calls under the Windows Loader Lock. On process exit (`lpReserved != NULL`), OS teardown reclaims threads/memory; on explicit `FreeLibrary()` (`lpReserved == NULL`), the caller **must** ensure `ProxyBridge_Stop()` has returned `TRUE` before unloading. If `ProxyBridge_Stop()` returned `FALSE` (`STOP_FAILED`), the caller must retry `ProxyBridge_Stop()` rather than calling `FreeLibrary()`.

## 4. Application-Mode Fail-Closed Policy & Cache Invalidation

Implemented in `Windows/src/pb_proxy.c`, `pb_rules.c`, `pb_conntrack.c`, and `ProxyBridge.c`:

| Condition (`g_application_mode == TRUE`) | Decision |
|---|---|
| Unmatched application | `RULE_ACTION_DIRECT` |
| Explicit `DIRECT` rule / local bypass port / engine self / proxy endpoint | `RULE_ACTION_DIRECT` |
| Explicit `BLOCK` rule | `RULE_ACTION_BLOCK` |
| `PROXY` with valid, protocol-compatible proxy | `RULE_ACTION_PROXY` |
| `PROXY` with missing/deleted proxy config | `RULE_ACTION_BLOCK` (fail-closed) |
| `PROXY` with unsupported protocol (UDP on HTTP or CHAIN) | `RULE_ACTION_BLOCK` (fail-closed) |
| `PROXY` with broken chain (missing hop / loop) | `RULE_ACTION_BLOCK` (fail-closed) |
| `PROXY` where proxy connection / UDP association fails | Dropped / RST (never auto-falls back to `DIRECT`) |

- Non-application mode (`g_application_mode == FALSE`) preserves upstream `RULE_ACTION_DIRECT` fallback semantics unchanged.
- **Immediate Cache Invalidation**: `g_policy_gen` is bumped (`policy_bump_generation()`) on every rule replacement/add/edit/delete/enable/disable/move, proxy config add/edit/delete, and `ProxyBridge_SetEnabled()`. Both `CONNECTION_INFO` (UDP conntrack entries) and `UDP_DIRECT_ENTRY` stamp `g_policy_gen`; `udp_flow_validate()` and `udp_direct_cached()` evict/miss immediately upon any policy or proxy change.

## 5. UDP Isolation, Open NAT & Session Identity

Implemented in `Windows/src/pb_udp.c` and `pb_conntrack.c`:

- **Strict Per-Session Dedicated Associations in Application Mode**:
  - In `g_application_mode`, `pb_udp.c` **never** opens or uses the shared association (`p->shared` stays `INVALID_SOCKET`; `shared_of()` and `shared_to_app()` unconditionally refuse in app mode).
  - Each SOCKS5 proxy pre-warms a bounded pool of `UDP_SPARE_POOL = 4` dedicated associations. On miss against a healthy proxy, `sess_new()` performs a bounded wait (`UDP_APP_WAIT_MS = 150 ms`) on `g_up_ready` while waking `assoc_worker`.
  - When the dedicated session cap (`g_udp_max_sessions`, default `512`) is exhausted or the proxy cannot establish an association, `sess_new()` logs (rate-limited), increments `failed`, and drops the datagram — never falling back to a shared association or `DIRECT`.
  - Because each logical UDP session owns an independent SOCKS5 UDP association, v4.4.0 **Open NAT** (replies from arbitrary remote endpoints arriving on that session's dedicated association) is fully preserved with strict cross-app isolation.
- **Session Identity, WinDivert SOCKET Layer Lifecycle & Retargeting**:
  - `pb_sockmap.c` subscribes to WinDivert `WINDIVERT_LAYER_SOCKET` (`"event == CONNECT or (udp and (event == BIND or event == CLOSE))"`), maintaining an O(1) active UDP socket table keyed by `(port, is_ipv6)` with WFP kernel `EndpointId`, `ProcessId`, `local_ip`, wildcard flag, and per-`(port, is_ipv6)` monotonic `sock_gen`.
  - On UDP `BIND`/`CONNECT` (new socket) or `CLOSE`, `sockmap_process_udp_event()` immediately evicts stale UDP conntrack entries (`udp_conntrack_invalidate_socket`), invalidates `UDP_DIRECT` cache entries via atomic `sock_gen` bump, clears cached UDP PIDs (`remove_cached_pid_port`), and bumps `g_udp_inval_seq` + wakes `udp_relay_server` to tear down stale UDP sessions and dedicated SOCKS5 associations immediately (even before a new socket on the same port sends any packet).
  - `to_app()` re-validates `udp_flow_is_alive()` and `sockmap_udp_is_valid()` **before** every `sendto()`, dropping late replies from closed or reused sockets and closing their associations without delivering or crediting stats.
  - `udp_flow_validate()` verifies local `src_ip`, `policy_gen`, `sockmap_udp_is_valid()`, idle TTL, and exact destination match. On **destination retarget**, the fast path returns `FALSE` so `ProxyBridge.c` re-evaluates target host/port/domain rules and localhost/multicast/DHCP/bypass overrides; if the same live socket (`endpoint_id != 0`) matches `PROXY` with the exact same proxy and rule, `add_connection()` preserves `flow_id` so Open NAT remains unbroken.
  - `UDP_DIRECT` cache keys on `(local_ip, dest_ip, src_port, dst_port, is_ipv6, policy_gen, sock_gen, endpoint_id)` so local IP changes, policy updates, or socket close/reuse immediately miss.
  - **Platform Limitation**: UDP sockets already bound *before* `WinDivertOpen(..., WINDIVERT_LAYER_SOCKET, ...)` start with `endpoint_id == 0`; any subsequent `CLOSE` or new `BIND` on that `(port, is_ipv6)` still bumps `sock_gen` and invalidates caches immediately. If the WinDivert SOCKET layer fails to open, ownership lookup gracefully falls back to `GetExtendedUdpTable` (and rapid same-PID port reuse without socket-close events falls back to idle TTL / `flow_id` rotation on next send).

## 6. Unified TCP/UDP Application Statistics & Concurrency

Implemented in `Windows/src/pb_relay.c`, `pb_udp.c`, `pb_conntrack.c`, and `pb_rules.c`:

- **Semantics of `PB_APPLICATION_STATS`** (unchanged 48-byte ABI):
  - `sent` / `received`: Payload bytes successfully handed off to the transport layer (`WSASend` completion / `send_all` success for TCP; `sendto == n` minus SOCKS5 UDP header `hdr_len` for UDP). `sendto()` success indicates local socket acceptance, not guaranteed remote delivery. Multi-hop proxy chains (`chain_tunnel`) count payload once on the final app-to-first-hop stream (no per-hop duplication).
  - `established`: Completed TCP proxy handshakes plus newly opened dedicated UDP sessions.
  - `active`: Real-time active TCP relays + active UDP sessions tracked via paired open/close hooks (`s->stats_opened` one-shot guard on `UDP_SESSION`, `refs == 0` guard on IOCP `RELAY_CONN`, single close on TCP blocking fallback). Replaces the former 30-second conntrack scan heuristic (`application_udp_active()` removed). Decrements are CAS-clamped at `0` (cannot underflow).
  - `failed`: Connection/session establishment failures only (TCP proxy/chain handshake failures, UDP association unavailability or pool exhaustion). Individual UDP datagram `sendto()` errors are tracked in a separate internal counter (`udp_send_failed`) and never inflate `PB_APPLICATION_STATS.failed`.
  - `connect_ms`: Cumulative proxy connection / SOCKS5 `UDP ASSOCIATE` setup latency in milliseconds (proxy handshake time, not true end-to-end network RTT).
- **Concurrency, Alignment & Rule-ID Reuse**:
  - `APPLICATION_COUNTERS` is `__declspec(align(8))` for 32-bit x86 `Interlocked*64` safety.
  - Synchronized by `SRWLOCK g_app_stats_lock` under strict lock ordering `g_rules_lock` -> `g_app_stats_lock` (never reversed): `ProxyBridge_ReplaceApplicationRules()` updates stats generations and stamps each `PROCESS_RULE.rule_gen` **inside `g_rules_lock` Exclusive** before swapping `rules_list`, while packet threads capture `(g_tl_rule_id, g_tl_rule_gen)` together under `g_rules_lock` Shared — preventing any mixed observation of old rules with new stats generations.
  - Normal in-place rule updates (rule ID remains present) preserve counters and `gen`. Removing a rule marks it `retired` while keeping final stats readable. Re-adding a previously `retired` rule ID resets its counters to `0` and bumps `gen`; late-closing TCP/UDP flows carrying the old `rule_gen` are ignored (rate-limited `[STATS]` log).

## 7. Local Build, ABI Check & Regression Tests

```powershell
# Standalone CMake Core DLL build (matches Clash Verge Rev integration)
cmake -S Windows -B build\verge-cmake-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DWINDIVERT_ROOT=C:/WinDivert-2.2.2-A
cmake --build build\verge-cmake-release

# Verify DLL export symbols (26 existing exports + ProxyBridge_GetEngineState = 27 exports)
dumpbin /exports build\verge-cmake-release\ProxyBridgeCore.dll

# Full native Windows build (Core DLL, GUI, CLI, Service)
Push-Location Windows
.\compile.ps1 -NoSign
Pop-Location

# Full non-admin unit + ABI + lifecycle + UDP + rules + stats + static checks suite (20 test programs)
powershell -ExecutionPolicy Bypass -File Windows\tests\run_tests.ps1

# Optional isolated real-engine lifecycle test (requires Administrator + WinDivert; do NOT run alongside a live ProxyBridgeSvc)
# test_abi_verge.exe C:\path\to\ProxyBridgeCore.dll --start-engine
```

## 8. Checklist for Future Upstream Upgrades

1. Sync `Windows/CMakeLists.txt` source list, defines, and link libraries with any new files in `Windows/compile.ps1`.
2. Preserve `PB_ENGINE_STATE`, `g_lifecycle_lock`, retryable `engine_stop_locked()`, `connect_with_timeout_cancel(&running)`, and Loader-Lock-safe `DllMain`.
3. Re-verify `usable_action()` fail-closed behavior in `g_application_mode` (missing proxy, unsupported UDP protocol, broken chain) and `policy_bump_generation()` cache invalidation.
4. Re-verify `pb_udp.c` never opens/uses shared associations in `g_application_mode`, preserves dedicated Open NAT + session identity rotation, and routes UDP session open/close/bytes/send-fail to `application_udp_*`.
5. Re-verify `ProxyBridge_c` bypasses `g_local_bypass_ports` and local proxy ports across all IPv4/IPv6 TCP and UDP paths alongside upstream `udp_own_port()`.
6. Run CMake Release + Debug builds, `dumpbin /exports`, `test_abi_verge` (against built DLLs), full `run_tests.ps1`, and MSVC `/analyze` before updating Clash Verge Rev's submodule pointer.
