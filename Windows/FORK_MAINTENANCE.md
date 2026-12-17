# ProxyBridge Fork Maintenance Guide (`windows-ui-ehance`)

## 1. Branch Purpose & Upstream Baseline

- **Branch**: `windows-ui-ehance` (standalone Windows UI Enhanced edition — independent from `verge-integration`).
- **Upstream Baseline**: `InterceptSuite/ProxyBridge` tag `v4.4.0_Windows` (`3e611b87a0aee2fcee79966b5c498d7b7c83fcc0`).
- **Scope**: Native Windows Modern UI (Direct2D header/cards/controls, Dark/Light/System themes, Floating Capsule, Application Window OSD, RTSS OSD channel, per-PID traffic/latency/connection statistics, Service IPC extension, and profile persistence). Preserves upstream official default proxy and non-application-mode semantics.

## 2. Engine Lifecycle State Machine & Safe Service Unload

Implemented in `Windows/src/ProxyBridge.c`, `pb_internal.h`, `pb_relay.c`, `pb_udp.c`, `pb_sockmap.c`, `pb_util.c`, and `Windows/src/service/pb_service.c`:

- **State Machine (`PB_ENGINE_STATE`)**: `STOPPED` -> `STARTING` -> `RUNNING` -> `STOPPING` -> `STOPPED` | `STOP_FAILED`, serialized by `g_lifecycle_lock` (`SRWLOCK`). The `running` flag is only the worker loop exit signal, not the sole lifecycle state.
- **Partial-Init Rollback**: Any startup failure in `ProxyBridge_Start()` rolls back all already-created threads/pools via `engine_stop_locked(TRUE)`.
- **Retryable `ProxyBridge_Stop()`**:
  - Never calls `TerminateThread()`.
  - Checks `WaitForSingleObject()` for packet, TCP proxy, cleanup, UDP relay, firewall, IOCP relay (`relay_pool_stop()`), and sockmap (`sockmap_stop()`) workers, plus `g_handler_threads` and `g_active_relays`.
  - Uses cancelable `connect_with_timeout_cancel(&running)` for TCP proxy connects and UDP `assoc_open()`, and sliced waits in `fw_run()`.
  - Retains handles of any timed-out worker and defers closing `windivert_handle` and freeing conntrack/PID tables until **all** workers confirm exit.
  - Enters `PB_ENGINE_STOP_FAILED` and returns `FALSE` on timeout; subsequent `ProxyBridge_Stop()` calls retry cleanup from `STOP_FAILED`, while `ProxyBridge_Start()` refuses to start until `STOPPED`.
- **Safe DLL Unload (`DllMain` & `pb_service.c`)**:
  - `DllMain(DLL_PROCESS_DETACH)` never waits on threads or calls Winsock under the Windows Loader Lock.
  - `pb_service.c` `ServeClient()` tracks `g_client_started` and retries `g_api.Stop()` on client disconnect; it only calls `PB_UnloadDirect()` (`FreeLibrary`) after `Stop()` returns `TRUE` (keeping the DLL pinned if `Stop()` fails so live workers never execute unmapped code).

## 3. UDP Session Identity & Shared-Association Limitations

Implemented in `Windows/src/pb_udp.c` and `pb_conntrack.c`:

- **Session Identity**: `CONNECTION_INFO` assigns a monotonic 64-bit `flow_id` on every `add_connection()` / `add_connection_v6()` (resetting `up_bytes`/`down_bytes` on port reuse). `from_app()` tears down any stale session if conntrack expired (`!known`), and rotates (closes old association, opens new session) whenever `(cfg, gen, pid, flow_id, app_ip)` changes. `udp_flow_acct()` verifies `flow_id` before crediting conntrack bytes.
- **Dedicated Open NAT & Shared Association**: Preserves upstream v4.4.0 dedicated per-socket associations (full Open NAT) plus shared-association fallback when no spare is ready or `UDP_MAX_SESSIONS` (512) is reached.
- **Cross-PID Ambiguous Reply Protection & Known Limitation**: In `shared_to_app()`, if multiple active shared riders from **different PIDs** match the same remote `(atyp, addr, port)`, the reply is dropped (rate-limited `[UDP]` log) and **not** credited to `pid_stats`. Limitation: standard SOCKS5 UDP headers carry no application session ID, so on the shared association, a late reply for an already-closed process cannot be distinguished from another live process talking to the exact same remote endpoint (unlike dedicated associations, which are isolated per socket).

## 4. Custom Integration Points with Upstream Core

