---
title: Web UI
description: The browser admin UI built into Hyper-DERP.
sidebar_position: 1
---

Hyper-DERP serves a browser admin UI from the daemon itself, in every mode. It needs no separate install, loads nothing from the internet, and listens on `127.0.0.1:8080` by default.

![WireGuard page of the web UI](/img/web-ui-wireguard.png)

## Pages

- **Overview.** Status, uptime, connected clients or peers, totals and a live five-minute traffic chart.
- **WireGuard** (wireguard mode). Add devices as peers, link them, set their public keys, and see which are active and what was blocked. **Config** produces a complete WireGuard config for each device, tunnel addresses included.
- **Clients** (DERP mode). Every connected Tailscale or HD client.
- **Approvals** (HD enrollment). Approve, deny or revoke clients.
- **Connect Tailscale** (DERP mode). Generates the `derpMap` block for your tailnet policy file and the Headscale DERP map file for your relay's hostname.
- **Settings.** Change the password, sign out.

![Generated WireGuard config](/img/web-ui-wg-config.png)

## Reaching it

The UI only listens on the server's loopback interface. From your computer:

```sh
ssh -L 8080:127.0.0.1:8080 you@your-server
# open http://127.0.0.1:8080/
```

To serve it on the network instead, set `web_ui.bind` (and preferably `tls_cert`/`tls_key`) as described in [Configuration](/docs/configuration/#web-ui).

## Password

The first start generates a password and logs it once:

```sh
sudo journalctl -u hyper-derp | grep "initial password"   # package
docker logs hyper-derp 2>&1 | grep "initial password"    # Docker
```

Only its Argon2id hash is stored, in `/var/lib/hyper-derp/web-ui.passwd`. Change it under **Settings**. To reset a lost password, delete that file and restart, and a new one is logged. To choose it up front, set `HD_WEB_UI_PASSWORD` (at least 10 characters) in the service's or container's environment.

## Security

- Every API call needs a session cookie (HttpOnly, SameSite=Strict, valid for 12 hours), and every change also needs a per-session CSRF token.
- Five failed logins from one address lock that address out for five minutes.
- A strict Content-Security-Policy applies; the page runs only its own embedded script.
- Peer names, labels and keys are validated before they are stored.
