#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# IME-E2E: end-to-end Chinese/Unicode input path over the datachannel.
#   host (trlinux, port 18998, Xvfb :89) -> xsink (focused Xlib window)
#   <- ime_dcpeer (offerer, JSON messages):
#   a) {type:text} "nihao-shijie" (5 CJK/fullwidth chars) lands as 5 chars
#   b) text Abc -> key Backspace -> text CJK2  => "Ab" + CJK2
#   c) key Enter and key Tab arrive as [NL]/[TAB] markers
#   d) Shift+KeyA (modifier bits) produces uppercase A
#   e) stop host + helpers, no leftover processes/files
# All non-ASCII in this script is \uXXXX-escaped (project ASCII rule).
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${ROOT_DIR}/linux/build"
TRLINUX="${BUILD_DIR}/trlinux"
XSINK="${BUILD_DIR}/xsink"
DCPEER="${BUILD_DIR}/ime_dcpeer"

PORT=18998
DISPLAY=":89"
TOKEN="ime-e2e-token-$(date +%s)-$$"
STATE="/tmp/trlinux-ime-e2e-$$.json"
OFFER_OUT="/tmp/trlinux-ime-e2e-offer-$$.sdp"
ANSWER_IN="/tmp/trlinux-ime-e2e-answer-$$.sdp"
SINK_TXT="/tmp/trlinux-ime-e2e-sink-$$.txt"
XSINK_LOG="/tmp/trlinux-ime-e2e-xsink-$$.log"
PEER_LOG="/tmp/trlinux-ime-e2e-peer-$$.log"
HOST_LOG="/tmp/trlinux-ime-e2e-host-$$.log"
MSGS="/tmp/trlinux-ime-e2e-msgs-$$.json"

pass=0
fail=0
total=8

XSINK_PID=""
PEER_PID=""

cleanup() {
  set +e
  if [ -f "${STATE}" ]; then
    "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
  fi
  if [ -n "${XSINK_PID}" ] && kill -0 "${XSINK_PID}" 2>/dev/null; then
    kill "${XSINK_PID}" 2>/dev/null || true
    wait "${XSINK_PID}" 2>/dev/null || true
  fi
  if [ -n "${PEER_PID}" ] && kill -0 "${PEER_PID}" 2>/dev/null; then
    kill "${PEER_PID}" 2>/dev/null || true
    wait "${PEER_PID}" 2>/dev/null || true
  fi
  # sweep any leftover Xvfb on our display only (started by the host)
  XVFB_PID=$(pgrep -f "Xvfb ${DISPLAY} " 2>/dev/null || true)
  if [ -n "${XVFB_PID}" ]; then
    kill "${XVFB_PID}" 2>/dev/null || true
  fi
  rm -f "${OFFER_POST_TMP:-}" "${OFFER_POST_TMP}.resp" "${OFFER_OUT}" "${ANSWER_IN}" "${MSGS}"
  if [ -n "${GATE_DIR:-}" ]; then rm -rf "${GATE_DIR}"; fi
}

trap cleanup EXIT

step_ok() { pass=$((pass+1)); echo "[PASS] $1"; }
step_fail() { fail=$((fail+1)); echo "[FAIL] $1"; }

# check_phase <name> <expect_hex>: wait for MARK <name> in the peer log (the
# peer then blocks on the go-file until this check is done), compare the sink
# file bytes to expect_hex (python does the exact UTF-8 comparison), and open
# the gate. Phases are cumulative: the sink file is truncated once before the
# session, never between phases.
check_phase() {
  local name="$1"; local expect_hex="$2"
  local ok_mark=0
  for i in $(seq 1 300); do
    if grep -q "^MARK ${name}$" "${PEER_LOG}" 2>/dev/null; then ok_mark=1; break; fi
    if ! kill -0 "${PEER_PID}" 2>/dev/null; then break; fi
    sleep 0.1
  done
  if [ "${ok_mark}" != "1" ]; then
    echo "[${name}] mark not seen"
    step_fail "phase ${name} (no mark)"
    return 1
  fi
  sleep 1.5  # let the host settle-inject and the sink drain
  python3 - "${SINK_TXT}" "${expect_hex}" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()
expect = bytes.fromhex(sys.argv[2])
if data == expect:
    print("EXACT_MATCH chars=%d bytes=%d" % (len(data.decode('utf-8')), len(data)))
    sys.exit(0)
print("MISMATCH got=%r expect=%r" % (data.decode('utf-8', 'replace'), expect.decode('utf-8')))
sys.exit(1)
PY
  local rc=$?
  touch "${GATE_DIR}/go-${name}"  # open the gate: peer plays the next phase
  return "${rc}"
}

