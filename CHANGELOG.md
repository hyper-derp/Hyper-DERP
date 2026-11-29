# Changelog

All notable changes to this project will be documented in
this file. Format based on [Keep a Changelog](https://keepachangelog.com/).

## [Unreleased]

### Changed

- **Web UI branding.** The UI uses the Hyper-DERP logo (header, login, favicon) and the project palette from `graphics/colors.md`: dark by default like hyper-derp.dev, blue headings, magenta and yellow accents. There is a Dark / Light / Auto theme switch in the header, saved per browser, and the header stays a dark brand bar in the light theme so the wordmark keeps its contrast.

## [0.3.0] - 2026-11-29

### Added — web UI

- **Browser admin UI in every mode**, served by the daemon itself on `127.0.0.1:8080` (`web_ui:` config block, `--web-ui-port`, `--web-ui-bind`). It has these pages:
  - Overview with a live five-minute traffic chart.
  - Connected DERP/HD clients.
  - HD enrollment approvals.
  - WireGuard peer and link management, which generates each device's complete `wg-quick` config including its tunnel addresses.
  - A generator for the Tailscale policy-file `derpMap` and the Headscale DERP map entry.
  - Password change.

  The static files are embedded in the binary at build time (`ui/`, `cmake/embed_web_assets.cmake`), and nothing loads from other origins.
- **Login.** On first start the daemon generates a password, logs it once (`web ui: initial password: …`) and stores its Argon2id hash in `$STATE_DIRECTORY/web-ui.passwd`. `HD_WEB_UI_PASSWORD` overrides the file. Sessions are HttpOnly SameSite=Strict cookies valid for 12 h. Every state-changing call needs a per-session CSRF token. Five failed logins from one address lock it out for five minutes. Responses carry a strict CSP.
- **`docs/getting_started.md`**: install → web UI → Tailscale/Headscale relay with Let's Encrypt (via systemd `LoadCredential=`), or WireGuard relay, with ports and troubleshooting.
- The container image exposes 8080, keeps the password hash in its state volume, and the smoke test logs into the UI in both modes.

### Changed

- **State-changing `/api/v1` calls on the metrics port are loopback-only.** They have no authentication, and Crow binds every interface, so anyone who could reach the metrics port could approve, deny or revoke HD peers. Remote callers now get 403 unless `metrics.admin_api_remote: true` / `--metrics-admin-remote` is set. Read-only endpoints and `/metrics` are unchanged.
- **The htmx admin page at `/admin` on the metrics port is removed**, replaced by the web UI. It loaded htmx from unpkg.com at runtime.
- `hyper-derp.service` sets `StateDirectory=hyper-derp` itself (previously only the wg-mode drop-in did).
- `wg peer show-config` output always parses as a `wg-quick` file: the `AllowedIPs = (your call)` placeholder was invalid syntax and is now a comment. The web UI fills in real addresses.

### Fixed

- **WireGuard peer labels were lost on restart unless the peer had a pubkey.** The roster writer only emitted the label after a pubkey. A `-` now holds the pubkey column, and old roster files load unchanged.
- **WireGuard peer names, labels and pubkeys are validated**:
  - names: 1–64 characters of `[A-Za-z0-9_.-]`
  - labels: at most 128 characters, no control characters
  - pubkeys: 44-character base64 of 32 bytes

  A name or label containing a newline used to be written verbatim into the line-oriented roster file, where it could inject extra `peer`/`link` lines on the next start.
- **`main()` no longer overflows the stack in debug builds.** `Server` (several MB of inline peer tables) lived on the stack twice; debug builds needed ~16 MB and crashed before the first line under the default 8 MB limit. It is now heap-allocated.

## [0.2.2] - 2026-11-29

### Added — container image

- **`ghcr.io/hyper-derp/hyper-derp`** multi-arch image (`linux/amd64`, `linux/arm64`), built from the new top-level `Dockerfile` and published by the release workflow on every tag as `:<version>`, `:<major>.<minor>` and `:latest`, and mirrored to Docker Hub as `kruskowski/hyper-derp`. Debian 13 slim runtime, runs as an unprivileged user (uid 10001), and ships the daemon, `hdcli`/`einheit`, `hdctl`, `hdwg` and the XDP objects. The default config at `/etc/hyper-derp/hyper-derp.yaml` runs DERP on 3340 with metrics on 9100 and the einheit channel enabled, so `docker exec -it hyper-derp hdcli` works out of the box. Run instructions and host requirements are in `docs/packaging.md`; a compose file is at `dist/docker/docker-compose.yaml`.
- **`dist/docker/seccomp.json`**. Docker's stock seccomp profile blocks io_uring, so the image ships Docker's default profile (moby/profiles `seccomp/v0.3.0`) plus `io_uring_setup`/`io_uring_enter`/`io_uring_register` and nothing else. It is regenerated with `tools/gen_seccomp_profile.py`.
- **`tools/docker_smoke_test.py`**. It runs the image under both seccomp profiles and checks `/health`, `hdcli`, a zero-loss `derp-scale-test` run, clean `docker stop`, and `mode: wireguard` startup. CI runs it on both architectures on every PR, and the release workflow runs it again before pushing.

### Fixed

- **SIGTERM/SIGINT were ignored whenever `metrics.port` was set**. Crow's default signal handling replaced the daemon's handlers, so a stop signal only shut down the metrics HTTP server and the relay kept running until SIGKILL (`systemctl stop` waited out `TimeoutStopSec`, and `docker stop` hit its 10 s kill). `MetricsStart` now calls `signal_clear()` and leaves shutdown to `main()`.
- **The daemon exited 0 when workers couldn't create their io_uring rings**. A worker whose `io_uring_setup` failed (seccomp, `kernel.io_uring_disabled`, memlock) logged `ring init failed` and returned. If every worker failed, the daemon drained and exited 0, which `Restart=on-failure` treats as a clean stop. If only some failed, it kept serving with dead shards that black-holed their peers. Any ring init failure now stops all workers, `DpRun` returns -1, and the daemon exits non-zero.
- **Builds with CMake 4**. CMake 4 rejects `cmake_minimum_required()` below 3.5, which msgpack-cxx cpp-6.1.1 still declares, and GitHub's runner images now ship CMake 4. `fetch.cmake` sets `CMAKE_POLICY_VERSION_MINIMUM=3.5` for fetched sub-projects. msgpack stays pinned to match einheit-cli's wire format.
- **BPF objects build natively on arm64**. `cmake/bpf.cmake` hardcoded `-I/usr/include/x86_64-linux-gnu`, which only worked on x86 hosts (including the arm64 cross-compile). It now uses the target's multiarch include dir.

### Added — wg-relay diagnostic surface

- **`--trace-forward-hashes` daemon flag**. When set, every wg-relay forward logs a SHA-256(payload) hash + length + source/destination peer pubkey prefix at two points: ingress (after the source peer matches and MAC1 verification, if applicable) and egress (just before `sendto` to the destination). Same hash on both lines proves the relay didn't mutate the frame; divergence flags a corrupting code path. Off by default — this is per-frame logging on the hot path and will tank throughput if left on. Aimed at diagnosing integrity-test failures where a single log line and aggregate counters aren't enough to triage.
- **Per-peer drop counters**. `wg peer list` now surfaces `peer.<i>.drop_no_link` and `peer.<i>.drop_pubkey_mismatch` alongside the existing per-peer byte counters. The aggregate counters in `wg show` are unchanged; these are the pair-attributable subset for diagnosing which peer's traffic is hitting which drop reason.
- **Per-source-IP drop histogram** for the three classes that aren't attributable to a known peer (`drop_unknown_src`, `drop_not_wg_shaped`, `drop_handshake_no_pubkey_match`). Surfaced via the new `wg show drop_sources` verb. Capped at 256 source IPs with FIFO eviction so spoofed-source storms don't grow the table without bound. Specifically targets the cloud-gcp-c4 internal-vs-external NAT-IP bug, where the runner traffic arrives at the relay from an IP not stamped on either peer and lights up `drop_handshake_no_pubkey_match` aggregately — now operators can see which IP it's coming from.

### Changed — wg-relay link-add error codes are differentiated

- **`link_limit_exceeded` is now its own error code**. Previously every `wg link add` failure mode (unknown peer, self-link, duplicate, iter-1 limit) collapsed into a single `wg_link_failed` response, so the benchmark runner couldn't tell "your star topology hit the one-link-per-peer limit" apart from "you typo'd a peer name." Each rejection reason now has its own code (`wg_peer_unknown`, `wg_link_self`, `link_limit_exceeded`, `wg_link_duplicate`); the iter-1 limit is documented in `wg link add --help`. Behaviour is unchanged — the rejection still happens at the same point in `LinkAddLocked` for the same reasons; only the surfaced error string changes.

The iter-1 invariant ("each peer is in at most one link") stands per the relay's design memory. Multi-link mesh routing is future work — it requires either per-link UDP ports or some form of in-packet introspection to disambiguate the destination from the source 4-tuple alone.

### Changed — wg-relay XDP attach is no longer silently fallback

- **Structured `xdp_attached` log line**. On successful attach the daemon now logs `xdp_attached iface=<nic> ifindex=N mode={drv,skb} driver=<gve|r8169|...> kernel=<release>` per attached NIC. The achieved mode is now legible from a single grep, instead of having to infer it from the older free-form "(ifindex=N, mode=native)" text.
- **`--xdp-mode={drv,skb,auto,off}` daemon flag**, default `drv`. Was previously hardcoded to "try DRV, fall back to SKB on failure" — a silent fallback that on the 0.2.1 cloud-gcp-c4 benchmark labelled rows "xdp" that were really running the userspace recv loop. Operators that want the historical behaviour pass `--xdp-mode=auto` explicitly. `off` skips XDP attach even when `--xdp-interface` is set, so the operator can leave the interface flag in their unit file but disable XDP at runtime without editing it.
- **Attach failure exits non-zero**. `XdpAttach` failure now logs `xdp_attach_failed iface=<nic> ifindex=N mode=<mode> driver=<drv> kernel=<release> reason=<errno-string>` and tears the relay down (`WgRelayStart` returns `nullptr` → `main.cc` exits non-zero). The runner gets a clear signal rather than a silent userspace fallback.

Note for cloud operators: gVNIC (Google) and vmxnet3 (VMware) do not advertise `XDP_DRV` mode on stock kernels through 6.12 — the daemon will fail attach with `reason=Operation not supported` under the default `--xdp-mode=drv`. Pass `--xdp-mode=auto` (or `=skb`) to opt into the generic-mode fallback explicitly.

## [0.2.1] - not released separately (shipped in 0.2.2)

### Added — wg-relay hardening

- **WG-shape filter at XDP**: drops packets whose first byte
  isn't a WireGuard message type (1/2/3/4) or whose length
  doesn't match the type. Fires before the source-IP lookup,
  so non-WG noise on the relay's port stops at the NIC and
  doesn't pollute `drop_unknown_src`. New counter
  `drop_not_wg_shaped`.
- **MAC1 verification for handshakes**: when both ends of a
  link have `wg peer pubkey` stamped, every handshake init
  / response from a registered peer is verified against the
  partner's pubkey via Blake2s-keyed MAC1. Mismatch drops
  with `drop_handshake_pubkey_mismatch`. Catches misconfigured
  clients (wrong relay, NAT collisions, stale endpoint reuse).
  Engages only when the partner pubkey is set, so existing
  operators keep today's behaviour exactly.
- **Automatic peer roaming** (`mode: wireguard`): a peer's
  endpoint auto-updates when their IP changes. Handshake from
  an unknown source is matched against every partner's pubkey
  via MAC1 to identify which peer it's from; a candidate
  endpoint is registered. The committed endpoint stays put
  until transport-data from the candidate confirms the roam,
  at which point the new endpoint is committed, the BPF map
  is refreshed (XDP fast path picks up the new endpoint), and
  the roster is persisted. New per-peer counter
  `endpoint_relearn`. Forged handshakes (attacker who knows
  the pubkey but lacks the private key) tick
  `drop_relearn_unconfirmed` and never commit.
- **Dynamic source-IP blocklist**: source IPs that produce
  repeated failed-confirm strikes (forged handshakes that
  never progressed to transport data) escalate onto a BPF
  blocklist. Defaults: 2 strikes / 60 s → 60 s block;
  5 / 1 h → 1 h block; 10 / 24 h → 24 h block. Blocked
  sources drop at the top of XDP. Closes the relay-as-
  anonymizer attack against the partner. New verb
  `wg blocklist list`. New counters `drop_blocklisted` (XDP)
  and per-IP strike records.
- **Endpoint-hijack defense**: a forged handshake init must receive a partner-attributable response (the partner's type-2 `receiver_index` matches the init's `sender_index`) before the candidate slot is allowed to confirm. A forger who can pass MAC1 but lacks the static-key handshake can no longer bounce the candidate to confirm by sending a matching-shaped transport-data packet of their own.
- **Type-2 from unknown source dropped outright**: legitimate handshake responses come from the committed responder endpoint, so an unknown-source type-2 has no place in the protocol and was an unauthenticated amplifier surface.
- **Retry-init forward rate-limit**: while a candidate is unconfirmed, the no-op-forward branch caps retry forwards at one per second per source. Legitimate `wg.ko` retries every 5 s; a flood of forged retries is clamped and then strikes into the blocklist.
- **Strike-table sweep**: stale strike entries (older than the widest policy window) are pruned during candidate expiry so spoofed-source one-shot strikes can't grow the table without bound.

### Added — Crypto

- **Standalone Blake2s** in `src/crypto/`. RFC 7693 reference
  port; libsodium ships Blake2b only and WireGuard's MAC1
  uses Blake2s specifically. Verified against the published
  "abc" / empty-input vectors.

## [0.2.0] - 2026-04-26

### Added — WireGuard Relay Mode
- **`mode: wireguard`**: transparent UDP relay for stock
  WireGuard clients. Two NAT'd peers point `Endpoint =`
  at hyper-derp; the relay forwards based on an
  operator-managed peer + link table. No WG semantics in
  the relay — works with `wg`, `wg-quick`, pfSense, the
  mobile WireGuard apps, with no client-side changes.
- **XDP fast path**: optional kernel-level forwarding via
  attached BPF program. Single-NIC `XDP_TX` for one-link
  topologies, dual-NIC `XDP_REDIRECT` for separated
  ingress/egress. Bare-metal 25 GbE: 10.4 Gbit/s
  single-peer TCP. GCP n2-standard-4 with gVNIC GQI:
  3.72 Gbit/s.
- **`hdcli` operator CLI** (bundled in the deb): driven
  via einheit's REPL with branded chafa banner. Add /
  remove peers and links, inspect counters, render
  ready-to-paste `[Peer]` blocks for new clients.

### Added — Packaging
- **einheit operator CLI baked into the deb** via CMake
  FetchContent. `apt install hyper-derp` is now fully
  functional out of the box: einheit binary, `hdcli`
  wrapper, chafa-branded REPL, vendored systemd drop-in
  with the WG/XDP capability bits, `/tmp/einheit/` IPC
  dir, kernel modules autoloaded by postinst.

### Added — HD Protocol
- HD Protocol: native relay with connection-time auth,
  zero per-packet header rewrite
- MeshData: 1:N selective routing with 2-byte peer IDs
- FleetData: cross-relay routing with 2-byte relay +
  peer IDs (4.3B addressable endpoints)
- Relay table with distance-vector route announcements
- Cross-relay fleet linking (`--hd-relay-id`,
  `--hd-seed-relay`), with PeerInfo forwarding so tunnels
  cross seed boundaries transparently
- DERP-to-HD bridge for mixed networks
- **HD SDK** (`sdk/`): `hd::sdk::Client` / `Tunnel` event-
  driven API (move-only pimpl, thread-safe callbacks,
  own-or-external I/O thread), zero-copy frame pool, C ABI
  wrapper
- **SDK extensions**: `hd_wg` (WireGuard integration,
  netlink, proxy, state machine), `hd_ice` (NAT traversal),
  `hd_bridge` (TCP/unix ↔ tunnel), `hd_policy`
  (header-only routing intent), `hd_fleet` (topology view)
- **`hdwg` daemon**: client-side WireGuard driver.
  Signals via HD MeshData (WGEX / CAND / FALL), tries
  direct UDP first, falls back to a local `wg.ko ↔ HD`
  proxy when direct fails. `--force-relay` for
  deterministic relay mode. Runtime direct→relay
  fallback on stalled tunnels (~15s detection via
  `WgNlGetPeerStats`; peer reset + `FALL` signal to the
  remote end to rekey on the new path)
- **`hdcat`**: netcat/socat for HD tunnels. TCP/UDP/unix-
  socket, stdin-stdout, YAML config, wildcard peer names
- **`hdctl`**: ZMQ IPC control CLI for the relay, and a
  YAML-driven bridge runner
- REST API: /api/v1/peers, /api/v1/relay
- STUN/TURN/ICE for Level 2 direct path
- XDP STUN binding + TURN channel forwarding
- AF_XDP dual-port relay (24.6 Gbps, 98% line rate)
- HD scale test tools (pthread + io_uring variants)
- UDP blaster for AF_XDP benchmarking

### Changed
- **Docs reorganised**: `docs/` is operator-facing only
  (quickstart, CLI handbook, configuration, packaging,
  building, hdwg). Internal design write-ups moved to
  `docs/design/`. Benchmark reports relocated to the
  separate `hyper-derp/HD.Benchmark` repo.
- **WG-relay quickstart slimmed** to a copy-paste
  homelab walkthrough — XDP / cloud / performance
  material moved out to the bench repo.
- `hdwg` flow: configure wg.ko with the direct endpoint
  *first* (never the proxy), so WG's roaming doesn't
  latch onto `127.0.0.1:<proxy>` before ICE can run.
  Fall back to proxy only on 5s ICE timeout or 500ms
  "no candidates".
- Direct-path promotion verified via fresh WG handshake
  (`WgNlGetPeerHandshake`) instead of the previous 3s
  unconditional timer, so iptables-blocked paths no
  longer show as "promoted to direct" while silently
  failing.

### Fixed
- HD relay-path RTT from ~100ms to ~1.5ms (65×
  improvement): `hdwg` no longer blocks on
  `SO_RCVTIMEO` after draining the client receive
  buffer; poll wakes it on new TCP data instead.
- `WgNlGetPeerHandshake` parsed netlink attributes
  order-dependently and missed `LAST_HANDSHAKE_TIME`
  when it arrived before `PUBLIC_KEY`; now
  order-independent.
- GET_DEVICE netlink dump interleaved with in-flight
  SET_DEVICE ACKs on the shared socket (returned EPROTO);
  uses a dedicated socket per query.

### Performance
- HD Protocol: 19,880 Mbps (2.55x Go derper)
- AF_XDP relay: 24,600 Mbps (3.15x Go derper, zero loss)
- HD beats DERP by 6.5% with 37% less loss at saturation
- Relay at 3% CPU forwarding 6 Gbps (client-bottlenecked)
- `hdwg` direct: 0.6 ms LAN RTT
- `hdwg` relayed: 1.5 ms RTT (same-host VMs, TLS)

## [0.1.5] - 2026-04-13

### Fixed
- ARM64 .deb was named _amd64.deb due to dpkg
  --print-architecture running on the host, not the
  cross-compile target. Now uses CMAKE_SYSTEM_PROCESSOR.

## [0.1.4] - 2026-04-13

### Added
- ARM64 .deb package in release pipeline (amd64 + arm64
  built in parallel, both attached to GitHub release)

## [0.1.3] - 2026-04-13

### Fixed
- SVG logos: removed mm units causing clipping in some
  browsers
- Data accuracy: corrected latency percentages, removed
  unsourced context switch claim from landing page, fixed
  stale libspdlog-dev in build docs
- Blog: μs units, em dashes, publish date set to 2026-04-15

### Changed
- Split configuration docs into practical guide and full
  CLI/config reference page
- Finalized project logo across site, favicon, and README
- Removed architecture section from README (covered on site)

## [0.1.2] - 2026-04-12

### Fixed
- Version string now derived from CMake PROJECT_VERSION
  instead of hardcoded in main.cc

## [0.1.1] - 2026-04-12

### Fixed
- Statically link spdlog and fmt to fix shared library
  mismatch across distros (Ubuntu vs Debian soname
  incompatibility)
- Remove libspdlog runtime dependency from .deb package

### Changed
- APT repository at https://hyper-derp.dev/repo/ with signed
  Release metadata (Origin, Suite, Codename, Architectures)
- Site deployed to https://hyper-derp.dev via GitHub Pages

## [0.1.0] - 2026-04-04

Initial release. Drop-in replacement for Tailscale's
Go-based derper.

### Added
- io_uring data plane with SEND_ZC, provided buffer rings,
  multishot recv, SINGLE_ISSUER + DEFER_TASKRUN
- DERP wire protocol (Tailscale-compatible): ServerKey,
  ClientInfo, ServerInfo, SendPacket, RecvPacket, KeepAlive,
  Ping, Pong
- NaCl box handshake with Curve25519 (libsodium)
- HTTP/1.1 upgrade path with probe and generate_204
  endpoints
- kTLS — kernel handles AES-GCM encrypt/decrypt,
  offloadable to NIC hardware
- Sharded worker architecture with cross-shard SPSC
  forwarding and lock-free rings
- Control plane with peer presence tracking and watcher
  notifications
- Backpressure via recv pause with adaptive hysteresis
  (peer-count-scaled thresholds, minimum pause duration)
- YAML config file support (rapidyaml) with CLI overrides
- Crow-based metrics server: /metrics (Prometheus),
  /health (JSON), /debug/workers, /debug/peers
- Debian packaging with systemd service (hardened unit
  file, DynamicUser, restricted syscall filter)
- CLI: --config, --port, --workers, --pin-workers,
  --sockbuf, --metrics-port, --tls-cert, --tls-key,
  --log-level, --debug-endpoints, --max-accept-rate,
  --sqpoll, --help, --version
- CI/CD: GitHub Actions pipeline (test, lint, package,
  release), ARM64 cross-compile
- 80 unit + integration tests
- Benchmark tools: derp-test-client, derp-scale-test
  (io_uring and pthread variants), derp-tun-proxy
- libFuzzer targets for HTTP parser and protocol codec

### Performance (GCP c4-highcpu, kTLS vs TS TLS)
- 2 vCPU: 3,730 Mbps (HD) vs 1,870 Mbps (TS), 10.8x
- 4 vCPU: 6,091 Mbps vs 2,798 Mbps, 3.5x
- 8 vCPU: 12,316 Mbps vs 4,670 Mbps, 2.7x
- 16 vCPU: 16,545 Mbps vs 7,834 Mbps, 2.1x
- HD sub-2% loss at all configs; TS 16-92% at saturation
- 30-41% lower p99 latency at 8-16 vCPU under load
  (HD 127-153 μs vs TS 214-218 μs at 150% of TS ceiling)
- Peer-count invariant: HD flat at 100 peers, TS -38%
- Tunnel quality: identical ~2 Gbps WireGuard throughput,
  7-8% fewer TCP retransmits at max load
