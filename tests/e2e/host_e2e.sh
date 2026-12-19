#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${ROOT_DIR}/linux/build"
TRLINUX="${BUILD_DIR}/trlinux"
PEER="${BUILD_DIR}/e2e_peer"

PORT=18999
DISPLAY=":94"
TOKEN="hoste2e-token-$(date +%s)-$$"
STATE="/tmp/trlinux-host-e2e-$$.json"
OFFER_OUT="/tmp/trlinux-host-e2e-offer-$$.sdp"
ANSWER_IN="/tmp/trlinux-host-e2e-answer-$$.sdp"
PEER_LOG="/tmp/trlinux-host-e2e-peer-$$.log"
HOST_LOG="/tmp/trlinux-host-e2e-host-$$.log"

pass=0
fail=0
total=8

cleanup() {
  set +e
  if [ -n "${HOST_PID:-}" ] && kill -0 "${HOST_PID}" 2>/dev/null; then
    "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || kill "${HOST_PID}" 2>/dev/null || true
  fi
  # if state exists, try stop by state
  if [ -f "${STATE}" ]; then
    "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
  fi
  # cleanup Xvfb on :94 only if we started it? stop command handles its own; also kill leftover peer
  if [ -n "${PEER_PID:-}" ] && kill -0 "${PEER_PID}" 2>/dev/null; then
    kill "${PEER_PID}" 2>/dev/null || true
    wait "${PEER_PID}" 2>/dev/null || true
  fi
  rm -f "${OFFER_OUT}" "${ANSWER_IN}" "${PEER_LOG}" "${HOST_LOG}"
  if [ -n "${SESS_STATE:-}" ]; then
    "${TRLINUX}" stop --json --state "${SESS_STATE}" >/dev/null 2>&1 || true
    rm -f "${SESS_STATE}" "${SESS_STATE}.log" "${SESS_LOG:-}" "${SESS_SCRIPT:-}"
  fi
}
trap cleanup EXIT

step_ok() { pass=$((pass+1)); echo "[PASS] $1"; }
step_fail() { fail=$((fail+1)); echo "[FAIL] $1"; }

echo "== HOST-E2E =="
echo "TRLINUX=${TRLINUX}"
echo "PEER=${PEER}"
echo "PORT=${PORT} DISPLAY=${DISPLAY}"

if [ ! -x "${TRLINUX}" ]; then echo "missing trlinux binary"; echo "HOST-E2E: 0/${total}"; exit 1; fi
if [ ! -x "${PEER}" ]; then echo "missing e2e_peer binary"; echo "HOST-E2E: 0/${total}"; exit 1; fi