echo "== IME-E2E =="
echo "TRLINUX=${TRLINUX} XSINK=${XSINK} DCPEER=${DCPEER}"
echo "PORT=${PORT} DISPLAY=${DISPLAY}"

if [ ! -x "${TRLINUX}" ] || [ ! -x "${XSINK}" ] || [ ! -x "${DCPEER}" ]; then
  echo "missing binary (trlinux/xsink/ime_dcpeer)"
  echo "IME-E2E: 0/${total}"
  exit 1
fi

# prereq: start host on :89
rm -f "${STATE}" "${OFFER_OUT}" "${ANSWER_IN}" "${SINK_TXT}"
START_JSON=$("${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --display "${DISPLAY}" \
  --web-root "${ROOT_DIR}/web" --state "${STATE}" --token "${TOKEN}" 2>"${HOST_LOG}" || true)
if ! echo "${START_JSON}" | grep -q '"ok":true'; then
  echo "[FAIL] start host"
  echo "HOST_LOG_TAIL:"; tail -n 30 "${HOST_LOG}" || true
  echo "IME-E2E: 0/${total}"
  exit 1
fi
XAUTH=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("xauthority",""))' "${STATE}" 2>/dev/null || true)
[ -n "${XAUTH}" ] && export XAUTHORITY="${XAUTH}"
STATUS=$(curl -sS --max-time 5 -H "X-Auth-Token: ${TOKEN}" "http://127.0.0.1:${PORT}/status" || true)
echo "STATUS_OK=$(echo "${STATUS}" | grep -c '"running":true' || true)"

# start xsink (focused receiver)
"${XSINK}" "${DISPLAY}" "${SINK_TXT}" --markers >"${XSINK_LOG}" 2>&1 &
XSINK_PID=$!
ok_focus=0
for i in $(seq 1 40); do
  if grep -q "FOCUS_READY" "${XSINK_LOG}" 2>/dev/null; then ok_focus=1; break; fi
  if ! kill -0 "${XSINK_PID}" 2>/dev/null; then break; fi
  sleep 0.25
done
echo "XSINK_TAIL=$(tail -n 2 "${XSINK_LOG}" | tr '\n' ' ')"
if [ "${ok_focus}" != "1" ]; then
  echo "[FAIL] xsink focus"
  echo "IME-E2E: 0/${total}"
  exit 1
fi
OFFER_POST_TMP="/tmp/trlinux-ime-e2e-offerpost-$$.json"

# ---- one dcpeer session drives all four phases (the host supports a
# ---- single DTLS/SCTP session); MARK/WAIT lines are phase boundaries ----
python3 - "${MSGS}" <<'PY'
import json, sys
a = json.dumps({"type": "text", "text": "\u4f60\u597d\uff0c\u4e16\u754c"}, ensure_ascii=True)
b1 = '{"type":"text","text":"Abc"}'
b2 = '{"type":"key","action":"down","code":"Backspace","modifiers":0,"repeat":false}'
b3 = '{"type":"key","action":"up","code":"Backspace","modifiers":0,"repeat":false}'
b4 = '{"type":"text","text":"\u4e2d\u6587"}'
c1 = '{"type":"key","action":"down","code":"Enter","modifiers":0,"repeat":false}'
c2 = '{"type":"key","action":"up","code":"Enter","modifiers":0,"repeat":false}'
c3 = '{"type":"key","action":"down","code":"Tab","modifiers":0,"repeat":false}'
c4 = '{"type":"key","action":"up","code":"Tab","modifiers":0,"repeat":false}'
d1 = '{"type":"key","action":"down","code":"ShiftLeft","modifiers":1,"repeat":false}'
d2 = '{"type":"key","action":"down","code":"KeyA","modifiers":1,"repeat":false}'
d3 = '{"type":"key","action":"up","code":"KeyA","modifiers":1,"repeat":false}'
d4 = '{"type":"key","action":"up","code":"ShiftLeft","modifiers":0,"repeat":false}'
# f: emoji surrogate pair (U+1F600) as JSON escapes in the wire message
f1 = '{"type":"text","text":"\\ud83d\\ude00"}'
# g: Shift down, lost Shift up, then KeyA with modifiers:0 -> lowercase a (T4)
g1 = '{"type":"key","action":"down","code":"ShiftLeft","modifiers":1,"repeat":false}'
g2 = '{"type":"key","action":"down","code":"KeyA","modifiers":0,"repeat":false}'
g3 = '{"type":"key","action":"up","code":"KeyA","modifiers":0,"repeat":false}'
# h: Shift down, KeyA with modifiers:1 -> uppercase A, then release Shift
h1 = '{"type":"key","action":"down","code":"ShiftLeft","modifiers":1,"repeat":false}'
h2 = '{"type":"key","action":"down","code":"KeyA","modifiers":1,"repeat":false}'
h3 = '{"type":"key","action":"up","code":"KeyA","modifiers":1,"repeat":false}'
h4 = '{"type":"key","action":"up","code":"ShiftLeft","modifiers":0,"repeat":false}'
lines = [
    a, "WAIT 1200", "GATE a",
    b1, b2, b3, b4, "WAIT 1200", "GATE b",
    c1, c2, c3, c4, "WAIT 1200", "GATE c",
    d1, d2, d3, d4, "WAIT 1200", "GATE d",
    f1, "WAIT 1200", "GATE f",
    g1, g2, g3, "WAIT 1200", "GATE g",
    h1, h2, h3, h4, "WAIT 1200", "GATE h",
]
open(sys.argv[1], 'w', encoding='utf-8').write("\n".join(lines) + "\n")
PY

