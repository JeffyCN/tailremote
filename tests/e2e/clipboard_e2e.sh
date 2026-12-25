#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# CLIP-E2E: X11 clipboard sync end-to-end test for the Linux host.
# Headless and re-runnable: starts the host on a free port / display :90,
# exercises viewer->desktop (POST + X read) and desktop->viewer
# (X own + GET), UTF-8 round-trips, auth, and clean shutdown.
# All non-ASCII literals live inside python3 blocks as \uXXXX escapes.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${ROOT_DIR}/linux/build"
TRLINUX="${BUILD_DIR}/trlinux"
PROBE_SRC="${SCRIPT_DIR}/xsel_probe.c"
PROBE="${BUILD_DIR}/xsel_probe"

DISPLAY_NUM=":90"
export DISPLAY="${DISPLAY_NUM}"   # the Xlib probe inherits the test display
TOKEN="clip-e2e-token"
# pick a truly free port at runtime (bind port 0), so the test can never
# collide with a fixed port another test (e.g. BROWSER-E2E) or a co-tenant
# host is already holding; the /api/clipboard shape check below still
# proves every connection landed on OUR host
PORT=$(python3 -c '
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
')
STATE="/tmp/trlinux-clip-e2e-$$.json"
HOST_LOG="${STATE}.log"
WORK="/tmp/clip-e2e-$$"
mkdir -p "${WORK}"

pass=0
fail=0
total=5

X90_EXISTED=no
[ -e "/tmp/.X11-unix/X90" ] && X90_EXISTED=yes

cleanup() {
  set +e
  if [ -f "${STATE}" ]; then
    "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
  fi
  if [ -n "${PROBE_PID:-}" ] && kill -0 "${PROBE_PID}" 2>/dev/null; then
    kill "${PROBE_PID}" 2>/dev/null || true
    wait "${PROBE_PID}" 2>/dev/null || true
  fi
  rm -rf "${WORK}"
  rm -f "${STATE}" "${HOST_LOG}"
}
trap cleanup EXIT

step_ok() { pass=$((pass+1)); echo "[PASS] $1"; }
step_fail() { fail=$((fail+1)); echo "[FAIL] $1"; }

echo "== CLIP-E2E =="
echo "TRLINUX=${TRLINUX} PORT=${PORT} DISPLAY=${DISPLAY_NUM}"

if [ ! -x "${TRLINUX}" ]; then echo "missing trlinux binary"; echo "CLIP-E2E: 0/${total}"; exit 1; fi

# compile the Xlib probe
if ! cc -O2 -Wall -o "${PROBE}" "${PROBE_SRC}" -lX11 2>"${WORK}/probe_cc.log"; then
  cat "${WORK}/probe_cc.log"
  echo "probe compile failed"; echo "CLIP-E2E: 0/${total}"; exit 1
fi

# be re-runnable: stop hosts from earlier interrupted runs (our own state files)
for f in /tmp/trlinux-clip-e2e-*.json; do
  [ -f "$f" ] && "${TRLINUX}" stop --json --state "$f" >/dev/null 2>&1 || true
done

# ---------- prereq: start host ----------
START_JSON=$("${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 \
  --display "${DISPLAY_NUM}" --web-root "${ROOT_DIR}/web" --state "${STATE}" \
  --token "${TOKEN}" 2>"${HOST_LOG}" || true)
echo "START_JSON=${START_JSON}"
if ! echo "${START_JSON}" | grep -q '"ok":true'; then
  tail -20 "${HOST_LOG}"
  echo "host start failed"; echo "CLIP-E2E: 0/${total}"; exit 1
fi
XAUTH=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("xauthority",""))' "${STATE}" 2>/dev/null || true)
[ -n "${XAUTH}" ] && export XAUTHORITY="${XAUTH}"

STATUS=""
for i in $(seq 1 50); do
  STATUS=$(curl -s --max-time 1 "http://127.0.0.1:${PORT}/status" || true)
  [ -n "${STATUS}" ] && break
  sleep 0.2
done
if [ -z "${STATUS}" ]; then
  echo "host /status unreachable"; tail -20 "${HOST_LOG}"
  echo "CLIP-E2E: 0/${total}"; exit 1
fi
# exclusivity: every connection must land on OUR host (its /api/clipboard shape)
for i in 1 2 3; do
  curl -s --max-time 5 -H "X-Auth-Token: ${TOKEN}" \
    "http://127.0.0.1:${PORT}/api/clipboard" | grep -q '"version":' || {
    echo "port ${PORT} shared with a foreign host (missing version field)"
    echo "CLIP-E2E: 0/${total}"; exit 1
  }
done

clipboard_get() { # -> GET /api/clipboard body on stdout
  curl -s --max-time 5 -H "X-Auth-Token: ${TOKEN}" "http://127.0.0.1:${PORT}/api/clipboard"
}
clipboard_post() { # $1 = payload file -> http code on stdout
  curl -s --max-time 5 -o "${WORK}/post_resp.json" -w '%{http_code}' \
    -H "X-Auth-Token: ${TOKEN}" -H "Content-Type: application/json" \
    --data-binary @"$1" "http://127.0.0.1:${PORT}/api/clipboard"
}
# byte-compare GET body field "text" against the expected file
get_text_equals() { # $1 = expected file, $2 = GET body file -> 0/1
  python3 - "$1" "$2" <<'PYEOF'
import sys, json
exp = open(sys.argv[1], 'rb').read()
body = json.load(open(sys.argv[2]))
sys.exit(0 if body.get('text', '').encode('utf-8') == exp else 1)
PYEOF
}
probe_poll_read() { # $1 = expected file, $2 = tries; -> 0 on byte-equal
  for i in $(seq 1 "$2"); do
    "${PROBE}" read > "${WORK}/probe_out.bin" 2>/dev/null || true
    if cmp -s "$1" "${WORK}/probe_out.bin"; then return 0; fi
    sleep 0.3
  done
  return 1
}
stop_probe() {
  if [ -n "${PROBE_PID:-}" ] && kill -0 "${PROBE_PID}" 2>/dev/null; then
    kill "${PROBE_PID}" 2>/dev/null || true
    wait "${PROBE_PID}" 2>/dev/null || true
  fi
  PROBE_PID=""
}

# ---------- step a: viewer copy -> desktop paste ----------
python3 -c 'import json;open("'"${WORK}"'/pa.json","w").write(json.dumps({"text":"\u4f60\u597d clipboard"},ensure_ascii=True))'
python3 -c 'open("'"${WORK}"'/exp_a.bin","wb").write("\u4f60\u597d clipboard".encode("utf-8"))'
CODE=$(clipboard_post "${WORK}/pa.json")
A_READ=FAIL
if [ "${CODE}" = "200" ] && probe_poll_read "${WORK}/exp_a.bin" 10; then A_READ=OK; fi
if [ "${A_READ}" = "OK" ]; then
  step_ok "a) POST text -> X CLIPBOARD read-back (http=${CODE}, probe read byte-equal)"
else
  step_fail "a) POST text -> X CLIPBOARD read-back (http=${CODE}, read=${A_READ})"
fi

# ---------- step b: desktop copy -> viewer GET ----------
clipboard_get > "${WORK}/b_before.json"
VB1=$(jq -r '.version' "${WORK}/b_before.json" 2>/dev/null)
CN_B=$(python3 -c 'print("\u4ece\u684c\u9762\u590d\u5236")')
EXP_B="from-desktop-${CN_B}"
printf '%s' "${EXP_B}" > "${WORK}/exp_b.bin"
"${PROBE}" own "${EXP_B}" 6 > /dev/null 2>&1 &
PROBE_PID=$!
B_VER=FAIL
B_TEXT=FAIL
for i in $(seq 1 40); do
  clipboard_get > "${WORK}/get_body.json"
  VER=$(jq -r '.version' "${WORK}/get_body.json" 2>/dev/null)
  if get_text_equals "${WORK}/exp_b.bin" "${WORK}/get_body.json"; then
    if [ -n "${VER}" ] && [ "${VER}" -gt "${VB1}" ] 2>/dev/null; then
      B_TEXT=OK; B_VER="OK(${VB1}->${VER})"
    fi
    break
  fi
  sleep 0.25
done
stop_probe
if [ "${B_TEXT}" = "OK" ]; then
  step_ok "b) X own -> GET /api/clipboard returns text + version bump (${B_VER})"
else
  step_fail "b) X own -> GET /api/clipboard (text=${B_TEXT}, ver=${B_VER})"
fi

# ---------- step c: UTF-8 + mixed newlines, both directions ----------
CN_TEXT=$(python3 -c 'print("\u4e2d\u6587A\nsecond\r\n\u672b\u884c")')
python3 -c 'import json;open("'"${WORK}"'/pc1.json","w").write(json.dumps({"text":"\u4e2d\u6587A\nsecond\r\n\u672b\u884c"},ensure_ascii=True))'
python3 -c 'open("'"${WORK}"'/exp_c.bin","wb").write("\u4e2d\u6587A\nsecond\r\n\u672b\u884c".encode("utf-8"))'
CODE=$(clipboard_post "${WORK}/pc1.json")
C_FWD=FAIL
if [ "${CODE}" = "200" ] && probe_poll_read "${WORK}/exp_c.bin" 10; then C_FWD=OK; fi

clipboard_get > "${WORK}/c_before.json"
VC1=$(jq -r '.version' "${WORK}/c_before.json" 2>/dev/null)
"${PROBE}" own "${CN_TEXT}" 6 > /dev/null 2>&1 &
PROBE_PID=$!
C_REV=FAIL
C_VER=""
for i in $(seq 1 40); do
  clipboard_get > "${WORK}/get_body.json"
  VER=$(jq -r '.version' "${WORK}/get_body.json" 2>/dev/null)
  if get_text_equals "${WORK}/exp_c.bin" "${WORK}/get_body.json"; then
    if [ -n "${VER}" ] && [ "${VER}" -gt "${VC1}" ] 2>/dev/null; then
      C_REV=OK; C_VER="${VC1}->${VER}"
    fi
    break
  fi
  sleep 0.25
done
stop_probe
if [ "${C_FWD}" = "OK" ] && [ "${C_REV}" = "OK" ]; then
  step_ok "c) UTF-8 + mixed newlines round-trip both ways (fwd=${C_FWD} rev=${C_REV} ver=${C_VER})"
else
  step_fail "c) UTF-8 + mixed newlines (fwd=${C_FWD}, rev=${C_REV})"
fi

# ---------- step d: auth required ----------
D_GET=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 "http://127.0.0.1:${PORT}/api/clipboard")
D_POST=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 \
  -H "Content-Type: application/json" --data-binary '{"text":"x"}' \
  "http://127.0.0.1:${PORT}/api/clipboard")
