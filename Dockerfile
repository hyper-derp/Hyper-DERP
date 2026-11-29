# syntax=docker/dockerfile:1.7
#
# Hyper-DERP container image. Multi-stage: a Debian 13 builder
# compiles the full install tree (daemon, operator CLI, BPF
# objects), and a slim Debian 13 runtime carries only the shared
# libraries those binaries link against. See docs/packaging.md
# for run instructions and the host requirements.

ARG DEBIAN_TAG=trixie

FROM debian:${DEBIAN_TAG} AS builder

ARG BUILD_TYPE=Release

RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential g++ clang cmake ninja-build pkg-config git \
      ca-certificates \
      liburing-dev libsodium-dev libssl-dev libbpf-dev libmnl-dev \
      libzmq3-dev cppzmq-dev libcli11-dev libasio-dev libboost-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# GCC for C/C++ to match the release .deb builds; clang is only
# used by cmake/bpf.cmake to compile the XDP objects.
RUN cmake -B /build -G Ninja \
      -DCMAKE_BUILD_TYPE=${BUILD_TYPE} \
      -DCMAKE_C_COMPILER=gcc \
      -DCMAKE_CXX_COMPILER=g++ \
      -DBUILD_TESTING=OFF \
    && cmake --build /build -j"$(nproc)" \
    && DESTDIR=/stage cmake --install /build --prefix /usr \
    && rm -rf /stage/usr/lib/systemd /stage/usr/include \
      /stage/usr/lib/*/cmake /stage/usr/share/doc \
    && if [ "${BUILD_TYPE}" = "Release" ]; then \
         find /stage/usr/bin -type f ! -name hdcli -exec strip {} + ; \
       fi

FROM debian:${DEBIAN_TAG}-slim AS runtime

ARG VERSION=dev
LABEL org.opencontainers.image.title="hyper-derp" \
      org.opencontainers.image.description="High-performance DERP and WireGuard relay (io_uring, kTLS, XDP)" \
      org.opencontainers.image.source="https://github.com/hyper-derp/Hyper-DERP" \
      org.opencontainers.image.licenses="MIT" \
      org.opencontainers.image.version="${VERSION}"

RUN apt-get update && apt-get install -y --no-install-recommends \
      liburing2 libsodium23 libssl3t64 libbpf1 libmnl0 libzmq5 \
      ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --uid 10001 --no-create-home \
      --shell /usr/sbin/nologin hyperderp \
    && install -d -o hyperderp -g hyperderp /var/lib/hyper-derp \
    && install -d -m 1777 /tmp/einheit

COPY --from=builder /stage/ /
COPY dist/docker/hyper-derp.yaml /etc/hyper-derp/hyper-derp.yaml

USER hyperderp
WORKDIR /var/lib/hyper-derp
VOLUME ["/var/lib/hyper-derp"]

# 3340/tcp DERP, 51820/udp wireguard relay, 8080/tcp web UI,
# 9100/tcp metrics.
EXPOSE 3340/tcp 51820/udp 8080/tcp 9100/tcp

STOPSIGNAL SIGTERM
ENTRYPOINT ["/usr/bin/hyper-derp"]
CMD ["--config", "/etc/hyper-derp/hyper-derp.yaml"]