# 1) start host
rm -f "${STATE}" "${OFFER_OUT}" "${ANSWER_IN}"
START_JSON=$("${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --display "${DISPLAY}" \
  --web-root "${ROOT_DIR}/web" --state "${STATE}" --token "${TOKEN}" 2>"${HOST_LOG}" || true)
echo "START_JSON=${START_JSON}"
# extract pid
HOST_PID=$(echo "${START_JSON}" | sed -n 's/.*"pid":\([0-9]*\).*/\1/p' | head -1)
if echo "${START_JSON}" | grep -q '"ok":true' && echo "${START_JSON}" | grep -q '"running":true'; then
  echo "[INFO] start host ok (prereq)"
else
  echo "[FAIL] start host"
  echo "HOST_LOG_TAIL:"; tail -n 40 "${HOST_LOG}" || true
  echo "HOST-E2E: ${pass}/${total}"
  exit 1
fi

# 2) GET /status (token required in token mode; use cookie)
STATUS=$(curl -sS --max-time 5 -H "X-Auth-Token: ${TOKEN}" "http://127.0.0.1:${PORT}/status" || true)
echo "STATUS=${STATUS}"
if echo "${STATUS}" | grep -q '"ok":true' && echo "${STATUS}" | grep -q '"running":true'; then
  # also check audio fields present and honest (no audio negotiated => not started)
  if echo "${STATUS}" | grep -q '"audio_started":false'; then
    step_ok "GET /status (audio_started=false before negotiation)"
  else
    step_fail "GET /status (audio_started not false)"
  fi
else
  step_fail "GET /status"
fi

# 3) GET / returns index
INDEX_CODE=$(curl -sS --max-time 5 -o /tmp/trlinux-host-e2e-index-$$.html -w '%{http_code}' "http://127.0.0.1:${PORT}/" || true)
INDEX_BYTES=$(wc -c < /tmp/trlinux-host-e2e-index-$$.html 2>/dev/null || echo 0)
echo "INDEX_HTTP=${INDEX_CODE} INDEX_BYTES=${INDEX_BYTES}"
if [ "${INDEX_CODE}" = "200" ] && [ "${INDEX_BYTES}" -gt 1000 ]; then
  step_ok "GET / index.html"
else
  step_fail "GET / index.html"
fi
rm -f /tmp/trlinux-host-e2e-index-$$.html

# 4) POST /offer without token -> 401
NOAUTH_CODE=$(curl -sS --max-time 5 -o /tmp/trlinux-host-e2e-noauth-$$.json -w '%{http_code}' \
  -H 'Content-Type: application/json' \
  -d '{"type":"offer","sdp":"v=0\r\n"}' \
  "http://127.0.0.1:${PORT}/offer" || true)
NOAUTH_BODY=$(cat /tmp/trlinux-host-e2e-noauth-$$.json 2>/dev/null || true)
echo "NOAUTH_HTTP=${NOAUTH_CODE} BODY=${NOAUTH_BODY}"
if [ "${NOAUTH_CODE}" = "401" ]; then
  step_ok "POST /offer without token -> 401"
else
  step_fail "POST /offer without token -> 401"
fi
rm -f /tmp/trlinux-host-e2e-noauth-$$.json

# 5) real peer handshake (offer/answer) + frames_sent>0
rm -f "${OFFER_OUT}" "${ANSWER_IN}"
"${PEER}" "${OFFER_OUT}" "${ANSWER_IN}" >"${PEER_LOG}" 2>&1 &
PEER_PID=$!

# wait for offer
ok_offer=0
for i in $(seq 1 100); do
  if [ -f "${OFFER_OUT}" ] && [ "$(wc -c < "${OFFER_OUT}")" -gt 50 ]; then ok_offer=1; break; fi
  sleep 0.1
done
if [ "${ok_offer}" != "1" ]; then
  echo "peer did not produce offer"
  echo "PEER_LOG:"; tail -n 40 "${PEER_LOG}" || true
  step_fail "real peer handshake"
  step_fail "frames_sent>0 after handshake"
else
  # post offer
  OFFER_JSON=$(python3 - <<'PY' "${OFFER_OUT}"
import json,sys
sdp=open(sys.argv[1]).read()
print(json.dumps({"type":"offer","sdp":sdp}))
PY
)
  ANSWER_JSON=$(curl -sS --max-time 10 -H 'Content-Type: application/json' -H "X-Auth-Token: ${TOKEN}" \
    -d "${OFFER_JSON}" "http://127.0.0.1:${PORT}/offer" || true)
  echo "ANSWER_LEN=$(echo "${ANSWER_JSON}" | wc -c)"
  # extract sdp from answer JSON
  python3 - <<'PY' "${ANSWER_IN}" "${ANSWER_JSON}"
import json,sys
path=sys.argv[1]
raw=sys.argv[2]
try:
    obj=json.loads(raw)
    sdp=obj.get('sdp','')
except Exception:
    sdp=''
open(path,'w').write(sdp)
print('answer_sdp_len='+str(len(sdp)))
PY

  # wait for peer CONNECTED
  ok_conn=0
  for i in $(seq 1 100); do
    if grep -q "CONNECTED" "${PEER_LOG}" 2>/dev/null; then ok_conn=1; break; fi
    # if peer exited early, break
    if ! kill -0 "${PEER_PID}" 2>/dev/null; then break; fi
    sleep 0.1
  done
  echo "PEER_TAIL:"; tail -n 5 "${PEER_LOG}" || true
  if [ "${ok_conn}" = "1" ]; then
    step_ok "real peer handshake (offer/answer + DTLS CONNECTED)"
  else
    step_fail "real peer handshake (offer/answer + DTLS CONNECTED)"
    echo "PEER_LOG_FULL:"; tail -n 60 "${PEER_LOG}" || true
  fi

  # wait a bit for frames to flow (peer keeps alive 6s)
  sleep 3
  FRAMES_SENT=0
  STATUS2=""
  for i in $(seq 1 40); do
    STATUS2=$(curl -sS --max-time 5 -H "X-Auth-Token: ${TOKEN}" "http://127.0.0.1:${PORT}/status" || true)
    FRAMES_SENT=$(echo "${STATUS2}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); st=d.get('stats',{}); print(int(st.get('rtc_frames_sent', st.get('frames_sent',0))))
except Exception:
 print(0)" 2>/dev/null || echo 0)
    if [ "${FRAMES_SENT}" -gt 0 ] 2>/dev/null; then break; fi
    sleep 0.25
  done
  echo "STATUS2=${STATUS2}"
  echo "frames_sent=${FRAMES_SENT}"
  if [ "${FRAMES_SENT}" -gt 0 ] 2>/dev/null; then
    step_ok "frames_sent>0 after handshake (${FRAMES_SENT})"
  else
    step_fail "frames_sent>0 after handshake (${FRAMES_SENT})"
  fi
fi

# wait for peer to exit (it exits after ~6s)
if [ -n "${PEER_PID:-}" ]; then
  wait "${PEER_PID}" 2>/dev/null || true
fi

# 6) stop + no residue
STOP_JSON=$("${TRLINUX}" stop --json --state "${STATE}" 2>/dev/null || true)
echo "STOP_JSON=${STOP_JSON}"
sleep 1
RESIDUE=0
if [ -n "${HOST_PID:-}" ] && kill -0 "${HOST_PID}" 2>/dev/null; then RESIDUE=1; echo "residue: host pid alive"; fi
if pgrep -af "Xvfb ${DISPLAY}" >/dev/null 2>&1; then RESIDUE=1; echo "residue: Xvfb ${DISPLAY} alive"; fi
if [ -f "${STATE}" ]; then RESIDUE=1; echo "residue: state file exists"; fi
if echo "${STOP_JSON}" | grep -q '"ok":true' && [ "${RESIDUE}" = "0" ]; then
  step_ok "stop + no residue"
else
  # be explicit: maybe stop said ok but residue checks?
  if [ "${RESIDUE}" != "0" ]; then
    step_fail "stop + no residue"
  else
    step_fail "stop + no residue (stop not ok)"
  fi
fi

# 7) T8: --session starts window manager + terminal on the display
SESS_PORT=19030
SESS_DISPLAY=":106"
SESS_STATE="/tmp/trlinux-host-e2e-sess-$$.json"
SESS_LOG="/tmp/trlinux-host-e2e-sess-$$.log"
SESS_SCRIPT="${WORK:-/tmp}/trlinux-host-e2e-session-$$.sh"
SESS_SKIP=0
mkdir -p "${WORK:-/tmp}"
cat > "${SESS_SCRIPT}" <<'SH'
#!/bin/sh
openbox &
sleep 1
xterm -geometry 80x24+10+10 &
wait
SH
chmod +x "${SESS_SCRIPT}"
if ! command -v openbox >/dev/null 2>&1 || ! command -v xterm >/dev/null 2>&1 || ! command -v xprop >/dev/null 2>&1; then
  echo "SKIP: 7) --session test (missing openbox/xterm/xprop)"
  echo "SKIP: 8) --session stop cleanup"
  SESS_SKIP=2
else
  START_SESS=$("${TRLINUX}" start --json --port "${SESS_PORT}" --bind 127.0.0.1 --display "${SESS_DISPLAY}" \
    --web-root "${ROOT_DIR}/web" --state "${SESS_STATE}" --token "sess-tok-$$" --session "${SESS_SCRIPT}" 2>"${SESS_LOG}" || true)
  echo "START_SESS=${START_SESS}"
  ok_sess=0
  for i in $(seq 1 40); do
    WM_CHECK=$(DISPLAY="${SESS_DISPLAY}" xprop -root _NET_SUPPORTING_WM_CHECK 2>/dev/null || true)
    TERM_WIN=$(DISPLAY="${SESS_DISPLAY}" xprop -root _NET_CLIENT_LIST 2>/dev/null || true)
    if echo "${WM_CHECK}" | grep -Eq "window id # 0x[0-9a-f]+" && echo "${TERM_WIN}" | grep -Eq "window id # 0x[0-9a-f]+"; then ok_sess=1; break; fi
    sleep 0.25
  done
  echo "WM_CHECK=${WM_CHECK}"
  echo "TERM_WIN=${TERM_WIN}"
  if [ "${ok_sess}" = "1" ]; then
    step_ok "7) --session starts window manager and terminal on display"
  else
    step_fail "7) --session starts window manager and terminal on display"
    echo "SESS_LOG_TAIL:"; tail -n 40 "${SESS_LOG}" || true
  fi

  # 8) stop cleans session processes
  "${TRLINUX}" stop --json --state "${SESS_STATE}" >/dev/null 2>&1 || true
  sleep 1
  SRES=0
  if pgrep -af "Xvfb ${SESS_DISPLAY}" >/dev/null 2>&1; then SRES=1; echo "residue: Xvfb ${SESS_DISPLAY}"; fi
  for p in $(pgrep -f "openbox" 2>/dev/null); do
    if tr '\0' ' ' < "/proc/$p/environ" 2>/dev/null | grep -q "DISPLAY=${SESS_DISPLAY}"; then SRES=1; echo "residue: openbox pid=$p on ${SESS_DISPLAY}"; fi
  done
  for p in $(pgrep -f "xterm" 2>/dev/null); do
    if tr '\0' ' ' < "/proc/$p/environ" 2>/dev/null | grep -q "DISPLAY=${SESS_DISPLAY}"; then SRES=1; echo "residue: xterm pid=$p on ${SESS_DISPLAY}"; fi
  done
  if [ -f "${SESS_STATE}" ]; then SRES=1; echo "residue: session state exists"; fi
  if [ "${SRES}" = "0" ]; then
    step_ok "8) --session stop cleans Xvfb/openbox/terminal for display"
  else
    step_fail "8) --session stop cleans Xvfb/openbox/terminal for display"
  fi
  rm -f "${SESS_STATE}" "${SESS_STATE}.log" "${SESS_LOG}" "${SESS_SCRIPT}"
fi

echo "HOST-E2E: ${pass}/${total} (skip=${SESS_SKIP})"
if [ "$((pass + SESS_SKIP))" -ne "${total}" ]; then exit 1; fi
exit 0
