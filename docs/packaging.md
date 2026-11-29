# Container Image

`ghcr.io/hyper-derp/hyper-derp` is a multi-arch (`linux/amd64`, `linux/arm64`) image published by `.github/workflows/release.yml` on every release tag. The same manifest is pushed to Docker Hub as `kruskowski/hyper-derp` (`docker pull kruskowski/hyper-derp:0.3.0`), so either name works in every example below. It is built from the top-level `Dockerfile` and carries the same binaries as the `.deb`: `hyper-derp`, `hdcli` + `einheit`, `hdctl`, `hdwg`, the test/bench clients and `/usr/lib/hyper-derp/wg_relay.bpf.o`.

| Tag | Meaning |
|-----|---------|
| `:0.3.0` | Exact release |
| `:0.3` | Latest patch of a minor series |
| `:latest` | Latest non-prerelease |

Docker Hub publishing is enabled by the `DOCKERHUB_TOKEN` repository secret and the `DOCKERHUB_USERNAME` repository variable. If either is unset the release publishes to ghcr.io only.

Each image carries an SBOM and a build provenance attestation (`docker buildx imagetools inspect ghcr.io/hyper-derp/hyper-derp:0.3.0 --format '{{json .SBOM}}'`).

## Image layout

| Path | Purpose |
|------|---------|
| `/etc/hyper-derp/hyper-derp.yaml` | Container default config (`dist/docker/hyper-derp.yaml`): DERP on 3340, web UI on 8080, metrics on 9100, einheit IPC enabled |
| `/etc/hyper-derp/hyper-derp.yaml.example` | Full reference config |
| `/var/lib/hyper-derp/` | State volume (web UI password hash, WG roster, commit log); owned by uid 10001 |
| `/tmp/einheit/` | einheit IPC sockets for `hdcli` |

The image runs as `hyperderp` (uid 10001) with no capabilities. Base is `debian:trixie-slim`, about 140 MB.

## io_uring and seccomp

Docker's default seccomp profile has blocked `io_uring_setup`/`io_uring_enter`/`io_uring_register` since Docker 25, and the DERP data plane is built on io_uring. Under the stock profile every worker logs `worker N ring init failed` and the daemon exits non-zero.

Run with `dist/docker/seccomp.json` instead. It is Docker's default profile ([moby/profiles](https://github.com/moby/profiles), pinned tag) plus exactly those three syscalls, so every other default restriction stays in place. It is generated, not hand-edited:

```sh
tools/gen_seccomp_profile.py            # re-fetch the pinned upstream, rewrite dist/docker/seccomp.json
tools/gen_seccomp_profile.py --tag seccomp/v0.4.0   # bump upstream
```

`--security-opt seccomp=unconfined` also works but drops the whole syscall filter; prefer the profile.

## DERP mode

```sh
curl -fsSLO https://raw.githubusercontent.com/hyper-derp/Hyper-DERP/v0.3.x/dist/docker/seccomp.json

docker run -d --name hyper-derp --restart unless-stopped \
  --security-opt seccomp=./seccomp.json \
  -p 3340:3340 \
  -p 127.0.0.1:8080:8080 \
  -p 127.0.0.1:9100:9100 \
  -v hyper-derp-state:/var/lib/hyper-derp \
  ghcr.io/hyper-derp/hyper-derp:0.3.0

docker logs hyper-derp 2>&1 | grep "initial password"
# web UI: http://127.0.0.1:8080/ (from elsewhere: ssh -L 8080:127.0.0.1:8080 host)
curl -s http://127.0.0.1:9100/health
docker exec -it hyper-derp hdcli            # operator REPL
docker exec hyper-derp hdcli show status    # one-shot
```

Or with compose: `dist/docker/docker-compose.yaml` (keep `seccomp.json` next to it).

#### Web UI

Inside the container the UI listens on all interfaces (the container default config binds `0.0.0.0`); the `-p 127.0.0.1:8080:8080` mapping keeps it on the host's loopback. The first start logs a generated password and stores its hash in the state volume, so it survives restarts and image upgrades. To choose the password yourself pass `-e HD_WEB_UI_PASSWORD=...` (at least 10 characters). It is not persisted then, and changes made in the UI last until the next restart. With `--network host` (wireguard mode) the bind address applies to the host's own interfaces. A config you mount without a `web_ui:` block uses the default `127.0.0.1`, which is the host's loopback there. Only the image's built-in config binds `0.0.0.0`.

