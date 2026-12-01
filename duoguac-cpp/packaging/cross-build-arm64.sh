#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${REPO_DIR}/build-arm64"
IMAGE_NAME="${DUOGUAC_CROSS_IMAGE:-duoguac-cross-arm64:trixie}"
BUILD_VOLUME="${DUOGUAC_CROSS_VOLUME:-duoguac-arm64-build}"

mkdir -p "${OUT_DIR}"

if [[ "${DUOGUAC_REBUILD_IMAGE:-0}" == "1" ]] || ! docker image inspect "${IMAGE_NAME}" >/dev/null 2>&1; then
  docker build \
    -f "${SCRIPT_DIR}/Dockerfile.cross-arm64" \
    -t "${IMAGE_NAME}" \
    "${SCRIPT_DIR}"
fi

docker volume create "${BUILD_VOLUME}" >/dev/null

CONFORMANCE_DIR="$(cd "${REPO_DIR}/.." && pwd)/protocol-conformance"
EXTRA_MOUNTS=()
if [[ -d "${CONFORMANCE_DIR}" ]]; then
  EXTRA_MOUNTS+=(-v "${CONFORMANCE_DIR}:/protocol-conformance:ro")
fi

docker run --rm \
  -v "${REPO_DIR}:/src:ro" \
  "${EXTRA_MOUNTS[@]}" \
  -v "${BUILD_VOLUME}:/build" \
  -v "${OUT_DIR}:/out" \
  -e QT_QPA_PLATFORM=offscreen \
  -e DUOGUAC_CONFORMANCE_DIR=/protocol-conformance \
  "${IMAGE_NAME}" \
  bash -lc '
    set -euo pipefail
    cmake -S /src -B /build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=/src/packaging/toolchain-arm64-trixie.cmake \
      -DDUOGUAC_BUILD_TESTS=ON
    cmake --build /build --parallel
    file /build/duoguac
    ctest --test-dir /build --output-on-failure
    install -m 0755 /build/duoguac /out/duoguac
  '

echo "Cross-built ARM64 binary ready at ${OUT_DIR}/duoguac"
