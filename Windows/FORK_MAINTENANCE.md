# ProxyBridge Fork Maintenance Guide (`windows-ui-ehance`)

## 1. Branch Purpose & Upstream Baseline

- **Branch**: `windows-ui-ehance` (standalone Windows UI Enhanced edition — independent from `verge-integration`).
- **Upstream Baseline**: `InterceptSuite/ProxyBridge` tag `v4.4.0_Windows` (`3e611b87a0aee2fcee79966b5c498d7b7c83fcc0`).
- **Scope**: Native Windows Modern UI (Direct2D header/cards/controls, Dark/Light/System themes, Floating Capsule, Application Window OSD, RTSS OSD channel, per-PID traffic/latency/connection statistics, Service IPC extension, and profile persistence). Preserves upstream official default proxy and non-application-mode semantics.

## 2. Engine Lifecycle State Machine & Safe Service/CLI/GUI Unload

Implemented in `Windows/src/ProxyBridge.c`, `ProxyBridge.h`, `pb_internal.h`, `pb_relay.c`, `pb_udp.c`, `pb_sockmap.c`, `pb_util.c`, `Windows/gui/api/pb_api.h`, `Windows/src/service/pb_service.c`, `Windows/cli/main.c`, and `Windows/gui/main.c`:

- **State Machine (`PB_ENGINE_STATE`)**: `STOPPED (0)` -> `STARTING (1)` -> `RUNNING (2)` -> `STOPPING (3)` -> `STOPPED (0)` | `STOP_FAILED (4)`, serialized by `g_lifecycle_lock` (`SRWLOCK`). The `running` flag is only the worker loop exit signal, not the sole lifecycle state.
- **Lifecycle Query Export**: `ProxyBridge_GetEngineState(void)` (backward-compatible 23rd export) lets Service/CLI/GUI confirm `PB_STATE_STOPPED (0)` before unloading `ProxyBridgeCore.dll`.
- **Partial-Init Rollback**: Any startup failure in `ProxyBridge_Start()` rolls back all already-created threads/pools via `engine_stop_locked(TRUE)`. If rollback itself times out, core transitions to `PB_ENGINE_STOP_FAILED (4)`.
- **Retryable `ProxyBridge_Stop()`**:
  - Never calls `TerminateThread()`.
  - Checks `WaitForSingleObject()` for packet, TCP proxy, cleanup, UDP relay, firewall, IOCP relay (`relay_pool_stop()`), and sockmap (`sockmap_stop()`) workers, plus `g_handler_threads` and `g_active_relays`.
  - Uses cancelable `connect_with_timeout_cancel(&running)` for TCP proxy connects and UDP `assoc_open()`, and sliced waits in `fw_run()`.
  - Retains handles of any timed-out worker and defers closing `windivert_handle` and freeing conntrack/PID tables until **all** workers confirm exit.
  - Enters `PB_ENGINE_STOP_FAILED` and returns `FALSE` on timeout; subsequent `ProxyBridge_Stop()` calls retry cleanup from `STOP_FAILED`, while `ProxyBridge_Start()` refuses to start until `STOPPED`.
- **Safe DLL Unload (`DllMain`, Service, CLI, GUI)**:
  - `DllMain(DLL_PROCESS_DETACH)` never waits on threads or calls Winsock under the Windows Loader Lock.
  - `pb_service.c` uses explicit `SvcEngineState` (`SVC_ENG_UNLOADED`, `SVC_ENG_IDLE`, `SVC_ENG_RUNNING`, `SVC_ENG_STOP_FAILED`) plus `g_api.GetEngineState()` instead of `g_client_started`:
    - Detects partial-`Start()` rollback failure (`Start() == FALSE` with core in `PB_STATE_STOP_FAILED`).
    - Waits for any in-flight `TestThread` (`g_test_busy`) and retries `Stop()` on client disconnect; calls `PB_UnloadDirect()` (`FreeLibrary`) **only** when core is confirmed `PB_STATE_STOPPED` and no test thread is active.
    - When `Stop()` fails, **retains `g_api` intact** (DLL handle and function pointers are NEVER cleared with `ZeroMemory`) so future retries can recover.
    - When a new client connects while the prior engine is in `SVC_ENG_STOP_FAILED`, `ServiceAcquireEngine()` retries recovery & unload first; if still stuck, it does NOT reload a second DLL copy, refuses `PBOP_START` (`0`), and allows `PBOP_STOP` to complete recovery.
  - `Windows/cli/main.c` routes all exits (including `Start()` failure and Ctrl+C/close) through `cli_safe_stop_and_unload()`, fixing the previous `ctrl_handler` vs `FreeLibrary` thread race and skipping `FreeLibrary` if workers fail to stop.
  - `Windows/gui/main.c` (`WM_DESTROY`) retries `g_api.Stop()` until `PB_STATE_STOPPED` in direct mode without unloading the DLL prematurely.

