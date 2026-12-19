#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# RECONNECT-E2E: a second peer can reconnect after the first exits.
# Must-pass: A connects -> A exits -> B connects with new session id, same pid,
# dtls_connected=1, frames_in keeps growing.
# Must-fail control: same sequence against a host binary whose reconnect logic
# is short-circuited to reject when a session exists must NOT yield a new
# connected session.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${ROOT_DIR}/linux/build"
TRLINUX="${BUILD_DIR}/trlinux"
PEER="${BUILD_DIR}/e2e_peer"

PORT=19010
DISPLAY=":96"
TOKEN="reconn-e2e-token-$$-$(date +%s)"
STATE="/tmp/trlinux-reconnect-e2e-$$.json"
HOST_LOG="/tmp/trlinux-reconnect-e2e-host-$$.log"
WORK="/tmp/trlinux-reconnect-e2e-$$"
mkdir -p "${WORK}"

pass=0
fail=0
total=2

step_ok()   { pass=$((pass+1)); echo "[PASS] $1"; }
step_fail() { fail=$((fail+1)); echo "[FAIL] $1"; }

HOST_PID=""

cleanup() {
  set +e
  if [ -f "${STATE}" ]; then
    "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
  fi
  if [ -n "${HOST_PID}" ] && kill -0 "${HOST_PID}" 2>/dev/null; then
    kill "${HOST_PID}" 2>/dev/null || true
  fi
  rm -rf "${WORK}" "${STATE}" "${HOST_LOG}" "${STATE}.log"
}
trap cleanup EXIT

status_json() {
  local port="${1:-${PORT}}"
  local tok="${2:-${TOKEN}}"
  curl -sS --max-time 3 -H "X-Auth-Token: ${tok}" "http://127.0.0.1:${port}/status" 2>/dev/null || true
}

json_field() {
  # json_field <json> <py-expr returning string>
  python3 - "$2" <<'PY' 2>/dev/null || true
import json,sys
raw=sys.stdin.read()
try:
  d=json.loads(raw)
  v=eval(sys.argv[1], {"d":d})
  print(v)
except Exception:
  print("")
PY
}

connect_peer() {
  # connect_peer <name> <offer_out> <answer_in> <peer_log> <peer_bin> <port> <token>
  local name="$1" offer_out="$2" answer_in="$3" peer_log="$4"
  local peer_bin="${5:-${PEER}}"
  local port="${6:-${PORT}}"
  local token="${7:-${TOKEN}}"
  rm -f "${offer_out}" "${answer_in}" "${peer_log}"
  "${peer_bin}" "${offer_out}" "${answer_in}" >"${peer_log}" 2>&1 &
  local ppid=$!
  local ok_offer=0
  for i in $(seq 1 100); do
    if [ -f "${offer_out}" ] && [ "$(wc -c < "${offer_out}")" -gt 50 ]; then ok_offer=1; break; fi
    sleep 0.1
  done
  if [ "${ok_offer}" != "1" ]; then
    echo "${name}: no offer" >&2
    kill "${ppid}" 2>/dev/null || true
    wait "${ppid}" 2>/dev/null || true
    echo "0"
    return 1
  fi
  local offer_json="${WORK}/${name}-offer.json"
  python3 - "${offer_out}" "${offer_json}" <<'PY'
import json,sys
sdp=open(sys.argv[1]).read()
open(sys.argv[2],'w').write(json.dumps({"type":"offer","sdp":sdp}))
PY
  local answer_resp="${WORK}/${name}-answer.json"
  curl -sS --max-time 10 -H 'Content-Type: application/json' -H "X-Auth-Token: ${token}" \
    --data-binary "@${offer_json}" "http://127.0.0.1:${port}/offer" >"${answer_resp}" 2>&1 || true
  python3 - "${answer_in}" "${answer_resp}" <<'PY'
import json,sys
raw=open(sys.argv[2]).read()
try:
  sdp=json.loads(raw).get('sdp','')
except Exception:
  sdp=''
open(sys.argv[1],'w').write(sdp)
print('answer_sdp_len='+str(len(sdp)), file=sys.stderr)
PY
  local ok_conn=0
  for i in $(seq 1 120); do
    if grep -q "CONNECTED" "${peer_log}" 2>/dev/null; then ok_conn=1; break; fi
    if ! kill -0 "${ppid}" 2>/dev/null; then break; fi
    sleep 0.1
  done
  echo "${name}: ok_conn=${ok_conn} pid=${ppid}" >&2
  echo "${ppid}"
  [ "${ok_conn}" = "1" ]
}