GATE_DIR="/tmp/trlinux-ime-e2e-gate-$$"
rm -rf "${GATE_DIR}"; mkdir -p "${GATE_DIR}"
: > "${SINK_TXT}"
rm -f "${OFFER_OUT}" "${ANSWER_IN}" "${PEER_LOG}"
"${DCPEER}" "${OFFER_OUT}" "${ANSWER_IN}" "${MSGS}" "${GATE_DIR}/sent" "${GATE_DIR}" >"${PEER_LOG}" 2>&1 &
PEER_PID=$!
# wait for the offer, then POST it
ok_offer=0
for i in $(seq 1 100); do
  if [ -f "${OFFER_OUT}" ] && [ "$(wc -c < "${OFFER_OUT}")" -gt 50 ]; then ok_offer=1; break; fi
  sleep 0.1
done
if [ "${ok_offer}" != "1" ]; then
  echo "peer produced no offer"
  tail -n 10 "${PEER_LOG}" || true
  step_fail "a: text lands as the same 5 characters"
  step_fail "b: text+Backspace+text mixed"
  step_fail "c: Enter/Tab markers [NL][TAB]"
  step_fail "d: Shift+KeyA -> A"
  step_fail "f: emoji surrogate pair \\ud83d\\ude00 -> f09f9880"
  step_fail "g: lost Shift-up + KeyA(mods=0) -> lowercase a"
  step_fail "h: Shift+KeyA(mods=1) -> uppercase A"
else
  python3 - "${OFFER_OUT}" "${OFFER_POST_TMP}" <<'PY'
import json, sys
sdp = open(sys.argv[1]).read()
open(sys.argv[2], 'w').write(json.dumps({"type": "offer", "sdp": sdp}))
PY
  curl -sS --max-time 10 -H 'Content-Type: application/json' -H "X-Auth-Token: ${TOKEN}" \
    --data-binary "@${OFFER_POST_TMP}" "http://127.0.0.1:${PORT}/offer" >"${OFFER_POST_TMP}.resp" 2>&1 || true
  # extract the answer SDP into the file the peer waits for
  python3 - "${ANSWER_IN}" "${OFFER_POST_TMP}.resp" <<'PY'
import json, sys
raw = open(sys.argv[2]).read()
try:
    sdp = json.loads(raw).get('sdp', '')
except Exception:
    sdp = ''
