---
title: Configuration
description: >-
  How to configure Hyper-DERP for common deployment scenarios.
sidebar_position: 2
---

Hyper-DERP reads a YAML config file and accepts CLI flag overrides. CLI flags take precedence over file values.

```sh
hyper-derp --config /etc/hyper-derp/hyper-derp.yaml
```

## TLS / kTLS

Both `tls_cert` and `tls_key` must be set to enable TLS. HD performs the handshake in userspace (OpenSSL) then installs the session keys in the kernel for kTLS offload.

```yaml
tls_cert: /etc/hyper-derp/cert.pem
tls_key: /etc/hyper-derp/key.pem
```

kTLS requires kernel 5.19+ with the `tls` module loaded:

```bash
sudo modprobe tls
# Persist across reboots:
echo tls | sudo tee /etc/modules-load.d/tls.conf
```

Verify kTLS is active after starting HD:

```bash
cat /proc/net/tls_stat
```

Without TLS, HD accepts plain TCP DERP connections. This is only useful for testing or when TLS is terminated by a reverse proxy.

## Workers

Each worker owns a disjoint set of peer connections and runs its own io_uring event loop. Default is one per CPU core.

```yaml
workers: 4
```

For kTLS, the optimal count is usually the physical core count — hyperthreads add little because the bottleneck is memory bandwidth and kernel crypto.

| vCPU | Optimal workers | Peak throughput |
|-----:|----------------:|----------------:|
| 4 | 2 | 6,091 Mbps |
| 8 | 4 | 12,316 Mbps |
| 16 | 8–10 | 16,545 Mbps |

### CPU Pinning

Pin workers to physical cores to reduce cache thrashing from thread migration. The number of core IDs must match the worker count.

```yaml
workers: 4
pin_cores: [0, 1, 2, 3]
```

On a machine with hyperthreading, pin to physical cores only (skip the hyperthread siblings).

## Web UI

The relay serves a browser admin UI in every mode: an overview with live traffic, the connected clients, HD enrollment approvals, WireGuard peer and link management with ready-to-paste client configs, and a generator for the Tailscale / Headscale DERP map entry. It is on by default and listens on `127.0.0.1:8080`.

```yaml
web_ui:
  enabled: true
  bind: 127.0.0.1          # 0.0.0.0 to expose it (password-protected)
  port: 8080
  # password_file: /var/lib/hyper-derp/web-ui.passwd
  # tls_cert: /etc/hyper-derp/ui-cert.pem
  # tls_key: /etc/hyper-derp/ui-key.pem
  # public_host: relay.example.com   # pre-fills client configs
```

### Password

On first start the relay generates a password, logs it once at warning level and stores only its Argon2id hash in `password_file` (default `$STATE_DIRECTORY/web-ui.passwd`, i.e. `/var/lib/hyper-derp/web-ui.passwd` under systemd):

```sh
journalctl -u hyper-derp | grep "initial password"     # systemd
docker logs hyper-derp 2>&1 | grep "initial password"   # Docker
```

Change it under Settings in the UI. To reset a lost password, delete the file and restart; a new one is generated and logged. Alternatively set `HD_WEB_UI_PASSWORD` in the environment (at least 10 characters). It then wins over the file and is not persisted.

### Exposure

Keep the default loopback bind and reach the UI through an SSH tunnel (`ssh -L 8080:127.0.0.1:8080 relay`) or a reverse proxy that terminates TLS. Binding `0.0.0.0` works (every API call needs a session; logins are rate limited per address) but then set `tls_cert`/`tls_key` so the password and session cookie aren't sent in clear text.

Security details: sessions are HttpOnly SameSite=Strict cookies valid for 12 hours; every state-changing request also needs a per-session CSRF token header; five failed logins from one address lock it out for five minutes; responses carry a strict Content-Security-Policy and the UI loads nothing from other origins.

## Metrics

State-changing calls on the metrics port's `/api/v1` management API are unauthenticated, so since 0.3.0 they are accepted from loopback only. Use the web UI for remote management, or set `metrics.admin_api_remote: true` on a trusted network.

Enable the Prometheus metrics endpoint by setting a port:

```yaml
metrics:
  port: 9090
```

This serves `/metrics` (Prometheus), `/health` (JSON), and optionally `/debug/workers` and `/debug/peers`.

The metrics server can use its own TLS certificate, separate from the DERP cert:

```yaml
metrics:
  port: 9090
  tls_cert: /etc/hyper-derp/metrics-cert.pem
  tls_key: /etc/hyper-derp/metrics-key.pem
```

### Debug Endpoints

`/debug/*` endpoints expose per-peer state including public keys. Do not enable in production.

```yaml
metrics:
  port: 9090
  debug_endpoints: true
```

## Socket Buffers

Larger buffers absorb traffic bursts but increase per-connection memory. For high-throughput deployments, raise both the HD setting and the system maximum:

```yaml
sockbuf: 2097152
```

```bash
sysctl -w net.core.rmem_max=4194304
sysctl -w net.core.wmem_max=4194304
```

## SQPOLL

io_uring SQPOLL mode uses a kernel thread to poll the submission queue, eliminating syscall overhead. Costs one busy-spinning kernel thread per worker.

```yaml
sqpoll: true
```

Requires `CAP_SYS_NICE` or root. The packaged systemd unit already grants `CAP_SYS_NICE`.

## Example Configs

### Minimal (testing)

```yaml
port: 3340
log_level: debug
```

No TLS, auto workers, no metrics. Accepts plain TCP.

### Production

```yaml
port: 443
workers: 8
pin_cores: [0, 1, 2, 3, 4, 5, 6, 7]
sockbuf: 2097152

tls_cert: /etc/hyper-derp/cert.pem
tls_key: /etc/hyper-derp/key.pem

log_level: info

metrics:
  port: 9090
```

### High-throughput relay

```yaml
port: 443
workers: 10
pin_cores: [0, 1, 2, 3, 4, 5, 6, 7, 8, 9]
sockbuf: 4194304
sqpoll: true

tls_cert: /etc/hyper-derp/cert.pem
tls_key: /etc/hyper-derp/key.pem

log_level: warn

metrics:
  port: 9090
```

Pair with kernel tuning from the [operations guide](/docs/operations/#kernel-tuning).

## Full Reference

See [CLI & Config Reference](/docs/reference/) for every option, its type, default, range, and the full list of compile-time constants.