## 3. UDP Socket Lifecycle, Cache Invalidation & Platform Limitations

Implemented in `Windows/src/pb_sockmap.c`, `pb_process.c`, `pb_conntrack.c`, `pb_udp.c`, `pb_rules.c`, `pb_proxy.c`, and `ProxyBridge.c`:

- **WinDivert SOCKET Layer Tracking (`pb_sockmap.c`)**:
  - Opens `WINDIVERT_LAYER_SOCKET` with `"event == CONNECT or (udp and (event == BIND or event == CLOSE))"` (`SNIFF | RECV_ONLY`), capturing WFP kernel `EndpointId`, `ProcessId`, `LocalAddr` (IPv4 & IPv6), and `LocalPort` with zero per-packet `OpenProcess` or OS socket-table scans.
  - On UDP `BIND`/`CONNECT` of a new socket or UDP `CLOSE`, bumps `g_udp_port_gen[port][family]` and `g_udp_inval_seq`, immediately evicts matching/stale UDP conntrack entries (`udp_conntrack_invalidate_socket()`), removes UDP `pid_cache` entries (`remove_cached_pid_port()`), invalidates `UDP_DIRECT` entries, and wakes `udp_relay_server()` to sweep closed sessions (`sweep_invalidated_sessions()`).
- **Socket-Aware Fast Paths & Retargeting (`pb_conntrack.c`)**:
  - `CONNECTION_INFO` stores `endpoint_id`, `sock_gen`, `policy_gen`, and monotonic `flow_id`.
  - `udp_flow_validate()` validates local `src_ip`/`src_ip6`, `policy_gen` (bumped on rule/proxy/enable changes), `sockmap_udp_is_valid()`, and idle TTL; on destination change (UDP retarget), returns `FALSE` so rules/domains/overrides are re-evaluated for the new destination. When the exact same live socket (`endpoint_id != 0`) stays `PROXY` under the same `(src_ip, pid, rule_id, proxy_config_id, sock_gen)`, `add_connection()` preserves `flow_id` so the dedicated association / Open NAT stays unbroken.
  - `UDP_DIRECT_ENTRY` keys on `(src_ip, dst_ip, src_port, dst_port, family, policy_gen, endpoint_id, sock_gen)` so a closed/reused socket or local-IP/rule change never hits a stale DIRECT cache entry.
- **Reply Re-Validation (`pb_udp.c`)**:
  - `to_app()` re-checks `udp_flow_is_alive()` and `sockmap_udp_is_valid()` **before** `sendto()`; late replies for a closed or port-reused socket (including same-PID rebind before the new socket sends any data) are dropped, the old session is closed immediately, and `pid_stats` is not credited.
  - `shared_to_app()` evicts closed/invalid riders and drops replies matching multiple active riders from different PIDs.
