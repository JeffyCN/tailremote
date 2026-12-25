#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# DC-E2E: end-to-end DataChannel verification against the Linux host.
#
#   host (:95, port 18991) -> dcpeer (offerer) opens the "input" DataChannel
#   -> GET /status shows sctp_connected=1 datachannel_open=1
#   -> dcpeer sends a JSON pointer move -> XQueryPointer on :95 reads it back.
#
# Every step prints its raw result. The last line is "DC-E2E: n/n" when all
# steps pass, or "DC-E2E: k/n FAIL at <step>".
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "${HERE}/../.." && pwd)"
ENGINE=${ENGINE:-/usr/local/tailremote}
TRLINUX=${TRLINUX:-"${ROOT_DIR}/linux/build/trlinux"}
WEBROOT=${WEBROOT:-"${ROOT_DIR}/web"}
DCPEER_BIN=${DCPEER_BIN:-"${ROOT_DIR}/linux/build/dcpeer"}
XQPTR_BIN=${XQPTR_BIN:-"${ROOT_DIR}/linux/build/xqptr"}
PORT=${PORT:-18991}
DISP=${DISP:-:95}
TOKEN=${TOKEN:-dctesttoken1234567890abcdef12}
STATE=${STATE:-/tmp/trlinux-dc.json}
WORK=${WORK:-/tmp/dcpeer-run}
TOL=4
TARGET_X=480    # 0.25 * (1920-1) = 479.75 -> 479, tolerance 4
TARGET_Y=810    # 0.75 * (1080-1) = 809.25 -> 809, tolerance 4

STEPS=0
PASSED=0
DPID=""
HOST_STARTED=0

step_begin() { STEPS=$((STEPS + 1)); }
step_pass() { PASSED=$((PASSED + 1)); echo "[$STEPS] PASS $1"; }
step_fail() {
    echo "[$STEPS] FAIL $1"
    echo "DC-E2E: $PASSED/$STEPS FAIL at $1"
    exit 1
}

cleanup() {
    if [ -n "$DPID" ] && kill -0 "$DPID" 2>/dev/null; then
        kill "$DPID" 2>/dev/null
        wait "$DPID" 2>/dev/null
    fi
    if [ "$HOST_STARTED" = "1" ] && [ -f "$STATE" ]; then
        "$TRLINUX" stop --json --state "$STATE" >/dev/null 2>&1
    fi
}
trap cleanup EXIT