| Layer | Files | Hook / Integration Points |
|---|---|---|
| Core PID Stats | `Windows/src/pid_stats.h`, `ProxyBridge.h`, `ProxyBridge.c` | `#define PID_STATS_IMPL` in `ProxyBridge.c`; `ProxyBridge_GetPidStats(PidStatsSnapshot*)` exported from `ProxyBridgeCore.dll` (22 total exports); `pid_stats_reset()` called in `ProxyBridge_Start()`. |
| TCP Data Path | `Windows/src/pb_relay.c` | `pid_stats_now()` before proxy `connect_with_timeout_cancel()`, `pid_stats_record_rtt(meta.pid, rtt_t0)` after final hop handshake (including multi-hop `chain_tunnel`), `pid_stats_conn_open`/`close`/`add_bytes` in **both** IOCP (`relay_start`/`relay_release`/`relay_worker`) and blocking fallback (`transfer_handler`/`one_way_relay`) with zero double-counting. |
| UDP Data Path (v4.4.0+) | `Windows/src/pb_conntrack.c`, `Windows/src/pb_udp.c` | `pb_conntrack.c` never prematurely credits `pid_stats`. `pb_udp.c` credits `pid_stats_add_bytes(s->pid, ...)` and `udp_flow_acct(..., s->flow_id, ...)` **only** after `sendto() == n` (excluding SOCKS5 UDP headers; never on `sendto` failure, unavailable association, or dropped reply). Session lifecycle guarded by one-shot `s->stats_opened`. |
| Service IPC | `Windows/src/service/pb_proto.h`, `pb_service.c`, `Windows/gui/api/pb_api.h`, `pb_ipc.h` | `PB_PROTO_VERSION = 8` (v7: `CMD_GET_PID_STATS`; v8: `PROXY_TYPE_CHAIN = 2`). Incompatible service versions fail handshake with `PB_IPC_BAD_VERSION`. |
| Modern UI & Profile | `Windows/gui/modern/*`, `main.c`, `ui/theme.h`, `ui/dialogs.h`, `profile/profile.h`, `profile/profile.c` | `Windows/gui/modern/` holds D2D renderer, floating capsule, window OSD, RTSS provider, stats manager, and modern main window shell. `profile.c` persists `ThemeMode`, `Capsule*`, `Osd*`, `RtssEnabled` alongside upstream `DefaultProxyConfigId` and `Chain`. |

## 5. Traffic Statistics Semantics & Concurrency

- **Bytes (`tx_bytes` / `rx_bytes`)**: Cumulative payload bytes handed off to the transport layer (`WSASend` / `send_all` for TCP; `sendto() == n` minus SOCKS5 UDP header `hdr_len` for UDP). `sendto()` success indicates local socket acceptance, not guaranteed remote delivery. Multi-hop proxy chains run on a single TCP socket before `relay_start()`, so payload bytes are never double-counted.
- **Active Connections (`active_conns`)**: Sum of active TCP relays (IOCP or blocking fallback) and active UDP sessions (`s->stats_opened` one-shot guard). Decrements are CAS-clamped at `0` (cannot underflow).
- **Handshake Latency (`rtt_ms`)**: Elapsed milliseconds from TCP `connect` to first proxy hop through completion of the final hop handshake (`pid_stats_now` -> `pid_stats_record_rtt`). Represents proxy connection establishment latency, not end-to-end network RTT.
- **Concurrency, Alignment & PID Reuse (`pid_stats.h`)**:
  - `PidStatsSlot` is `__declspec(align(8))` with 8-byte aligned 64-bit counters (`tx_bytes`, `rx_bytes`, `last_active`) for x86 atomic safety.
  - Synchronized by `SRWLOCK g_pid_stats_lock`: hot data-plane updates and `pid_stats_snapshot()` take the shared lock (full reader/writer concurrency), while slot creation, eviction, reset, and PID-reuse clearing take the exclusive lock — preventing duplicate PID slots and recycle-vs-update/snapshot races.
  - When `pid_stats_conn_open()` sees a new slot or an existing slot with `active_conns == 0`, it queries `GetProcessTimes()` (`create_time`); if the numeric PID now belongs to a newer process instance, stale `tx_bytes`/`rx_bytes`/`rtt_ms` are cleared cleanly.
  - Table-full eviction (`MAX_TRACKED_PIDS = 128`) only recycles the oldest idle slot with `active_conns == 0` and idle time >= `PID_STATS_IDLE_EVICT_MS` (60 s); active slots are never evicted.

## 6. Local Static Checks, Build & Regression Tests

From `Windows/`:

```powershell
# Production Release build (ProxyBridgeCore.dll, ProxyBridge.exe, ProxyBridgeSvc.exe, ProxyBridge_CLI.exe, NSIS installer if installed)
.\compile.ps1 -NoSign

# Verify DLL export symbols (exact 22 exports)
dumpbin /exports output\ProxyBridgeCore.dll

# Full non-admin unit + lifecycle + pid_stats + UDP + UI + static checks suite (20 test programs)
.\tests\run_tests.ps1
```

Note: `test_udp` and `test_lifecycle` bind an ephemeral `g_local_udp_relay_port` so they run cleanly without colliding with a live `ProxyBridgeSvc` on port `34011`.

## 7. Checklist for Future Upstream Upgrades

1. Preserve `PB_ENGINE_STATE`, `g_lifecycle_lock`, retryable `engine_stop_locked()`, `connect_with_timeout_cancel(&running)`, Loader-Lock-safe `DllMain`, and `pb_service.c` safe-unload retries.
2. Check `Windows/src/pb_relay.c`, `Windows/src/pb_udp.c`, and `Windows/src/pb_conntrack.c` for any moved/refactored data paths and verify all `pid_stats_*` hooks stay post-`sendto`/post-`WSASend`, balanced across IOCP and blocking fallback, and free of premature conntrack double-counting.
3. Verify `Windows/src/service/pb_proto.h` (`PB_PROTO_VERSION`, `CMD_GET_PID_STATS`) and `pb_service.c` accept all new upstream `ProxyType` / rule opcodes.
4. Verify `Windows/gui/profile/profile.c` preserves all `ThemeMode`/`Capsule*`/`Osd*`/`Rtss*` fields alongside new upstream profile JSON keys.
5. Run `compile.ps1 -NoSign`, `run_tests.ps1`, `dumpbin /exports output\ProxyBridgeCore.dll`, and MSVC `/analyze` before pushing.
