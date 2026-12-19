#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"
TAILRTC_DIR="${ROOT_DIR}/tailrtc"
MBEDTLS_MIN="${TAILRTC_DIR}/.deps/mbedtls-min"

echo "== build.sh =="
echo "ROOT=${ROOT_DIR}"
echo "BUILD_DIR=${BUILD_DIR}"

if [ ! -f "${MBEDTLS_MIN}/lib/libmbedtls.a" ]; then
  echo "mbedtls-min missing; building via tailrtc/scripts/build_mbedtls_min.sh"
  (cd "${TAILRTC_DIR}" && bash scripts/build_mbedtls_min.sh)
fi

cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}" -j --target trlinux tr_media_test tr_audio_e2e e2e_peer dcpeer xqptr xsel_probe ime_dcpeer xsink

echo "BUILD_OK"
echo "artifacts:"
ls -lh "${BUILD_DIR}/trlinux" "${BUILD_DIR}/tr_media_test" "${BUILD_DIR}/tr_audio_e2e" "${BUILD_DIR}/e2e_peer" "${BUILD_DIR}/dcpeer" "${BUILD_DIR}/xqptr" "${BUILD_DIR}/xsel_probe" "${BUILD_DIR}/ime_dcpeer" "${BUILD_DIR}/xsink"
