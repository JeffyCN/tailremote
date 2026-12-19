#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"

MEDIA_BIN="${BUILD_DIR}/tr_media_test"
AUDIO_BIN="${BUILD_DIR}/tr_audio_e2e"
HOST_SH="${ROOT_DIR}/tests/e2e/host_e2e.sh"
DC_SH="${ROOT_DIR}/tests/e2e/dc_e2e.sh"
BROWSER_PY="${ROOT_DIR}/tests/e2e/browser_e2e.py"
CLIP_SH="${ROOT_DIR}/tests/e2e/clipboard_e2e.sh"
IME_SH="${ROOT_DIR}/tests/e2e/ime_e2e.sh"
ACL_SH="${ROOT_DIR}/tests/e2e/acl_e2e.sh"
RECONNECT_SH="${ROOT_DIR}/tests/e2e/reconnect_e2e.sh"
GW_SH="${ROOT_DIR}/tests/e2e/gateway_e2e.sh"
CLIPPUSH_SH="${ROOT_DIR}/tests/e2e/clipboard_push_e2e.sh"

pass_items=0
total_items=11

# last line of each item, as printed by the item itself
declare -A LASTLINE=()

# extract the "n/N" score at the end of an item's last line, "?" when absent
score_of() {
  local last="${1:-}"
  local s
  s="$(printf '%s' "${last}" | sed -n -e 's/ ([^)]*)$//' -e 's/.*: \([0-9][0-9]*\/[0-9][0-9]*\)$/\1/p')"
  printf '%s' "${s:-?}"
}

# run_one <NAME> <command...>: the item passes when its exit code is 0 and
# its own last line is "<NAME>: n/n" (n equal on both sides; a SKIP note may
# follow).  No count is written here: an item that grows keeps passing, an
# item that reports a partial score or a non-zero exit fails.
run_one() {
  local name="$1"
  local expect="exit 0 and last line ${name}: n/n"
  shift 1
  echo "===== ${name} ====="
  local log="/tmp/trlinux-test-${name}-$$.log"
  "$@" >"${log}" 2>&1
  local rc=$?
  cat "${log}"
  local last
  last=$(tail -n 1 "${log}")
  echo "RC=${rc} LAST=${last}"
  LASTLINE["${name}"]="${last}"
  rm -f "${log}"
  local re="^${name}: ([0-9]+)/([0-9]+)( \([^)]*\))?$"
  if [ "${rc}" -eq 0 ] && [[ "${last}" =~ ${re} ]] && [ "${BASH_REMATCH[1]}" = "${BASH_REMATCH[2]}" ]; then
    echo "ITEM_${name}: PASS (${last})"
    pass_items=$((pass_items+1))
    return 0
  else
    echo "ITEM_${name}: FAIL (expected ${expect}, got rc=${rc} last=${last})"
    return 1
  fi
}

run_match() {
  local name="$1"
  local expect_re="$2"
  shift 2
  echo "===== ${name} ====="
  local log="/tmp/trlinux-test-${name}-$$.log"
  "$@" >"${log}" 2>&1
  local rc=$?
  cat "${log}"
  local last
  last=$(tail -n 1 "${log}")
  echo "RC=${rc} LAST=${last}"
  LASTLINE["${name}"]="${last}"
  rm -f "${log}"
  if [ "${rc}" -eq 0 ] && echo "${last}" | grep -Eq "${expect_re}"; then
    echo "ITEM_${name}: PASS (${last})"
    pass_items=$((pass_items+1))
    return 0
  else
    echo "ITEM_${name}: FAIL (expected ${expect_re}, got rc=${rc} last=${last})"
    return 1
  fi
}

# 1) MEDIA-E2E
run_one "MEDIA-E2E" "${MEDIA_BIN}" || true

# 2) AUDIO-E2E
run_one "AUDIO-E2E" "${AUDIO_BIN}" || true

# 3) HOST-E2E
run_one "HOST-E2E" bash "${HOST_SH}" || true

# 4) DC-E2E
TRLINUX="${BUILD_DIR}/trlinux" \
WEBROOT="${ROOT_DIR}/web" \
DCPEER_BIN="${BUILD_DIR}/dcpeer" \
XQPTR_BIN="${BUILD_DIR}/xqptr" \
run_one "DC-E2E" bash "${DC_SH}" || true

# 5) BROWSER-E2E
run_match "BROWSER-E2E" "^BROWSER-E2E: [0-9]+/[0-9]+$" python3 "${BROWSER_PY}" || true

# 6) CLIP-E2E
run_one "CLIP-E2E" bash "${CLIP_SH}" || true

# 7) IME-E2E
run_one "IME-E2E" bash "${IME_SH}" || true

# 8) ACL-E2E (CIDR allowlist, --no-token safety guard, /0 guard)
run_one "ACL-E2E" bash "${ACL_SH}" || true

# 9) RECONNECT-E2E (second peer after first exits; new session id; capture continues)
run_one "RECONNECT-E2E" bash "${RECONNECT_SH}" || true

# 10) GATEWAY-E2E (EasyTier gateway: token injection, same-origin gate, fail-closed
#     allowlist, TLS, caps).  The live Windows-host pair runs only when
#     WIN_TOKEN_FILE names a token file; otherwise it is reported as SKIP.
run_match "GATEWAY-E2E" "^GATEWAY-E2E: [0-9]+/[0-9]+( \(SKIP [0-9]+\))?$" bash "${GW_SH}" || true

# 11) CLIPPUSH-E2E (the host pushes clipboard changes to the viewer over the data
#     channel: inline or fetch:true, clipboard-rich for non-text, nothing for a
#     cleared clipboard, never an echo of what the viewer itself sent)
run_one "CLIPPUSH-E2E" bash "${CLIPPUSH_SH}" || true

# Summary line: every count comes from that item's real last line
# (a failed item shows its real score, never a perfect one).
echo "ALL: ${pass_items}/${total_items} (MEDIA $(score_of "${LASTLINE[MEDIA-E2E]:-}"), AUDIO $(score_of "${LASTLINE[AUDIO-E2E]:-}"), HOST $(score_of "${LASTLINE[HOST-E2E]:-}"), DC $(score_of "${LASTLINE[DC-E2E]:-}"), BROWSER $(score_of "${LASTLINE[BROWSER-E2E]:-}"), CLIP $(score_of "${LASTLINE[CLIP-E2E]:-}"), IME $(score_of "${LASTLINE[IME-E2E]:-}"), ACL $(score_of "${LASTLINE[ACL-E2E]:-}"), RECONNECT $(score_of "${LASTLINE[RECONNECT-E2E]:-}"), GATEWAY $(score_of "${LASTLINE[GATEWAY-E2E]:-}"), CLIPPUSH $(score_of "${LASTLINE[CLIPPUSH-E2E]:-}"))"
if [ "${pass_items}" -ne "${total_items}" ]; then
  exit 1
fi
exit 0
