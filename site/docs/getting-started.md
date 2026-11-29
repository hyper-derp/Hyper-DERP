---
title: Getting Started
description: From a fresh server to a working Tailscale or WireGuard relay, managed in the browser.
sidebar_position: 0
---

This guide takes you from nothing to a working relay you manage in the browser. Pick one of two jobs for it:

- **Tailscale / Headscale relay (DERP).** Your tailnet's devices fall back to it when they can't reach each other directly. Needs a public DNS name and a TLS certificate.
- **WireGuard relay.** Two plain WireGuard devices that are both behind NAT talk through it. No Tailscale involved, no certificate needed.

You need a Linux server with a public IP address. Any small VPS works. Debian 13 / Ubuntu 24.04 or newer is easiest; for Docker any distro with kernel 6.1+ works.

## 1. Install

### Docker

```sh
curl -fsSLO https://raw.githubusercontent.com/hyper-derp/Hyper-DERP/v0.3.x/dist/docker/docker-compose.yaml
curl -fsSLO https://raw.githubusercontent.com/hyper-derp/Hyper-DERP/v0.3.x/dist/docker/seccomp.json
docker compose up -d
```

`seccomp.json` is Docker's default security profile plus the three `io_uring` system calls the relay needs. Keep it next to the compose file.

### Debian / Ubuntu package

```sh
curl -fsSL https://hyper-derp.dev/repo/key.gpg | \
  sudo gpg --dearmor -o /usr/share/keyrings/hyper-derp.gpg
echo "deb [signed-by=/usr/share/keyrings/hyper-derp.gpg] https://hyper-derp.dev/repo stable main" | \
  sudo tee /etc/apt/sources.list.d/hyper-derp.list
sudo apt update && sudo apt install hyper-derp
sudo systemctl start hyper-derp
```

The package installs and enables a systemd service; it starts as a plain DERP relay on port 3340 until you configure it below.

## 2. Open the web UI

The UI listens on port 8080, on the server's loopback interface only, so it isn't exposed to the internet. From your own computer, open an SSH tunnel and browse to it:

```sh
ssh -L 8080:127.0.0.1:8080 you@your-server
# then open http://127.0.0.1:8080/
```

The first start generates a password and writes it to the log once:

```sh
docker compose logs | grep "initial password"           # Docker
sudo journalctl -u hyper-derp | grep "initial password"  # package
```

Sign in and change it under **Settings**. Lost it? Delete `/var/lib/hyper-derp/web-ui.passwd` (with Docker: inside the `hyper-derp-state` volume) and restart; a new one is logged.

The UI shows live traffic, connected clients and, depending on the mode, the WireGuard or Tailscale setup pages described below. See [Web UI](/docs/web-ui/) for a tour.

## 3a. Tailscale or Headscale relay

Tailscale clients only talk to DERP relays over HTTPS, with a certificate valid for the relay's hostname. You need:

1. A DNS name pointing at the server, e.g. `relay.example.com`.
2. A certificate for it. With Let's Encrypt:

   ```sh
   sudo apt install certbot
   sudo certbot certonly --standalone -d relay.example.com
   ```

3. Port 443 open in the firewall (TCP).

**Package.** The service runs as an unprivileged, dynamically allocated user that can't read Let's Encrypt's root-only private key and can't bind port 443. Grant both through systemd rather than loosening file permissions: `sudo systemctl edit hyper-derp` and add

```ini
[Service]
AmbientCapabilities=CAP_NET_BIND_SERVICE
LoadCredential=tls_cert:/etc/letsencrypt/live/relay.example.com/fullchain.pem
LoadCredential=tls_key:/etc/letsencrypt/live/relay.example.com/privkey.pem
```

systemd hands the service private copies under `/run/credentials/hyper-derp.service/`. Point the config at them in `/etc/hyper-derp/hyper-derp.yaml`:

```yaml
port: 443
tls_cert: /run/credentials/hyper-derp.service/tls_cert
tls_key: /run/credentials/hyper-derp.service/tls_key
web_ui:
  public_host: relay.example.com
```

then `sudo systemctl restart hyper-derp`. Renewed certificates are picked up on restart; let certbot do it: `sudo certbot reconfigure --cert-name relay.example.com --deploy-hook "systemctl restart hyper-derp"`.

**Docker.** Copy the certificate into a directory next to the compose file, readable by the container's user (uid 10001):