if [ "${D_GET}" = "401" ] && [ "${D_POST}" = "401" ]; then
  step_ok "d) unauthenticated GET/POST -> 401 (GET=${D_GET} POST=${D_POST})"
else
  step_fail "d) unauthenticated GET/POST (GET=${D_GET}, POST=${D_POST})"
fi

# ---------- step e: clean shutdown, no residue ----------
"${TRLINUX}" stop --json --state "${STATE}" > "${WORK}/stop.json" 2>/dev/null || true
sleep 0.5
E_ALIVE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 1 "http://127.0.0.1:${PORT}/status" 2>/dev/null)
E_STATE=FAIL
[ ! -f "${STATE}" ] && E_STATE=OK
E_X=OK
[ "${X90_EXISTED}" = "no" ] && [ -e "/tmp/.X11-unix/X90" ] && E_X=FAIL
E_PROBE=OK
pgrep -x xsel_probe >/dev/null 2>&1 && E_PROBE=FAIL
if [ "${E_ALIVE}" = "000" ] && [ "${E_STATE}" = "OK" ] && [ "${E_X}" = "OK" ] && [ "${E_PROBE}" = "OK" ]; then
  step_ok "e) stop host, no residue (port dead, state gone, Xvfb stopped, no probe left)"
else
  step_fail "e) stop host, no residue (http=${E_ALIVE}, state=${E_STATE}, X90=${E_X}, probe=${E_PROBE})"
fi

echo "CLIP-E2E: ${pass}/${total}"
if [ "${pass}" -ne "${total}" ]; then exit 1; fi
exit 0