mkdir -p "$WORK"
rm -f "$WORK"/*.sdp "$WORK"/*.json "$WORK"/*.marker "$WORK"/*.log

echo "== preflight =="
step_begin
[ -x "$TRLINUX" ] || step_fail "trlinux binary missing"
[ -d "$WEBROOT" ] || step_fail "web root missing"
[ -e /tmp/.X11-unix/X95 ] && step_fail "display :95 already in use"
ss -ltn 2>/dev/null | grep -q ":$PORT " && step_fail "port $PORT already in use"
if [ -f "$STATE" ]; then
    OLD=$(python3 -c "import json;print(json.load(open('$STATE')).get('pid',0))" 2>/dev/null || echo 0)
    if [ "${OLD:-0}" != "0" ] && kill -0 "$OLD" 2>/dev/null; then
        step_fail "a host is already running (pid $OLD, state $STATE)"
    fi
    rm -f "$STATE"
fi
step_pass "display :95 free, port $PORT free, no stale host"

echo "== build =="
step_begin
if [ -x "${DCPEER_BIN}" ] && [ -x "${XQPTR_BIN}" ]; then
    cp "${DCPEER_BIN}" "$WORK/dcpeer"
    cp "${XQPTR_BIN}" "$WORK/xqptr"
    step_pass "dcpeer and xqptr (prebuilt)"
else
    gcc -O2 -Wall -Wextra -o "$WORK/dcpeer" "$HERE/dcpeer.c" \
        -I"$ENGINE/tailrtc/include" -I"$ENGINE/tailrtc/src" \
        -I"$ENGINE/tailrtc/.deps/mbedtls-min/include" \
        "$ENGINE/build-rel/libtailrtc.a" \
        "$ENGINE/tailrtc/.deps/mbedtls-min/lib/libmbedtls.a" \
        "$ENGINE/tailrtc/.deps/mbedtls-min/lib/libmbedx509.a" \
        "$ENGINE/tailrtc/.deps/mbedtls-min/lib/libmbedcrypto.a" -lpthread \
        > "$WORK/build-dcpeer.log" 2>&1 || { cat "$WORK/build-dcpeer.log"; step_fail "dcpeer build"; }
    gcc -O2 -Wall -Wextra -o "$WORK/xqptr" "$HERE/xqptr.c" -lX11 \
        > "$WORK/build-xqptr.log" 2>&1 || { cat "$WORK/build-xqptr.log"; step_fail "xqptr build"; }
    step_pass "dcpeer and xqptr built"
fi

echo "== start host on $DISP =="
step_begin
"$TRLINUX" start --json --port "$PORT" --bind 127.0.0.1 --display "$DISP" \
    --web-root "$WEBROOT" --state "$STATE" --token "$TOKEN" > "$WORK/host-start.json" 2>&1
HOST_STARTED=1
cat "$WORK/host-start.json"
grep -q '"ok":true' "$WORK/host-start.json" || step_fail "trlinux start"
XAUTH=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("xauthority",""))' "$STATE" 2>/dev/null || true)
[ -n "$XAUTH" ] && export XAUTHORITY="$XAUTH"
step_pass "host started"

step_begin
OK=0
for i in $(seq 1 50); do
    CODE=$(curl -s -o "$WORK/status0.json" -w "%{http_code}" "http://127.0.0.1:$PORT/status?token=$TOKEN" 2>/dev/null)
    [ "$CODE" = "200" ] && { OK=1; break; }
    sleep 0.2
done
[ "$OK" = "1" ] || step_fail "GET /status"
step_pass "GET /status -> 200"

echo "== pointer control before any input =="
step_begin
BEFORE=$("$WORK/xqptr" "$DISP") || step_fail "XQueryPointer before"
BX=${BEFORE% *}; BY=${BEFORE#* }
echo "pointer before: $BX $BY"
python3 - "$BX" "$BY" "$TARGET_X" "$TARGET_Y" "$TOL" <<'PY' || step_fail "pointer already at target (control invalid)"
import sys
x, y, tx, ty, tol = map(int, sys.argv[1:6])
sys.exit(0 if abs(x - tx) > tol or abs(y - ty) > tol else 1)
PY
step_pass "pointer starts away from target ($BX,$BY)"

echo "== peer offer / host answer =="
step_begin
"$WORK/dcpeer" "$WORK/offer.sdp" "$WORK/answer.sdp" "$WORK/sent.marker" > "$WORK/dcpeer.log" 2>&1 &
DPID=$!
for i in $(seq 1 50); do [ -s "$WORK/offer.sdp" ] && break; sleep 0.1; done
[ -s "$WORK/offer.sdp" ] || step_fail "offer file"
step_pass "offer written ($(wc -c < "$WORK/offer.sdp") bytes)"

step_begin
curl -s -X POST -H "X-Auth-Token: $TOKEN" --data-binary @"$WORK/offer.sdp" \
    "http://127.0.0.1:$PORT/offer" -o "$WORK/answer.json"
python3 - "$WORK/answer.json" "$WORK/answer.sdp" <<'PY' || step_fail "POST /offer"
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("type") == "answer", d
open(sys.argv[2], "w", newline="").write(d["sdp"])
PY
grep -q "m=application" "$WORK/answer.sdp" || step_fail "answer has no application m-line"
step_pass "POST /offer -> answer with m=application ($(wc -c < "$WORK/answer.sdp") bytes)"

echo "== SCTP + DataChannel =="
step_begin
OK=0
for i in $(seq 1 100); do
    if grep -q "^DC_OPEN" "$WORK/dcpeer.log" 2>/dev/null; then OK=1; break; fi
    if ! kill -0 "$DPID" 2>/dev/null; then break; fi
    sleep 0.2
done
cat "$WORK/dcpeer.log" | grep -E "^(DTLS_DONE|SCTP_STARTED|SCTP_ESTABLISHED|DCEP_OPEN_SENT|DC_OPEN)" || true
[ "$OK" = "1" ] || { tail -5 "$WORK/dcpeer.log"; step_fail "dcpeer never reached DC_OPEN"; }
step_pass "peer DC_OPEN label=input"

step_begin
curl -s "http://127.0.0.1:$PORT/status?token=$TOKEN" -o "$WORK/status-dc.json"
grep -q '"sctp_connected":1' "$WORK/status-dc.json" || { cat "$WORK/status-dc.json"; step_fail "host sctp_connected"; }
step_pass "GET /status sctp_connected=1"

step_begin
grep -q '"datachannel_open":1' "$WORK/status-dc.json" || { cat "$WORK/status-dc.json"; step_fail "host datachannel_open"; }
step_pass "GET /status datachannel_open=1"

echo "== pointer injection =="
step_begin
OK=0
for i in $(seq 1 50); do [ -s "$WORK/sent.marker" ] && { OK=1; break; }; sleep 0.1; done
[ "$OK" = "1" ] || step_fail "dcpeer never sent the pointer move"
grep -m1 "^DC_SENT" "$WORK/dcpeer.log" || true
step_pass "pointer move queued on the DataChannel"

step_begin
GOT=""
for i in $(seq 1 30); do
    GOT=$("$WORK/xqptr" "$DISP") || step_fail "XQueryPointer after"
    GX=${GOT% *}; GY=${GOT#* }
    if [ $((GX - TARGET_X)) -le "$TOL" ] && [ $((TARGET_X - GX)) -le "$TOL" ] && \
       [ $((GY - TARGET_Y)) -le "$TOL" ] && [ $((TARGET_Y - GY)) -le "$TOL" ]; then
        step_pass "XQueryPointer ($GX,$GY) within +/-$TOL of ($TARGET_X,$TARGET_Y)"
        break
    fi
    [ "$i" = "30" ] && step_fail "pointer at ($GX,$GY), want ($TARGET_X,$TARGET_Y) +/-$TOL"
    sleep 0.1
done

step_begin
OK=0
for i in $(seq 1 150); do
    if grep -q "^DONE" "$WORK/dcpeer.log" 2>/dev/null; then OK=1; break; fi
    kill -0 "$DPID" 2>/dev/null || break
    sleep 0.1
done
[ "$OK" = "1" ] || { tail -5 "$WORK/dcpeer.log"; step_fail "dcpeer did not finish cleanly"; }
wait "$DPID" 2>/dev/null
DPID=""
step_pass "dcpeer finished (DONE)"

echo "== stop host, no residue =="
step_begin
grep -q "datachannel open: input" "$STATE.log" || { tail -10 "$STATE.log"; step_fail "host log has no 'datachannel open: input'"; }
step_pass "host log: datachannel open: input"

step_begin
"$TRLINUX" stop --json --state "$STATE"
HOST_STARTED=0
OK=0
for i in $(seq 1 100); do
    if [ ! -f "$STATE" ] && ! ss -ltn 2>/dev/null | grep -q ":$PORT "; then OK=1; break; fi
    sleep 0.1
done
[ "$OK" = "1" ] || step_fail "host did not stop"
[ ! -e /tmp/.X11-unix/X95 ] || step_fail "Xvfb :95 left behind"
step_pass "host stopped, port closed, Xvfb :95 gone"

echo "DC-E2E: $PASSED/$STEPS"
[ "$PASSED" = "$STEPS" ]