```sh
sudo install -d -o 10001 -m 700 certs
sudo install -o 10001 -m 600 /etc/letsencrypt/live/relay.example.com/fullchain.pem certs/cert.pem
sudo install -o 10001 -m 600 /etc/letsencrypt/live/relay.example.com/privkey.pem certs/key.pem
```

Create `hyper-derp.yaml` next to it with `port: 443`, `tls_cert: /etc/hyper-derp/certs/cert.pem`, `tls_key: /etc/hyper-derp/certs/key.pem` and the `web_ui:` block from `dist/docker/hyper-derp.yaml` (with `public_host` set), uncomment the two config/cert volume lines in `docker-compose.yaml`, change the port mapping to `"443:443"`, and add `cap_add: [NET_BIND_SERVICE]` plus `user: "0"`, or keep the relay on its default port 3340 and publish `"443:3340"`, which needs neither. Load the kernel's TLS module on the host once: `sudo modprobe tls`. Repeat the copy (and `docker compose restart`) after each renewal.

Now open **Connect Tailscale** in the web UI. It generates the snippet for your setup:

- **Tailscale:** paste the `derpMap` block into your tailnet policy file (admin console → Access controls) and save.
- **Headscale:** save the YAML as a file, add its path under `derp.paths` in Headscale's `config.yaml`, restart Headscale.

Check from any device in the tailnet with `tailscale netcheck`: the region "Hyper-DERP" should appear with a latency. Devices start showing up under **Clients** when they relay through it.

## 3b. WireGuard relay

Switch the relay to WireGuard mode. For the package, replace `/etc/hyper-derp/hyper-derp.yaml` with:

```yaml
mode: wireguard
wg_relay:
  port: 51820
  roster_path: /var/lib/hyper-derp/wg-roster
web_ui:
  public_host: 203.0.113.10   # your server's public IP or DNS name
einheit:
  ctl_endpoint: ipc:///tmp/einheit/hd-relay.ctl
  pub_endpoint: ipc:///tmp/einheit/hd-relay.pub
```

and `sudo systemctl restart hyper-derp`. With Docker, run it with `--network host` (the relay must see the devices' real addresses; see [packaging.md](https://github.com/hyper-derp/Hyper-DERP/blob/v0.3.x/docs/packaging.md#wireguard-relay-mode)). Open UDP port 51820 in the firewall.

Then, in the web UI's **WireGuard** page:

1. **Add both devices as peers.** Give each a name and the public `IP:port` its WireGuard traffic comes from: its own IP and `ListenPort`, or, behind a home router, the router's public IP and a port you forward to the device. Each device needs a fixed `ListenPort` in its WireGuard config.
2. **Link the two peers.**
3. **Click Config** on each peer. You get a complete WireGuard config for that device: paste its private key over the `PrivateKey` comment and import it (`/etc/wireguard/wg0.conf` + `wg-quick up wg0`, or the WireGuard app's "import from file").
4. Optional but recommended: **Set key** on each peer with its WireGuard public key. The relay then checks handshakes and automatically follows a device whose IP changes.

When both tunnels are up, the peers show as **active** and the overview graph shows traffic.

The same steps work from the command line with `hdcli`; see [wireguard_relay_quickstart.md](/docs/wireguard-relay/).

## Ports

| Port | Protocol | Needed for |
|------|----------|------------|
| 443 (or `port:`) | TCP | Tailscale/Headscale clients (DERP mode) |
| 51820 (or `wg_relay.port`) | UDP | WireGuard devices (wireguard mode) |
| 8080 | TCP | Web UI. Keep it on loopback and use an SSH tunnel |
| 9100 | TCP | Prometheus metrics, if enabled. Keep it internal |

## Troubleshooting

- **The UI says "cannot listen on 127.0.0.1:8080".** Something else uses the port. Set `web_ui.port` to another one.
- **Tailscale doesn't list the region.** The certificate must match `HostName` exactly, and port 443 must be reachable from the device: `curl https://relay.example.com/derp/probe` should return an empty 200.
- **WireGuard peers stay "never seen".** The relay only accepts packets from the exact `IP:port` you entered. Compare it with the address the device really sends from; behind NAT, make sure the router forwards the port and keeps it unchanged.
- **The relay exits right after starting in Docker with "ring init failed".** The container runs with Docker's default seccomp profile; pass `--security-opt seccomp=./seccomp.json`.

More: [configuration.md](/docs/configuration/) (every option), [packaging.md](https://github.com/hyper-derp/Hyper-DERP/blob/v0.3.x/docs/packaging.md) (Docker details), [OPERATIONS.md](/docs/operations/) (tuning, monitoring).