- **Documented Platform & Protocol Limitations**:
  - **Pre-existing UDP sockets**: Sockets bound before `WinDivertOpen(WINDIVERT_LAYER_SOCKET)` have `endpoint_id == 0` until a `CONNECT`/`CLOSE` event; any subsequent `CLOSE` or new `BIND` on that `(port, family)` still bumps `g_udp_port_gen` and invalidates caches. If the SOCKET layer cannot open, PID resolution falls back to `GetExtendedUdpTable`.
  - **Standard-mode shared association**: Standard SOCKS5 UDP headers carry no application session ID. On the shared association (used only when no spare is ready or `UDP_MAX_SESSIONS = 512` is reached), if process A closes while process B is still actively talking to the exact same remote `(ip, port)` on the same shared association, a late reply for A cannot be distinguished from B's replies. Dedicated per-socket associations (the default) use distinct proxy relay ports and are immune to this.

## 4. Custom Integration Points with Upstream Core

| Layer | Files | Hook / Integration Points |
|---|---|---|
| Core PID Stats | `Windows/src/pid_stats.h`, `ProxyBridge.h`, `ProxyBridge.c` | `#define PID_STATS_IMPL` in `ProxyBridge.c`; `ProxyBridge_GetPidStats(PidStatsSnapshot*)` and `ProxyBridge_GetEngineState(void)` exported from `ProxyBridgeCore.dll` (23 total exports); `pid_stats_reset()` called in `ProxyBridge_Start()`. |
| TCP Data Path | `Windows/src/pb_relay.c` | `pid_stats_now()` before proxy `connect_with_timeout_cancel()`, `pid_stats_conn_open_ex(meta.pid, &meta.stats_token)` + `pid_stats_record_rtt_tok()` after final hop handshake (including multi-hop `chain_tunnel`), `pid_stats_add_bytes_tok` / `pid_stats_conn_close_tok` in **both** IOCP (`relay_start`/`relay_release`/`relay_worker`) and blocking fallback (`transfer_handler`/`one_way_relay`) with zero double-counting. |
| UDP Data Path (v4.4.0+) | `Windows/src/pb_sockmap.c`, `pb_conntrack.c`, `pb_udp.c` | `pb_conntrack.c` never prematurely credits `pid_stats`. `pb_udp.c` opens `pid_stats_conn_open_ex(s->pid, &s->stats_token)` on `sess_new`, closes via `pid_stats_conn_close_tok`, and credits `pid_stats_add_bytes_tok` **only** after `sendto() == n` (excluding SOCKS5 UDP headers; never on `sendto` failure, unavailable association, or dropped stale/ambiguous reply). |
| Service IPC | `Windows/src/service/pb_proto.h`, `pb_service.c`, `Windows/gui/api/pb_api.h`, `pb_ipc.h` | `PB_PROTO_VERSION = 8` (v7: `CMD_GET_PID_STATS`; v8: `PROXY_TYPE_CHAIN = 2`). Incompatible service versions fail handshake with `PB_IPC_BAD_VERSION`. |
| Modern UI & Profile | `Windows/gui/modern/*`, `main.c`, `ui/theme.h`, `ui/dialogs.h`, `profile/profile.h`, `profile/profile.c` | `Windows/gui/modern/` holds D2D renderer, floating capsule, window OSD, RTSS provider, stats manager, and modern main window shell. `profile.c` persists `ThemeMode`, `Capsule*`, `Osd*`, `RtssEnabled` alongside upstream `DefaultProxyConfigId` and `Chain`. |

## 5. Traffic Statistics Semantics & PID-Reuse Session Tokens

