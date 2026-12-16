# ProxyBridge Fork Maintenance Guide (`windows-ui-ehance`)

## 1. Branch Purpose & Upstream Baseline

- **Branch**: `windows-ui-ehance` (standalone Windows UI Enhanced edition — independent from `verge-integration`).
- **Upstream Baseline**: `InterceptSuite/ProxyBridge` tag `v4.4.0_Windows` (`3e611b87a0aee2fcee79966b5c498d7b7c83fcc0`).
- **Scope**: Native Windows Modern UI (Direct2D header/cards/controls, Dark/Light/System themes, Floating Capsule, Application Window OSD, RTSS OSD channel, per-PID traffic/latency/connection statistics, Service IPC extension, and profile persistence).

## 2. Custom Integration Points with Upstream Core

| Layer | Files | Hook / Integration Points |
|---|---|---|
| Core PID Stats | `Windows/src/pid_stats.h`, `ProxyBridge.h`, `ProxyBridge.c` | `#define PID_STATS_IMPL` in `ProxyBridge.c`; `ProxyBridge_GetPidStats(PidStatsSnapshot*)` exported from `ProxyBridgeCore.dll`; `pid_stats_reset()` called in `ProxyBridge_Start()`. |
| TCP Data Path | `Windows/src/pb_relay.c` | `pid_stats_now()` before proxy `connect()`, `pid_stats_record_rtt(meta.pid, rtt_t0)` after final hop handshake (including multi-hop `chain_tunnel`), `pid_stats_conn_open` in `relay_start`, `pid_stats_conn_close` in `relay_release`, `pid_stats_add_bytes` in IOCP `relay_worker` (`RS_SEND`). |
| UDP Data Path (v4.4.0+) | `Windows/src/pb_conntrack.c`, `Windows/src/pb_udp.c` | Byte accounting in `udp_flow_get()` (single lookup for IPv4 & IPv6, upload & download), with fallback to `s->pid` in `from_app()`/`to_app()` if conntrack entry expired; session lifecycle in `sess_new()` (`pid_stats_conn_open`) and `sess_close()` (`pid_stats_conn_close`, guarded against double-close via `s->dead`). |
| Service IPC | `Windows/src/service/pb_proto.h`, `pb_service.c`, `Windows/gui/api/pb_api.h`, `pb_ipc.h` | `PB_PROTO_VERSION = 8` (v7: `CMD_GET_PID_STATS`; v8: `PROXY_TYPE_CHAIN = 2` in `PBOP_ADD_PROXY` / `PBOP_EDIT_PROXY`). Incompatible service versions fail handshake with `PB_IPC_BAD_VERSION` and offer portable administrator fallback. |
| Modern UI & Profile | `Windows/gui/modern/*`, `main.c`, `ui/theme.h`, `ui/dialogs.h`, `profile/profile.h`, `profile/profile.c` | `Windows/gui/modern/` holds D2D renderer, floating capsule, window OSD, RTSS provider, stats manager, and modern main window shell. `profile.c` persists `ThemeMode`, `Capsule*`, `Osd*`, `RtssEnabled` alongside upstream `DefaultProxyConfigId` and `Chain`. |
| Build & Tests | `Windows/compile.ps1`, `Windows/tests/run_tests.ps1` | Links `modern\*.c` + `d2d1.lib dwrite.lib dwmapi.lib ole32.lib uxtheme.lib` into `ProxyBridge.exe` and GUI tests; includes `pb_udp.c` and `test_udp`. |

## 3. Traffic Statistics Semantics

- **Bytes (`tx_bytes` / `rx_bytes`)**: Lock-free 64-bit cumulative payload bytes per PID. TCP counts completed IOCP sends (`dir[0]` = upload, `dir[1]` = download); UDP counts SOCKS5-decapsulated payload bytes (`n - hdr_len`) via `udp_flow_get()`. Multi-hop proxy chains run on a single TCP socket before `relay_start()`, so traffic is never double-counted.
- **Active Connections (`active_conns`)**: Sum of active IOCP TCP relays (`relay_start` / `relay_release`) and active UDP sessions (`sess_new` / `sess_close`, covering dedicated and shared associations, proxy/PID switch, idle eviction, control close, and relay shutdown).
- **Handshake Latency (`rtt_ms`)**: Elapsed milliseconds from `connect()` to first proxy hop through completion of the final hop's `CONNECT` / `SOCKS5` handshake (`pid_stats_now` -> `pid_stats_record_rtt`). Represents proxy connection establishment latency, not ICMP/network RTT.
- **Idle Eviction**: Slots in `g_pid_stats_table[MAX_TRACKED_PIDS]` are only recycled when full and a slot has `active_conns == 0` and has been idle for >= 60s.

## 4. Local Static Checks, Build & Regression Tests

From `Windows/`:

```powershell
# Production Release build (ProxyBridgeCore.dll, ProxyBridge.exe, ProxyBridgeSvc.exe, ProxyBridge_CLI.exe, NSIS installer if installed)
.\compile.ps1 -NoSign

# Full unit + UI + static checks test suite (18 test programs)
.\tests\run_tests.ps1
```

Note: `test_udp` binds an ephemeral `g_local_udp_relay_port` so it runs cleanly without colliding with a live `ProxyBridgeSvc` on port `34011`.

## 5. Checklist for Future Upstream Upgrades

1. Check `Windows/src/pb_relay.c`, `Windows/src/pb_udp.c`, and `Windows/src/pb_conntrack.c` for any moved/refactored data paths and verify all `pid_stats_*` hooks remain balanced and free of double-counting.
2. Verify `Windows/src/service/pb_proto.h` (`PB_PROTO_VERSION`, `CMD_GET_PID_STATS`) and `pb_service.c` accept all new upstream `ProxyType` / rule opcodes.
3. Verify `Windows/gui/profile/profile.c` preserves all `ThemeMode`/`Capsule*`/`Osd*`/`Rtss*` fields alongside new upstream profile JSON keys.
4. Check `Windows/gui/modern/main_window_modern.c` and `Windows/gui/ui/dialogs.h` so new upstream dialogs/actions follow `g_uiIsDark` (`UiClr*`) theming and surface in the Modern Rules view and tray menu.
5. Run `compile.ps1 -NoSign`, `run_tests.ps1`, `dumpbin /exports output\ProxyBridgeCore.dll`, and MSVC `/analyze` before pushing.