### TLS / kTLS and HD mode

Mount a config and the certificate material read-only:

```sh
docker run -d --name hyper-derp --restart unless-stopped \
  --security-opt seccomp=./seccomp.json \
  -p 443:3340 \
  -v ./hyper-derp.yaml:/etc/hyper-derp/hyper-derp.yaml:ro \
  -v ./certs:/etc/hyper-derp/certs:ro \
  -v hyper-derp-state:/var/lib/hyper-derp \
  ghcr.io/hyper-derp/hyper-derp:0.3.0
```

with `tls_cert: /etc/hyper-derp/certs/cert.pem` and `tls_key: /etc/hyper-derp/certs/key.pem` in the config. The files must be readable by uid 10001. kTLS needs the host's `tls` module loaded (`modprobe tls` on the host; containers can't load modules). HD mode (`hd.relay_key`) refuses to start without TLS.

## WireGuard relay mode

The relay matches peers by source `IP:port`, so it must see the peers' real addresses: use `--network host`. Docker's NAT on a bridge network can rewrite the source port of forwarded traffic.

Without XDP no capabilities are needed:

```sh
docker run -d --name hyper-derp --restart unless-stopped \
  --network host \
  --security-opt seccomp=./seccomp.json \
  -v ./hyper-derp.yaml:/etc/hyper-derp/hyper-derp.yaml:ro \
  -v hyper-derp-state:/var/lib/hyper-derp \
  ghcr.io/hyper-derp/hyper-derp:0.3.0
```

using the `mode: wireguard` config from [wireguard_relay_quickstart.md](wireguard_relay_quickstart.md), then `docker exec -it hyper-derp hdcli` in place of `hdcli` for the rest of that walkthrough.

### With the XDP fast path

XDP attach needs `CAP_NET_ADMIN` and `CAP_BPF`. Docker only gives added capabilities to root inside the container (a non-root user's effective set stays empty), so run as uid 0 but drop everything else:

```sh
docker run -d --name hyper-derp --restart unless-stopped \
  --network host \
  --user 0 --cap-drop ALL --cap-add NET_ADMIN --cap-add BPF \
  --security-opt seccomp=./seccomp.json \
  -v ./hyper-derp.yaml:/etc/hyper-derp/hyper-derp.yaml:ro \
  -v hyper-derp-state:/var/lib/hyper-derp \
  ghcr.io/hyper-derp/hyper-derp:0.3.0
```

with `wg_relay.xdp_interface: <nic>` in the config. The shipped seccomp profile allows `bpf()` only for processes holding `CAP_BPF` or `CAP_SYS_ADMIN`, so this works without loosening it. `--xdp-mode` is a CLI flag only (default `drv`). On NICs without native XDP (e.g. gVNIC) append `--config /etc/hyper-derp/hyper-derp.yaml --xdp-mode auto` after the image name. Arguments there replace the image's default `CMD`, so `--config` has to be repeated.

## Host requirements

The container can't set these; configure them on the host.

- Kernel ≥ 6.1 for `DEFER_TASKRUN` (the data plane logs `worker N using DEFER_TASKRUN` when it is available).
- `modprobe tls` for kTLS; `modprobe wireguard` only if you run `hdwg` against the host's interfaces.
- `net.core.rmem_max` / `net.core.wmem_max` if you set `sockbuf:`. These are not namespaced, so `--sysctl` can't set them per container. See [OPERATIONS.md](../OPERATIONS.md#sysctl-settings).
- `workers: 0` sizes to the CPUs the container can see. `--cpus` is a CFS quota and doesn't change that count, so set `workers:` explicitly, or use `--cpuset-cpus`, when limiting CPU.

## Building locally

```sh
docker build -t hyper-derp:dev .
docker build --build-arg BUILD_TYPE=RelWithDebInfo -t hyper-derp:dbg .   # unstripped
tools/docker_smoke_test.py hyper-derp:dev
```

`tools/docker_smoke_test.py` is what CI runs on both architectures on every PR, and again before a release image is pushed. It checks that the daemon fails fast under the stock seccomp profile, that DERP mode serves `/health`, answers `hdcli`, relays traffic without loss and stops cleanly on `docker stop`, and that `mode: wireguard` starts.

## Not covered

- Kubernetes manifests or Helm charts. The image works in a pod with the same seccomp profile (`securityContext.seccompProfile: Localhost`), but no manifests ship.
- Image signing with cosign. Provenance and SBOM attestations ship; signatures don't yet.