- **Bytes (`tx_bytes` / `rx_bytes`)**: Cumulative payload bytes handed off to the transport layer (`WSASend` / `send_all` for TCP; `sendto() == n` minus SOCKS5 UDP header `hdr_len` for UDP). `sendto()` success indicates local socket acceptance, not guaranteed remote delivery. Multi-hop proxy chains run on a single TCP socket before `relay_start()`, so payload bytes are never double-counted.
- **Active Connections (`active_conns`)**: Sum of active TCP relays (IOCP or blocking fallback) and active UDP sessions (`s->stats_opened` one-shot guard). Decrements are CAS-clamped at `0` (cannot underflow).
- **Handshake Latency (`rtt_ms`)**: Elapsed milliseconds from TCP `connect` to first proxy hop through completion of the final hop handshake (`pid_stats_now` -> `pid_stats_record_rtt_tok`). Represents proxy connection establishment latency, not end-to-end network RTT.
- **Concurrency, Alignment & Active-Session PID Reuse (`pid_stats.h`)**:
  - `PidTrafficEntry` (32 bytes) and `PidStatsSnapshot` public ABI are unchanged.
  - `PidStatsSlot` is `__declspec(align(8))` with 8-byte aligned 64-bit counters (`tx_bytes`, `rx_bytes`, `last_active`) plus monotonic `instance_id` and `retired` flags.
  - Synchronized by `SRWLOCK g_pid_stats_lock`: hot per-packet `pid_stats_add_bytes_tok()` takes only the shared lock with **zero** `OpenProcess` calls.
  - `pid_stats_conn_open_ex(pid, &token)` queries `GetProcessTimes()` (`create_time`) once per connection/session open. If Windows reused a numeric PID while the exited process still has active proxy relays (`active_conns > 0`), the old slot is marked `retired = 1` (hidden from `pid_stats_snapshot()` so snapshots never contain duplicate PIDs) and a fresh slot with a new `instance_id` is allocated for the new process. Late `add_bytes_tok` / `record_rtt_tok` calls with the old token are ignored, while late `conn_close_tok` drains the retired slot's `active_conns` to `0` (for immediate reclamation) without touching the new process's counters.
  - Table-full eviction (`MAX_TRACKED_PIDS = 128`) reclaims empty slots first, then drained retired slots (`retired != 0 && active_conns <= 0`), then the oldest idle slot with `active_conns == 0` and idle >= `PID_STATS_IDLE_EVICT_MS` (60 s); active slots are never evicted.

## 6. Local Static Checks, Build & Regression Tests

From `Windows/`:

```powershell
# Production Release build (ProxyBridgeCore.dll, ProxyBridge.exe, ProxyBridgeSvc.exe, ProxyBridge_CLI.exe, NSIS installer if installed)
.\compile.ps1 -NoSign

# Verify DLL export symbols (exact 23 exports: 22 original + ProxyBridge_GetEngineState)
dumpbin /exports output\ProxyBridgeCore.dll

# Full non-admin unit + lifecycle + pid_stats + UDP + service + UI + static checks suite (20 test programs)
.\tests\run_tests.ps1
```

Note: `test_udp` and `test_lifecycle` bind an ephemeral `g_local_udp_relay_port` so they run cleanly without colliding with a live `ProxyBridgeSvc` on port `34011`.

## 7. Checklist for Future Upstream Upgrades

1. Preserve `PB_ENGINE_STATE`, `ProxyBridge_GetEngineState`, `g_lifecycle_lock`, retryable `engine_stop_locked()`, `connect_with_timeout_cancel(&running)`, Loader-Lock-safe `DllMain`, and Service/CLI/GUI safe-unload state machines.
2. Preserve `pb_sockmap.c` WinDivert SOCKET-layer UDP `BIND`/`CONNECT`/`CLOSE` tracking, `udp_flow_validate()` retarget re-evaluation + `src_ip`/`policy_gen` checks, `UDP_DIRECT_ENTRY` invalidation, and `pb_udp.c` `to_app()` pre-delivery socket re-validation.
3. Verify all `pid_stats_*_tok` hooks in `pb_relay.c` and `pb_udp.c` stay bound to session `stats_token`, post-`sendto`/post-`WSASend`, balanced across IOCP and blocking fallback, and free of premature conntrack double-counting.
4. Verify `Windows/src/service/pb_proto.h` (`PB_PROTO_VERSION`, `CMD_GET_PID_STATS`) and `pb_service.c` accept all new upstream `ProxyType` / rule opcodes.
5. Verify `Windows/gui/profile/profile.c` preserves all `ThemeMode`/`Capsule*`/`Osd*`/`Rtss*` fields alongside new upstream profile JSON keys.
6. Run `compile.ps1 -NoSign`, `run_tests.ps1`, `dumpbin /exports output\ProxyBridgeCore.dll`, and MSVC `/analyze` before pushing.