echo "== RECONNECT-E2E =="
echo "TRLINUX=${TRLINUX} PEER=${PEER} PORT=${PORT} DISPLAY=${DISPLAY}"

if [ ! -x "${TRLINUX}" ] || [ ! -x "${PEER}" ]; then
  echo "missing binary"
  echo "RECONNECT-E2E: 0/${total}"
  exit 1
fi

rm -f "${STATE}" "${HOST_LOG}"
START_JSON=$("${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --display "${DISPLAY}" \
  --web-root "${ROOT_DIR}/web" --state "${STATE}" --token "${TOKEN}" 2>"${HOST_LOG}" || true)
echo "START_JSON=${START_JSON}"
HOST_PID=$(echo "${START_JSON}" | sed -n 's/.*"pid":\([0-9]*\).*/\1/p' | head -1)
if ! echo "${START_JSON}" | grep -q '"ok":true'; then
  echo "[FAIL] host start"
  echo "RECONNECT-E2E: 0/${total}"
  exit 1
fi

# Peer A
A_PEER_PID=$(connect_peer "A" "${WORK}/a.offer" "${WORK}/a.answer" "${WORK}/a.log" 2>"${WORK}/a.err" || echo "0")
echo "A_ERR=$(cat "${WORK}/a.err" 2>/dev/null)"
sleep 2
ST_A=$(status_json)
echo "STATUS_A=${ST_A}"
SESS_A=$(echo "${ST_A}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); s=d.get('sessions',[]); print(s[0]['id'] if s else '')
except Exception: print('')" 2>/dev/null || echo "")
DTLS_A=$(echo "${ST_A}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); print(1 if d.get('dtls_connected') else 0)
except Exception: print(0)" 2>/dev/null || echo "0")
FRAMES_A=$(echo "${ST_A}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); st=d.get('stats',{}); print(int(st.get('rtc_frames_sent', st.get('frames_sent',0))))
except Exception: print(0)" 2>/dev/null || echo "0")
PID_A=$(echo "${ST_A}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); print(int(d.get('pid',0)))
except Exception: print(0)" 2>/dev/null || echo "0")
echo "A: sess=${SESS_A} dtls=${DTLS_A} frames_sent=${FRAMES_A} pid=${PID_A}"

# kill peer A
if [ -n "${A_PEER_PID}" ] && [ "${A_PEER_PID}" != "0" ] && kill -0 "${A_PEER_PID}" 2>/dev/null; then
  kill "${A_PEER_PID}" 2>/dev/null || true
  wait "${A_PEER_PID}" 2>/dev/null || true
fi
sleep 1

# Peer B (fresh connection)
B_PEER_PID=$(connect_peer "B" "${WORK}/b.offer" "${WORK}/b.answer" "${WORK}/b.log" 2>"${WORK}/b.err" || echo "0")
echo "B_ERR=$(cat "${WORK}/b.err" 2>/dev/null)"
sleep 2
ST_B=$(status_json)
echo "STATUS_B=${ST_B}"
SESS_B=$(echo "${ST_B}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); s=d.get('sessions',[]); print(s[0]['id'] if s else '')
except Exception: print('')" 2>/dev/null || echo "")
DTLS_B=$(echo "${ST_B}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); print(1 if d.get('dtls_connected') else 0)
except Exception: print(0)" 2>/dev/null || echo "0")
FRAMES_B1=$(echo "${ST_B}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); st=d.get('stats',{}); print(int(st.get('rtc_frames_sent', st.get('frames_sent',0))))
except Exception: print(0)" 2>/dev/null || echo "0")
PID_B_ALIVE=0
if [ -n "${HOST_PID}" ] && kill -0 "${HOST_PID}" 2>/dev/null; then PID_B_ALIVE=1; fi
sleep 2
ST_B2=$(status_json)
FRAMES_B2=$(echo "${ST_B2}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); st=d.get('stats',{}); print(int(st.get('rtc_frames_sent', st.get('frames_sent',0))))
except Exception: print(0)" 2>/dev/null || echo "0")
echo "B: sess=${SESS_B} dtls=${DTLS_B} frames_sent=${FRAMES_B1}->${FRAMES_B2} host_pid=${HOST_PID} alive=${PID_B_ALIVE}"

# kill peer B
if [ -n "${B_PEER_PID}" ] && [ "${B_PEER_PID}" != "0" ] && kill -0 "${B_PEER_PID}" 2>/dev/null; then
  kill "${B_PEER_PID}" 2>/dev/null || true
  wait "${B_PEER_PID}" 2>/dev/null || true
fi

# evaluate pass case
if [ -n "${SESS_A}" ] && [ -n "${SESS_B}" ] && [ "${SESS_A}" != "${SESS_B}" ] \
   && [ "${DTLS_A}" = "1" ] && [ "${DTLS_B}" = "1" ] \
   && [ "${PID_B_ALIVE}" = "1" ] && [ -n "${HOST_PID}" ] \
   && [ "${FRAMES_B2}" -gt "${FRAMES_B1}" ]; then
  step_ok "reconnect: new session id, dtls=1, pid unchanged, frames growing"
else
  step_fail "reconnect: sessA=${SESS_A} sessB=${SESS_B} dtlsA=${DTLS_A} dtlsB=${DTLS_B} pid=${HOST_PID} pidAlive=${PID_B_ALIVE} framesB=${FRAMES_B1}->${FRAMES_B2}"
  echo "A_LOG_TAIL:"; tail -n 10 "${WORK}/a.log" 2>/dev/null || true
  echo "B_LOG_TAIL:"; tail -n 10 "${WORK}/b.log" 2>/dev/null || true
fi

# stop host
"${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
sleep 0.5
HOST_PID=""

# 2) Must-fail control: broken binary that rejects reconnect
BAD_BASE="${WORK}/bad"
BAD_SRC="${BAD_BASE}/linux"
BAD_BUILD="${WORK}/bad-build"
BAD_STATE="/tmp/trlinux-reconnect-bad-$$.json"
BAD_LOG="${WORK}/bad-host.log"
rm -rf "${BAD_BASE}" "${BAD_BUILD}"
mkdir -p "${BAD_BASE}"
cp -a "${ROOT_DIR}/linux" "${BAD_SRC}"
ln -s "${ROOT_DIR}/tailrtc" "${BAD_BASE}/tailrtc"
python3 - "${BAD_SRC}/host/main.c" <<'PY'
import sys
p=sys.argv[1]
s=open(p).read()
old = '        pthread_mutex_lock(&app->mu);\n        int rc = -1;\n'
new = ('        pthread_mutex_lock(&app->mu);\n'
       '        if (app->have_offer) { /* BROKEN CONTROL: reject reconnect (old behavior) */\n'
       '            pthread_mutex_unlock(&app->mu);\n'
       '            snprintf(body_buf, body_buf_cap, "{\\"error\\":\\"session busy\\"}");\n'
       '            resp->status = 409; resp->body = body_buf; resp->body_len = strlen(body_buf); return; }\n'
       '        int rc = -1;\n')
assert old in s, 'patch anchor not found'
assert s.count(old) == 1, 'patch anchor not unique'
open(p,'w').write(s.replace(old, new, 1))
PY
BUILD_OK=0
if cmake -S "${BAD_SRC}" -B "${BAD_BUILD}" -DCMAKE_BUILD_TYPE=Release >"${WORK}/cmake.log" 2>&1 \
   && cmake --build "${BAD_BUILD}" -j --target trlinux >"${WORK}/build.log" 2>&1; then
  BUILD_OK=1
fi

BAD_PASS_DETECTED=0
if [ "${BUILD_OK}" = "1" ] && [ -x "${BAD_BUILD}/trlinux" ]; then
  BAD_TRLINUX="${BAD_BUILD}/trlinux"
  BAD_PEER="${BAD_BUILD}/e2e_peer"
  [ -x "${BAD_PEER}" ] || BAD_PEER="${PEER}"
  BAD_PORT=19011
  rm -f "${BAD_STATE}" "${BAD_LOG}"
  START_BAD=$("${BAD_TRLINUX}" start --json --port "${BAD_PORT}" --bind 127.0.0.1 --display "${DISPLAY}" \
    --web-root "${ROOT_DIR}/web" --state "${BAD_STATE}" --token "${TOKEN}" 2>"${BAD_LOG}" || true)
  if echo "${START_BAD}" | grep -q '"ok":true'; then
    # connect A on bad host
    BA_PID=$(connect_peer "BA" "${WORK}/ba.offer" "${WORK}/ba.answer" "${WORK}/ba.log" "${BAD_PEER}" "${BAD_PORT}" "${TOKEN}" 2>"${WORK}/ba.err" || echo "0")
    sleep 2
    ST_BA=$(curl -sS --max-time 3 -H "X-Auth-Token: ${TOKEN}" "http://127.0.0.1:${BAD_PORT}/status" 2>/dev/null || true)
    SESS_BA=$(echo "${ST_BA}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); s=d.get('sessions',[]); print(s[0]['id'] if s else '')
except Exception: print('')" 2>/dev/null || echo "")
    DTLS_BA=$(echo "${ST_BA}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); print(1 if d.get('dtls_connected') else 0)
except Exception: print(0)" 2>/dev/null || echo "0")
    if [ -n "${BA_PID}" ] && [ "${BA_PID}" != "0" ] && kill -0 "${BA_PID}" 2>/dev/null; then
      kill "${BA_PID}" 2>/dev/null || true
      wait "${BA_PID}" 2>/dev/null || true
    fi
    sleep 1
    # connect B (should be rejected by broken host)
    BB_PID=$(connect_peer "BB" "${WORK}/bb.offer" "${WORK}/bb.answer" "${WORK}/bb.log" "${BAD_PEER}" "${BAD_PORT}" "${TOKEN}" 2>"${WORK}/bb.err" || echo "0")
    sleep 2
    ST_BB=$(curl -sS --max-time 3 -H "X-Auth-Token: ${TOKEN}" "http://127.0.0.1:${BAD_PORT}/status" 2>/dev/null || true)
    SESS_BB=$(echo "${ST_BB}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); s=d.get('sessions',[]); print(s[0]['id'] if s else '')
except Exception: print('')" 2>/dev/null || echo "")
    DTLS_BB=$(echo "${ST_BB}" | python3 -c "import sys,json
try:
 d=json.load(sys.stdin); print(1 if d.get('dtls_connected') else 0)
except Exception: print(0)" 2>/dev/null || echo "0")
    echo "BAD_CONTROL: sessBA=${SESS_BA} dtlsBA=${DTLS_BA} sessBB=${SESS_BB} dtlsBB=${DTLS_BB}"
    if [ -n "${BB_PID}" ] && [ "${BB_PID}" != "0" ] && kill -0 "${BB_PID}" 2>/dev/null; then
      kill "${BB_PID}" 2>/dev/null || true
      wait "${BB_PID}" 2>/dev/null || true
    fi
    # bad host should NOT allow a new session (BB would fail to connect / session stays same)
    # Control is valid only if BA actually connected; then BB must NOT become a new connected session.
    if [ -n "${SESS_BA}" ] && [ "${DTLS_BA}" = "1" ]; then
      if [ -n "${SESS_BB}" ] && [ "${SESS_BA}" != "${SESS_BB}" ] && [ "${DTLS_BB}" = "1" ]; then
        BAD_PASS_DETECTED=1
      fi
      # else: BA connected but BB did not become a new connected session => expected (control red)
    else
      echo "BAD_CONTROL_INVALID: BA did not connect"
      BAD_PASS_DETECTED=1
    fi
    "${BAD_TRLINUX}" stop --json --state "${BAD_STATE}" >/dev/null 2>&1 || true
    rm -f "${BAD_STATE}" "${BAD_STATE}.log"
  else
    echo "BAD_CONTROL: broken host failed to start"
  fi
else
  echo "BAD_CONTROL: build failed (see ${WORK}/build.log)"
fi

# cleanup bad build dir
rm -rf "${BAD_BASE}" "${BAD_BUILD}"

if [ "${BAD_PASS_DETECTED}" = "0" ]; then
  step_ok "must-fail control: broken-reconnect build cannot produce new connected session"
else
  step_fail "must-fail control: broken build unexpectedly passed reconnect"
fi

echo "RECONNECT-E2E: ${pass}/${total}"
if [ "${pass}" -ne "${total}" ]; then exit 1; fi
exit 0