open(sys.argv[1], 'w').write(sdp)
print('answer_sdp_len=' + str(len(sdp)))
PY

  # per-phase cumulative expectations
  HEX_A=$(python3 -c "print('\u4f60\u597d\uff0c\u4e16\u754c'.encode().hex())")
  HEX_AB=$(python3 -c "print(('\u4f60\u597d\uff0c\u4e16\u754c' + 'Ab' + '\u4e2d\u6587').encode().hex())")
  HEX_ABC=$(python3 -c "print(('\u4f60\u597d\uff0c\u4e16\u754c' + 'Ab' + '\u4e2d\u6587' + '[NL][TAB]').encode().hex())")
  HEX_ABCD=$(python3 -c "print(('\u4f60\u597d\uff0c\u4e16\u754c' + 'Ab' + '\u4e2d\u6587' + '[NL][TAB]' + 'A').encode().hex())")
  HEX_ABCDF=$(python3 -c "import sys; sys.stdout.write(('\u4f60\u597d\uff0c\u4e16\u754c' + 'Ab' + '\u4e2d\u6587' + '[NL][TAB]' + 'A').encode().hex() + 'f09f9880')")
  HEX_ABCDFG=$(python3 -c "import sys; sys.stdout.write(('\u4f60\u597d\uff0c\u4e16\u754c' + 'Ab' + '\u4e2d\u6587' + '[NL][TAB]' + 'A').encode().hex() + 'f09f9880' + '61')")
  HEX_ABCDFGH=$(python3 -c "import sys; sys.stdout.write(('\u4f60\u597d\uff0c\u4e16\u754c' + 'Ab' + '\u4e2d\u6587' + '[NL][TAB]' + 'A').encode().hex() + 'f09f9880' + '6141')")

  if check_phase "a" "${HEX_A}"; then step_ok "a: text lands as the same 5 characters"; else step_fail "a: text lands as the same 5 characters"; fi
  if check_phase "b" "${HEX_AB}"; then step_ok "b: text+Backspace+text mixed"; else step_fail "b: text+Backspace+text mixed"; fi
  if check_phase "c" "${HEX_ABC}"; then step_ok "c: Enter/Tab markers [NL][TAB]"; else step_fail "c: Enter/Tab markers [NL][TAB]"; fi
  if check_phase "d" "${HEX_ABCD}"; then step_ok "d: Shift+KeyA -> A"; else step_fail "d: Shift+KeyA -> A"; fi
  if check_phase "f" "${HEX_ABCDF}"; then step_ok "f: emoji surrogate pair \\ud83d\\ude00 -> f09f9880"; else step_fail "f: emoji surrogate pair \\ud83d\\ude00 -> f09f9880"; fi
  if check_phase "g" "${HEX_ABCDFG}"; then step_ok "g: lost Shift-up + KeyA(mods=0) -> lowercase a"; else step_fail "g: lost Shift-up + KeyA(mods=0) -> lowercase a"; fi
  if check_phase "h" "${HEX_ABCDFGH}"; then step_ok "h: Shift+KeyA(mods=1) -> uppercase A"; else step_fail "h: Shift+KeyA(mods=1) -> uppercase A"; fi
fi

# wait for peer to exit (it stops 3 s after the last action)
if [ -n "${PEER_PID}" ]; then
  for i in $(seq 1 100); do
    kill -0 "${PEER_PID}" 2>/dev/null || break
    sleep 0.1
  done
  if kill -0 "${PEER_PID}" 2>/dev/null; then
    kill "${PEER_PID}" 2>/dev/null || true
  fi
  wait "${PEER_PID}" 2>/dev/null || true
  PEER_PID=""
fi
echo "PEER_TAIL: $(tail -n 4 "${PEER_LOG}" | tr '\n' ' ')"

# ---- e) stop host + helpers, no residue ----
STOP_JSON=$("${TRLINUX}" stop --json --state "${STATE}" 2>/dev/null || true)
if [ -n "${XSINK_PID}" ] && kill -0 "${XSINK_PID}" 2>/dev/null; then
  kill "${XSINK_PID}" 2>/dev/null || true
  wait "${XSINK_PID}" 2>/dev/null || true
fi
XSINK_PID=""
sleep 1
RESIDUE=0
if pgrep -f "Xvfb ${DISPLAY} " >/dev/null 2>&1; then RESIDUE=1; echo "residue: Xvfb ${DISPLAY} alive"; fi
if pgrep -f "trlinux.*--port ${PORT}" >/dev/null 2>&1; then RESIDUE=1; echo "residue: trlinux alive"; fi
if [ -f "${STATE}" ]; then RESIDUE=1; echo "residue: state file exists"; fi
echo "STOP_JSON=${STOP_JSON}"
if echo "${STOP_JSON}" | grep -q '"ok":true' && [ "${RESIDUE}" = "0" ]; then
  step_ok "e: stop + no residue"
else
  step_fail "e: stop + no residue (residue=${RESIDUE})"
fi

rm -f "${SINK_TXT}" "${XSINK_LOG}" "${PEER_LOG}" "${HOST_LOG}"
echo "IME-E2E: ${pass}/${total}"
if [ "${pass}" -ne "${total}" ]; then exit 1; fi
exit 0
