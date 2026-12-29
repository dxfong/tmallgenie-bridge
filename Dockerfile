# Dockerfile for tmallgenie-bridge (self-contained, clone-and-build).
#
# Build context is the repository root:
#
#   git clone https://github.com/dxfong/tmallgenie-bridge.git
#   cd tmallgenie-bridge
#   docker compose up -d --build          # or: docker build -t tmallgenie-bridge .
#
# The upstream SDK (sepnic/tmallgenie_open) is fetched inside the build stage,
# so this repository does NOT redistribute any upstream source or the
# closed-source libtmallgenie_protocol.a. See README / NOTICE.
#
# Stage 1: compile the C bridge against upstream open sources + the prebuilt
# protocol archive matching the target architecture.
FROM ubuntu:22.04 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
        cmake build-essential ca-certificates git \
    && rm -rf /var/lib/apt/lists/*

# Upstream checkout. Override UPSTREAM_REPO / UPSTREAM_REF to pin a fork or tag.
ARG UPSTREAM_REPO=https://github.com/sepnic/tmallgenie_open.git
ARG UPSTREAM_REF=main
RUN git clone --depth 1 --branch "${UPSTREAM_REF}" "${UPSTREAM_REPO}" /src/tmallgenie_open

# This repository's bridge sources.
COPY . /src/tmallgenie-bridge

# Optional offline override: place a full upstream checkout under ./upstream/
# and it replaces the cloned tree (useful when GitHub is unreachable).
COPY upstream/ /src/tmallgenie_open/

# CMAKE_SYSTEM_PROCESSOR normally matches the target arch; pass explicitly so
# cross-building with buildx/qemu selects the right prebuilt .a file.
ARG TARGETARCH
RUN set -eux; \
    case "${TARGETARCH:-}" in \
      arm64) ARCH=aarch64 ;; \
      amd64) ARCH=x86_64 ;; \
      arm)   ARCH=armv7l ;; \
      *)     ARCH="$(uname -m)" ;; \
    esac; \
    cmake -S /src/tmallgenie-bridge -B /build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_SYSTEM_PROCESSOR="${ARCH}" \
        -DTOP_DIR=/src/tmallgenie_open; \
    cmake --build /build -j"$(nproc)"; \
    strip /build/genie-bridge; \
    ls -lh /build/genie-bridge

# Stage 2: runtime. ubuntu:22.04 (cached by stage 1); 22.04-slim is missing on
# some mirrors. No ALSA / PortAudio / Snowboy libraries are needed.
FROM ubuntu:22.04

RUN apt-get update && apt-get install -y --no-install-recommends \
        qrencode ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /build/genie-bridge /usr/local/bin/genie-bridge

# /data holds GenieAccount.json (uuid + accessToken) and GenieMac.txt.
# Mount it as a volume, otherwise every restart re-activates the device.
WORKDIR /data
ENV GENIE_ACCOUNT_FILE=/data/GenieAccount.json \
    GENIE_MAC_FILE=/data/GenieMac.txt \
    GENIE_HTTP_PORT=8080 \
    TZ=Asia/Shanghai

EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --start-period=20s --retries=3 \
    CMD curl -fsS http://127.0.0.1:8080/health || exit 1

# Optional: set GENIE_BRIDGE_TOKEN to require X-Genie-Token / ?token=.
# Optional: set GENIE_BIZ_TYPE / GENIE_BIZ_GROUP / GENIE_BIZ_SECRET to use your
#           own biz instead of the SDK's shared default (needs enterprise cert).
CMD ["genie-bridge"]
