#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"
TAILRTC_DIR="${ROOT_DIR}/tailrtc"
CRYPTO_BACKEND="${TAILRTC_CRYPTO_BACKEND:-openssl}"

echo "== build.sh =="
echo "ROOT=${ROOT_DIR}"
echo "BUILD_DIR=${BUILD_DIR}"
echo "CRYPTO_BACKEND=${CRYPTO_BACKEND}"

cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DTAILRTC_CRYPTO_BACKEND="${CRYPTO_BACKEND}"
cmake --build "${BUILD_DIR}" -j --target trlinux test_auth_cookie tr_media_test tr_capture_bounds_test tr_media_idle_test tr_tile_test tr_cursor_test tr_media_vaapi_test tr_media_gst_test tr_audio_e2e e2e_peer dcpeer xqptr xsel_probe ime_dcpeer xsink

echo "BUILD_OK"
echo "artifacts:"
ls -lh "${BUILD_DIR}/trlinux" "${BUILD_DIR}/test_auth_cookie" "${BUILD_DIR}/tr_media_test" "${BUILD_DIR}/tr_capture_bounds_test" "${BUILD_DIR}/tr_media_idle_test" "${BUILD_DIR}/tr_tile_test" "${BUILD_DIR}/tr_cursor_test" "${BUILD_DIR}/tr_media_vaapi_test" "${BUILD_DIR}/tr_media_gst_test" "${BUILD_DIR}/tr_audio_e2e" "${BUILD_DIR}/e2e_peer" "${BUILD_DIR}/dcpeer" "${BUILD_DIR}/xqptr" "${BUILD_DIR}/xsel_probe" "${BUILD_DIR}/ime_dcpeer" "${BUILD_DIR}/xsink"
