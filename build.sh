#!/bin/sh
# Build Clean-Room Lazy JIT Android APK for Atomic Heart in Docker (no PC files needed at build time):
#   ./build.sh --lazy
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
IMAGE=${IMAGE:-ahport-build}

# Optional HTTP proxy for every download (image, third_party, crates, Gradle), as host:port as seen
# from inside the container, e.g. AHPORT_PROXY=host.docker.internal:18080.
set --
if [ -n "${AHPORT_PROXY:-}" ]; then
  PH=${AHPORT_PROXY%:*} PP=${AHPORT_PROXY##*:}
  set -- -e "http_proxy=http://$AHPORT_PROXY" -e "https_proxy=http://$AHPORT_PROXY" \
    -e "JAVA_TOOL_OPTIONS=-Dhttp.proxyHost=$PH -Dhttp.proxyPort=$PP -Dhttps.proxyHost=$PH -Dhttps.proxyPort=$PP"
fi

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  echo "== building Docker image $IMAGE (first run only)"
  if [ -n "${AHPORT_PROXY:-}" ]; then
    docker build --platform linux/amd64 \
      --build-arg "http_proxy=http://$AHPORT_PROXY" --build-arg "https_proxy=http://$AHPORT_PROXY" \
      --build-arg "SDK_PROXY_OPTS=--proxy=http --proxy_host=$PH --proxy_port=$PP" \
      -t "$IMAGE" "$ROOT/docker"
  else
    docker build --platform linux/amd64 -t "$IMAGE" "$ROOT/docker"
  fi
fi

# Gradle and Cargo caches live in named volumes so rebuilds don't download them again.
exec docker run --rm --platform linux/amd64 \
  -v "$ROOT":/w \
  -v ahport-gradle:/root/.gradle \
  -v ahport-cargo-registry:/opt/cargo/registry \
  -w /w \
  "$@" \
  -e JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}" \
  -e FORCE="${FORCE:-}" \
  -e AHPORT_KEYSTORE="${AHPORT_KEYSTORE:-}" \
  -e AHPORT_KEYSTORE_PASSWORD="${AHPORT_KEYSTORE_PASSWORD:-}" \
  -e AHPORT_KEY_ALIAS="${AHPORT_KEY_ALIAS:-}" \
  -e AHPORT_KEY_PASSWORD="${AHPORT_KEY_PASSWORD:-}" \
  "$IMAGE" sh tools/build.sh --lazy
