#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# gateway_e2e.sh - headless, repeatable end-to-end test for the EasyTier
# gateway (deploy/proxy/easytier_gateway.py) against a local upstream stub.
#
# Every check that can pass must also be shown able to fail:
#   * CIDR: 127.0.0.2 is refused while 127.0.0.1 passes;
#   * cookie stripping: a client-sent tr_direct=WRONG must not reach the
#     upstream and exactly one tr_direct may appear;
#   * Origin: through the gateway the stub's origin check passes (400),
#     directly with the page origin it refuses (403).
# The last item talks to a real Windows host when WIN_TOKEN_FILE is set
# and the host is reachable; otherwise it is reported SKIP (never FAIL).
#
# Ports: 17580-17599 on 127.0.0.1 (the opt-in item 11 binds GW_E2E_GW_HOST).
# Last line: GATEWAY-E2E: n/n  (plus SKIP notes).
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
GW="${GATEWAY_PY:-$ROOT/deploy/proxy/easytier_gateway.py}"
STUB="$HERE/gw_upstream_stub.py"

echo "gateway under test: $GW"
sha256sum "$GW" | awk '{print "  sha256: "$1}'

WORK=$(mktemp -d "${TMPDIR:-/tmp}/gw-e2e.XXXXXX")
REC="$WORK/records.jsonl"
: > "$REC"

PIDS=()
cleanup() {
  local p
  for p in "${PIDS[@]:-}"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null
  done
  wait 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

PASS=0
FAIL=0
SKIP=0
ok() { PASS=$((PASS + 1)); echo "PASS  $1"; }
bad() { FAIL=$((FAIL + 1)); echo "FAIL  $1"; }
skip() { SKIP=$((SKIP + 1)); echo "SKIP  $1"; }

wait_url() { # URL [curl args...]
  local url=$1 i
  shift
  for i in $(seq 1 120); do
    if curl -s -o /dev/null --max-time 1 "$@" "$url"; then
      return 0
    fi
    sleep 0.05
  done
  return 1
}

last_header() { # PATH-PREFIX HEADER-NAME
  python3 - "$REC" "$1" "$2" <<'PY'
import json
import sys

rec_path, want, name = sys.argv[1], sys.argv[2], sys.argv[3].lower()
last = None
with open(rec_path, encoding="utf-8") as fh:
    for line in fh:
        rec = json.loads(line)
        if rec["path"].split("?", 1)[0] == want:
            last = rec
if last is None:
    sys.exit(1)
print("; ".join(v for k, v in last["headers"] if k.lower() == name))
PY
}

# ---------------------------------------------------------------- fixtures
STUB_PORT=17580
GW_PORTAL=17581
GW_TARGET=17582
GW_DEAD=17583
TLS_PORTAL=17584
TLS_TARGET=17585
LW_PORTAL=17586
LW_TARGET=17587
GW_FOO=17588
GW_XSS=17589
DEAD_UPSTREAM=17590
GW_LIMIT_PORTAL=17591
GW_LIMIT_TARGET=17592
TEST_TOKEN="STUBTOKEN-abc123"

HELPER="$WORK/tr-lan-helper.js"
printf 'window.__trLanHelper = true;\n' > "$HELPER"

GW_STUB_RECORD="$REC" python3 "$STUB" "$STUB_PORT" > "$WORK/stub.log" 2>&1 &
PIDS+=($!)
if ! wait_url "http://127.0.0.1:$STUB_PORT/echo"; then
  echo "stub failed to start"; cat "$WORK/stub.log"; exit 1
fi

cat > "$WORK/gw.json" <<EOF
{
  "bind_ip": "127.0.0.1",
  "portal_port": $GW_PORTAL,
  "allow_cidrs": ["127.0.0.1/32"],
  "allow_plain_http": true,
  "helper_js_path": "$HELPER",
  "targets": [
    {
      "name": "Stub Target",
      "role": "Stub Upstream",
      "listen_port": $GW_TARGET,
      "upstream_host": "127.0.0.1",
      "upstream_port": $STUB_PORT,
      "cookie_name": "tr_direct",
      "windows_token": "$TEST_TOKEN",
      "inject_helper": true
    },
    {
      "name": "Dead Target",
      "role": "Unreachable Upstream",
      "listen_port": $GW_DEAD,
      "upstream_host": "127.0.0.1",
      "upstream_port": $DEAD_UPSTREAM,
      "windows_token": "dead",
      "inject_helper": false
    },
    {
      "name": "Foo Cookie Target",
      "role": "Custom Cookie Name",
      "listen_port": $GW_FOO,
      "upstream_host": "127.0.0.1",
      "upstream_port": $STUB_PORT,
      "cookie_name": "foo",
      "windows_token": "$TEST_TOKEN",
      "inject_helper": false
    },
    {
      "name": "<script>alert(1)</script>",
      "role": "\"><img src=x onerror=alert(2)>",
      "listen_port": $GW_XSS,
      "upstream_host": "127.0.0.1",
      "upstream_port": $STUB_PORT,
      "windows_token": "xss",
      "inject_helper": false
    }
  ]
}
EOF

python3 "$GW" --config "$WORK/gw.json" > "$WORK/gw.log" 2>&1 &
PIDS+=($!)
if ! wait_url "http://127.0.0.1:$GW_PORTAL/"; then
  echo "gateway failed to start"; cat "$WORK/gw.log"; exit 1
fi

TLS_READY=0
if command -v openssl > /dev/null 2>&1 \
   && openssl req -x509 -newkey rsa:2048 -sha256 -days 2 -nodes \
        -subj "/CN=127.0.0.1" -addext "subjectAltName=IP:127.0.0.1" \
        -keyout "$WORK/key.pem" -out "$WORK/cert.pem" > "$WORK/openssl.log" 2>&1; then
  cat > "$WORK/gw-tls.json" <<EOF
{
  "bind_ip": "127.0.0.1",
  "portal_port": $TLS_PORTAL,
  "allow_cidrs": ["127.0.0.1/32"],
  "targets": [
    {
      "name": "TLS Target",
      "listen_port": $TLS_TARGET,
      "upstream_host": "127.0.0.1",
      "upstream_port": $STUB_PORT,
      "windows_token": "tls-token",
      "inject_helper": false
    }
  ]
}
EOF
  python3 "$GW" --config "$WORK/gw-tls.json" --cert "$WORK/cert.pem" --key "$WORK/key.pem" \
    > "$WORK/gw-tls.log" 2>&1 &
  PIDS+=($!)
  if wait_url "https://127.0.0.1:$TLS_PORTAL/" --cacert "$WORK/cert.pem"; then
    TLS_READY=1
  fi
fi

# Concurrency-limit gateway (G9): tiny caps so one held connection fills a slot.
cat > "$WORK/gw-limit.json" <<EOF
{
  "bind_ip": "127.0.0.1",
  "portal_port": $GW_LIMIT_PORTAL,
  "allow_cidrs": ["127.0.0.0/8"],
  "allow_plain_http": true,
  "max_connections": 2,
  "max_per_ip": 1,
  "targets": [
    {
      "name": "Limit Target",
      "listen_port": $GW_LIMIT_TARGET,
      "upstream_host": "127.0.0.1",
      "upstream_port": $STUB_PORT,
      "windows_token": "limit-token",
      "inject_helper": false
    }
  ]
}
EOF
python3 "$GW" --config "$WORK/gw-limit.json" > "$WORK/gw-limit.log" 2>&1 &
PIDS+=($!)
LIMIT_READY=0
if wait_url "http://127.0.0.1:$GW_LIMIT_PORTAL/"; then
  LIMIT_READY=1
fi

# ---------------------------------------------------------------- 1 portal
P_CODE=$(curl -s -o "$WORK/portal.html" -w '%{http_code}' "http://127.0.0.1:$GW_PORTAL/")
TITLE_OK=0
python3 - "$WORK/portal.html" <<'PY' && TITLE_OK=1
import sys

body = open(sys.argv[1], encoding="utf-8").read()
sys.exit(0 if "TailRemote EasyTier \u95e8\u6237" in body else 1)
PY
if [ "$P_CODE" = 200 ] \
   && grep -q "http://127.0.0.1:$GW_TARGET/" "$WORK/portal.html" \
   && grep -q "http://127.0.0.1:$GW_DEAD/" "$WORK/portal.html" \
   && [ "$TITLE_OK" = 1 ]; then
  ok "1 portal 200, every card link present, Chinese title"
else
  bad "1 portal http=$P_CODE title_ok=$TITLE_OK"
fi

# ---------------------------------------------------------------- 2 CIDR pair
CIDR_DENY=$(curl -s --interface 127.0.0.2 -o "$WORK/cidr.json" -w '%{http_code}' "http://127.0.0.1:$GW_PORTAL/")
CIDR_ALLOW=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$GW_PORTAL/")
if [ "$CIDR_DENY" = 403 ] && grep -q cidr_denied "$WORK/cidr.json" && [ "$CIDR_ALLOW" = 200 ]; then
  ok "2 CIDR pair: 127.0.0.2 -> 403 cidr_denied, 127.0.0.1 -> 200"
else
  bad "2 CIDR pair: deny=$CIDR_DENY allow=$CIDR_ALLOW body=$(cat "$WORK/cidr.json")"
fi

# ---------------------------------------------------------------- 3 cookie injection
curl -s -o /dev/null "http://127.0.0.1:$GW_TARGET/echo"
CK3=$(last_header /echo cookie || true)
case "$CK3" in
  *"tr_direct=$TEST_TOKEN"*) ok "3 cookie injection: upstream saw tr_direct=$TEST_TOKEN" ;;
  *) bad "3 cookie injection: upstream cookie '$CK3'" ;;
esac

# ---------------------------------------------------------------- 4 cookie stripping pair
curl -s -o /dev/null -H 'Cookie: tr_direct=WRONG; tr_token=WRONG2; x=y' "http://127.0.0.1:$GW_TARGET/echo"
CK4=$(last_header /echo cookie || true)
N_TR=$(printf '%s' "$CK4" | grep -o 'tr_direct' | wc -l)
if [ "$N_TR" -eq 1 ] \
   && [[ "$CK4" == *"tr_direct=$TEST_TOKEN"* ]] \
   && [[ "$CK4" == *"x=y"* ]] \
   && [[ "$CK4" != *WRONG* ]]; then
  ok "4 cookie stripping: x=y kept, WRONG gone, exactly one tr_direct ($CK4)"
else
  bad "4 cookie stripping: count=$N_TR cookie='$CK4'"
fi

# ---------------------------------------------------------------- 5 Origin pair
O_GW=$(curl -s -o "$WORK/offer_gw.json" -w '%{http_code}' -X POST \
  -H "Origin: http://127.0.0.1:$GW_TARGET" -H 'Content-Type: application/json' -d '{}' \
  "http://127.0.0.1:$GW_TARGET/api/offer")
O_DIRECT=$(curl -s -o "$WORK/offer_direct.json" -w '%{http_code}' -X POST \
  -H 'Origin: https://203.0.113.99:7441' -H 'Content-Type: application/json' -d '{}' \
  "http://127.0.0.1:$STUB_PORT/api/offer")
if [ "$O_GW" = 400 ] && grep -q "Unsupported frame rate" "$WORK/offer_gw.json" \
   && [ "$O_DIRECT" = 403 ] && grep -q "Open this action from TailRemote" "$WORK/offer_direct.json"; then
  ok "5 Origin pair: via gateway 400 (origin accepted), direct 403 (origin refused)"
else
  bad "5 Origin pair: gateway=$O_GW $(cat "$WORK/offer_gw.json") direct=$O_DIRECT $(cat "$WORK/offer_direct.json")"
fi

# ---------------------------------------------------------------- 6 Referer rewrite
curl -s -o /dev/null -H 'Referer: https://203.0.113.99:7441/some/path?q=1&z=2' "http://127.0.0.1:$GW_TARGET/echo"
REF=$(last_header /echo referer || true)
if [ "$REF" = "http://127.0.0.1:$STUB_PORT/some/path?q=1&z=2" ]; then
  ok "6 Referer rewrite: $REF"
else
  bad "6 Referer rewrite: got '$REF'"
fi

# ---------------------------------------------------------------- 7 helper injection
curl -s -o "$WORK/page.html" "http://127.0.0.1:$GW_TARGET/page"
H_CODE=$(curl -s -o "$WORK/helper_direct.js" -w '%{http_code}' "http://127.0.0.1:$GW_TARGET/tr-lan-helper.js")
N_TAG=$(grep -o '/tr-lan-helper.js' "$WORK/page.html" | wc -l)
POS_TAG=$(python3 -c 'import sys; print(open(sys.argv[1]).read().find("/tr-lan-helper.js"))' "$WORK/page.html")
POS_MOD=$(python3 -c 'import sys; print(open(sys.argv[1]).read().find("<script type=\"module\""))' "$WORK/page.html")
if [ "$N_TAG" -eq 1 ] && [ "$POS_MOD" -ge 0 ] && [ "$POS_TAG" -ge 0 ] && [ "$POS_TAG" -lt "$POS_MOD" ] \
   && [ "$H_CODE" = 200 ] && cmp -s "$WORK/helper_direct.js" "$HELPER"; then
  ok "7 helper: one tag before the module script, direct fetch 200 with exact content"
else
  bad "7 helper: tags=$N_TAG pos_tag=$POS_TAG pos_module=$POS_MOD fetch=$H_CODE"
fi

# ---------------------------------------------------------------- 8 TLS
if [ "$TLS_READY" = 1 ]; then
  TLS_CODE=$(curl -s --cacert "$WORK/cert.pem" -o /dev/null -w '%{http_code}' "https://127.0.0.1:$TLS_PORTAL/")
  if [ "$TLS_CODE" = 200 ]; then
    ok "8 TLS: self-signed cert served portal 200 over https"
  else
    bad "8 TLS: portal over https returned $TLS_CODE"
  fi
else
  bad "8 TLS: openssl or TLS gateway failed to start"
fi

# ---------------------------------------------------------------- 9 oversized header
BIG_RESULT=$(python3 - "$GW_PORTAL" <<'PY'
import socket
import sys

port = int(sys.argv[1])


def exchange(header_size):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    big = b"X-Big: " + b"a" * header_size + b"\r\n"
    sock.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n" % port + big + b"\r\n")
    sock.settimeout(5)
    try:
        data = sock.recv(4096)
    except OSError:
        data = b""
    sock.close()
    return data


under = exchange(60 * 1024)
over = exchange(70 * 1024)
ok_under = under.startswith(b"HTTP/1.1 200")
ok_over = not over
print("pass" if ok_under and ok_over else
      "under=%r over=%r" % (under[:20], over[:20]))
PY
)
ALIVE=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$GW_PORTAL/")
if [ "$BIG_RESULT" = "pass" ] && [ "$ALIVE" = 200 ]; then
  ok "9 oversized head: 60 KB answered 200, 70 KB closed, gateway still answers 200"
else
  bad "9 oversized head: result=$BIG_RESULT alive=$ALIVE"
fi

# ---------------------------------------------------------------- 10 upstream unreachable
DEAD_CODE=$(curl -s -o "$WORK/dead.json" -w '%{http_code}' "http://127.0.0.1:$GW_DEAD/")
if [ "$DEAD_CODE" = 502 ] && grep -q upstream_unreachable "$WORK/dead.json"; then
  ok "10 upstream unreachable: 502 JSON"
else
  bad "10 upstream unreachable: $DEAD_CODE $(cat "$WORK/dead.json")"
fi

# ---------------------------------------------------------------- G1 cookie_name stripping
curl -s -o /dev/null -H 'Cookie: foo=WRONG; x=y' "http://127.0.0.1:$GW_FOO/echo"
CK1=$(last_header /echo cookie || true)
N_FOO=$(printf '%s' "$CK1" | grep -o 'foo=' | wc -l)
if [ "$N_FOO" -eq 1 ] \
   && [[ "$CK1" == *"foo=$TEST_TOKEN"* ]] \
   && [[ "$CK1" == *"x=y"* ]] \
   && [[ "$CK1" != *WRONG* ]]; then
  ok "G1 cookie_name stripping: foo injected once, x=y kept, WRONG gone ($CK1)"
else
  bad "G1 cookie_name stripping: count=$N_FOO cookie='$CK1'"
fi

# ---------------------------------------------------------------- G2 Location rewrite pair
curl -s -D "$WORK/g2a.hdr" -o /dev/null "http://127.0.0.1:$GW_TARGET/redir"
LOC_SELF=$(grep -i '^location:' "$WORK/g2a.hdr" | tr -d '\r' | sed 's/^[Ll]ocation: *//')
curl -s -D "$WORK/g2b.hdr" -o /dev/null "http://127.0.0.1:$GW_TARGET/redir-other"
LOC_OTHER=$(grep -i '^location:' "$WORK/g2b.hdr" | tr -d '\r' | sed 's/^[Ll]ocation: *//')
if [ "$LOC_SELF" = "http://127.0.0.1:$GW_TARGET/next?a=1" ] \
   && [ "$LOC_OTHER" = "http://example.invalid:9/elsewhere?b=2" ]; then
  ok "G2 Location rewrite: upstream self -> gateway, foreign origin unchanged"
else
  bad "G2 Location rewrite: self='$LOC_SELF' other='$LOC_OTHER'"
fi

# ---------------------------------------------------------------- G3 Set-Cookie stripping
curl -s -D "$WORK/g3.hdr" -o "$WORK/g3.body" "http://127.0.0.1:$GW_TARGET/setcookie"
if grep -qi '^set-cookie: other=1' "$WORK/g3.hdr" \
   && ! grep -qi '^set-cookie: tr_direct' "$WORK/g3.hdr" \
   && ! grep -q SECRET "$WORK/g3.hdr" "$WORK/g3.body" \
   && ! grep -q HIDDEN "$WORK/g3.hdr"; then
  ok "G3 Set-Cookie stripping: tr_direct removed, other=1 kept, SECRET absent"
else
  bad "G3 Set-Cookie stripping: $(grep -i '^set-cookie' "$WORK/g3.hdr" | tr -d '\r' | tr '\n' ' ')"
fi

# ---------------------------------------------------------------- G4 forwarding headers stripped
curl -s -o /dev/null -H 'X-Forwarded-For: 1.2.3.4' -H 'X-Forwarded-Proto: https' \
  -H 'X-Real-IP: 5.6.7.8' -H 'Forwarded: for=9.9.9.9' "http://127.0.0.1:$GW_TARGET/echo"
G4_BAD=$(python3 - "$REC" <<'PY'
import json
import sys

last = None
with open(sys.argv[1], encoding="utf-8") as fh:
    for line in fh:
        rec = json.loads(line)
        if rec["path"].split("?", 1)[0] == "/echo":
            last = rec
bad = []
if last is None:
    bad.append("no /echo record")
else:
    for k, v in last["headers"]:
        kl = k.lower()
        if kl == "forwarded" or kl == "x-real-ip" or kl.startswith("x-forwarded-"):
            bad.append(k + "=" + v)
print(",".join(bad))
PY
)
if [ -z "$G4_BAD" ]; then
  ok "G4 forwarding headers: X-Forwarded-*, X-Real-IP, Forwarded all stripped"
else
  bad "G4 forwarding headers reached upstream: $G4_BAD"
fi

# ---------------------------------------------------------------- G5 request framing -> 400
G5_RESULT=$(python3 - "$GW_TARGET" "$GW_PORTAL" <<'PY'
import socket
import sys

target, portal = int(sys.argv[1]), int(sys.argv[2])


def raw(port, req):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    sock.sendall(req)
    sock.settimeout(5)
    data = b""
    try:
        while b"\r\n\r\n" not in data:
            chunk = sock.recv(4096)
            if not chunk:
                break
            data += chunk
    except OSError:
        pass
    sock.close()
    return data


cases = {
    "cl+te": b"POST /echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n" % target,
    "cl-abc": b"POST /echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nContent-Length: abc\r\n\r\n" % target,
    "cl-negative": b"POST /echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nContent-Length: -1\r\n\r\n" % target,
    "bad-chunk": b"POST /echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\n" % target,
}
bad = []
for name, req in cases.items():
    resp = raw(target, req)
    if not resp.startswith(b"HTTP/1.1 400"):
        bad.append(name + "=" + repr(resp[:40]))
alive = raw(portal, b"GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n" % portal)
print("pass" if not bad and alive.startswith(b"HTTP/1.1 200") else
      " ".join(bad) + " alive=" + repr(alive[:20]))
PY
)
if [ "$G5_RESULT" = "pass" ]; then
  ok "G5 framing: CL+TE, CL abc, CL -1, bad chunk -> 400; gateway alive"
else
  bad "G5 framing: $G5_RESULT"
fi

# ---------------------------------------------------------------- G6 TLS minimum version
if [ "$TLS_READY" = 1 ]; then
  T11=$(echo | openssl s_client -connect "127.0.0.1:$TLS_PORTAL" -tls1_1 2>&1)
  T12=$(echo | openssl s_client -connect "127.0.0.1:$TLS_PORTAL" -tls1_2 2>&1)
  if ! printf '%s' "$T12" | grep -q "BEGIN CERTIFICATE"; then
    bad "G6 TLS minimum: TLS1.2 handshake failed"
  elif printf '%s' "$T11" | grep -q "BEGIN CERTIFICATE"; then
    bad "G6 TLS minimum: TLS1.1 handshake succeeded"
  elif printf '%s' "$T11" | grep -qi "alert"; then
    ok "G6 TLS minimum: TLS1.1 refused by server, TLS1.2 succeeds"
  else
    skip "G6 TLS minimum: local openssl cannot offer TLS1.1 ($(printf '%s' "$T11" | grep -i error | tail -1))"
  fi
else
  skip "G6 TLS minimum: TLS gateway not ready"
fi

# ---------------------------------------------------------------- G7 portal HTML escaping
curl -s -o "$WORK/portal2.html" "http://127.0.0.1:$GW_PORTAL/"
if ! grep -q '<script>alert(1)' "$WORK/portal2.html" \
   && grep -q '&lt;script&gt;alert(1)&lt;/script&gt;' "$WORK/portal2.html"; then
  ok "G7 portal HTML escaping: script payload escaped in text"
else
  bad "G7 portal HTML escaping: $(grep -o '.\{0,20\}alert(1).\{0,20\}' "$WORK/portal2.html" | head -2 | tr '\n' ' ')"
fi

# ---------------------------------------------------------------- G8 502 body carries no system detail
if [ "$DEAD_CODE" = 502 ] && ! grep -qE 'Connection refused|OSError|errno|Errno' "$WORK/dead.json"; then
  ok "G8 upstream unreachable body: $(cat "$WORK/dead.json")"
else
  bad "G8 upstream unreachable body: $(cat "$WORK/dead.json")"
fi

# ---------------------------------------------------------------- G9 concurrency caps
if [ "$LIMIT_READY" = 1 ]; then
  G9_RESULT=$(python3 - "$GW_LIMIT_TARGET" <<'PY'
import socket
import sys
import time

port = int(sys.argv[1])


def conn(bind):
    sock = socket.socket()
    sock.bind((bind, 0))
    sock.settimeout(3)
    sock.connect(("127.0.0.1", port))
    return sock


def slow(bind):
    sock = conn(bind)
    sock.sendall(b"GET /echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n" % port)
    return sock


def req(bind):
    sock = conn(bind)
    sock.sendall(b"GET /echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n" % port)
    data = b""
    try:
        while True:
            chunk = sock.recv(4096)
            if not chunk:
                break
            data += chunk
            if len(data) > 4096:
                break
    except OSError:
        pass
    sock.close()
    return data.split(b"\r\n", 1)[0]


a = slow("127.0.0.1")
time.sleep(0.2)
same_ip = req("127.0.0.1")
b = slow("127.0.0.2")
time.sleep(0.2)
third = req("127.0.0.3")
a.close()
b.close()
time.sleep(0.5)
alive = req("127.0.0.1")
print("pass" if same_ip.startswith(b"HTTP/1.1 503")
      and third.startswith(b"HTTP/1.1 503")
      and alive.startswith(b"HTTP/1.1 200") else
      "same_ip=%r third=%r alive=%r" % (same_ip, third, alive))
PY
)
  if [ "$G9_RESULT" = "pass" ]; then
    ok "G9 concurrency: per-IP and global caps -> 503, gateway alive"
  else
    bad "G9 concurrency: $G9_RESULT"
  fi
else
  bad "G9 concurrency: limit gateway failed to start"
fi

# ---------------------------------------------------------------- G10 access log
curl -s -o /dev/null -H 'Cookie: secret=COOKIEVALUE' \
  "http://127.0.0.1:$GW_TARGET/echo?token=SHOULD_NOT_LOG"
sleep 0.2
G10_OK=1
grep -q 'srv=portal' "$WORK/gw.log" || G10_OK=0
grep -q 'path=/echo status=200' "$WORK/gw.log" || G10_OK=0
grep '^\[access\]' "$WORK/gw.log" | grep -q '?' && G10_OK=0
grep -q 'SHOULD_NOT_LOG' "$WORK/gw.log" && G10_OK=0
grep -q 'COOKIEVALUE' "$WORK/gw.log" && G10_OK=0
grep -q "$TEST_TOKEN" "$WORK/gw.log" && G10_OK=0
if [ "$G10_OK" = 1 ]; then
  ok "G10 access log: request line without query/token/cookie, portal line present"
else
  bad "G10 access log: $(grep '^\[access\]' "$WORK/gw.log" | tail -3 | tr '\n' ' | ')"
fi

# ---------------------------------------------------------------- G13 bare CR/LF in head
G13_RESULT=$(python3 - "$GW_TARGET" "$REC" <<'PY'
import socket
import sys

port, rec_path = int(sys.argv[1]), sys.argv[2]
with open(rec_path, encoding="utf-8") as fh:
    before = sum(1 for _ in fh)
sock = socket.create_connection(("127.0.0.1", port), timeout=5)
sock.sendall(b"GET /crlf-inject HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nX-Bad: a\nb\r\n\r\n" % port)
sock.settimeout(5)
data = b""
try:
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
except OSError:
    pass
sock.close()
with open(rec_path, encoding="utf-8") as fh:
    after = sum(1 for _ in fh)
print("pass" if data.startswith(b"HTTP/1.1 400") and after == before else
      "resp=%r records_before=%d after=%d" % (data[:30], before, after))
PY
)
if [ "$G13_RESULT" = "pass" ]; then
  ok "G13 bare LF in header value: 400, nothing forwarded upstream"
else
  bad "G13 bare LF in header value: $G13_RESULT"
fi

# ---------------------------------------------------------------- G14 HEAD response
G14_RESULT=$(python3 - "$GW_TARGET" <<'PY'
import socket
import sys
import time

port = int(sys.argv[1])
sock = socket.create_connection(("127.0.0.1", port), timeout=5)
started = time.monotonic()
sock.sendall(b"HEAD / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n" % port)
sock.settimeout(5)
data = b""
try:
    while True:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
except OSError:
    pass
elapsed = time.monotonic() - started
sock.close()
head, _, rest = data.partition(b"\r\n\r\n")
print("pass" if head.startswith(b"HTTP/1.1 200") and rest == b"" and elapsed < 5 else
      "status=%r body_bytes=%d elapsed=%.1f" % (head[:20], len(rest), elapsed))
PY
)
if [ "$G14_RESULT" = "pass" ]; then
  ok "G14 HEAD: immediate 200 with no body"
else
  bad "G14 HEAD: $G14_RESULT"
fi

# ---------------------------------------------------------------- G15 same-origin checks
GW_ORIGIN="http://127.0.0.1:$GW_TARGET"
G15A=$(curl -s -o "$WORK/g15a.json" -w '%{http_code}' -X POST \
  -H "Origin: $GW_ORIGIN" -H 'Content-Type: application/json' -d '{}' \
  "http://127.0.0.1:$GW_TARGET/api/offer")
if [ "$G15A" = 400 ] && grep -q "Unsupported frame rate" "$WORK/g15a.json"; then
  ok "G15a own origin POST: accepted by upstream"
else
  bad "G15a own origin POST: $G15A $(cat "$WORK/g15a.json")"
fi
G15B=$(curl -s -o "$WORK/g15b.json" -w '%{http_code}' -X POST \
  -H 'Origin: https://evil.example' -H 'Content-Type: application/json' -d '{}' \
  "http://127.0.0.1:$GW_TARGET/api/offer")
if [ "$G15B" = 403 ] && grep -q bad_origin "$WORK/g15b.json"; then
  ok "G15b foreign origin POST: 403 bad_origin"
else
  bad "G15b foreign origin POST: $G15B $(cat "$WORK/g15b.json")"
fi
G15C=$(curl -s -o "$WORK/g15c.json" -w '%{http_code}' \
  -H 'Sec-Fetch-Site: cross-site' "http://127.0.0.1:$GW_TARGET/echo")
if [ "$G15C" = 403 ] && grep -q bad_origin "$WORK/g15c.json"; then
  ok "G15c Sec-Fetch-Site cross-site GET: 403 bad_origin"
else
  bad "G15c Sec-Fetch-Site cross-site GET: $G15C $(cat "$WORK/g15c.json")"
fi
G15D1=$(curl -s -o "$WORK/g15d1.json" -w '%{http_code}' \
  -H "Host: evil.example:$GW_TARGET" "http://127.0.0.1:$GW_TARGET/echo")
G15D2=$(curl -s -o "$WORK/g15d2.json" -w '%{http_code}' \
  -H "Host: evil.example:$GW_PORTAL" "http://127.0.0.1:$GW_PORTAL/")
if [ "$G15D1" = 403 ] && grep -q bad_host "$WORK/g15d1.json" \
   && [ "$G15D2" = 403 ] && grep -q bad_host "$WORK/g15d2.json"; then
  ok "G15d bad Host on target and portal: 403 bad_host"
else
  bad "G15d bad Host: target=$G15D1 portal=$G15D2"
fi
G15E=$(curl -s -o "$WORK/g15e.json" -w '%{http_code}' -X POST \
  -H 'Content-Type: application/json' -d '{}' "http://127.0.0.1:$GW_TARGET/api/offer")
if [ "$G15E" = 400 ] && grep -q "Unsupported frame rate" "$WORK/g15e.json"; then
  ok "G15e Origin-less POST (curl): accepted by upstream"
else
  bad "G15e Origin-less POST: $G15E $(cat "$WORK/g15e.json")"
fi

# ---------------------------------------------------------------- G16/G17/G18 startup refusal
start_cfg() { # FILE BIND-JSON CIDRS-JSON PORT
  printf '{"bind_ip": %s, "portal_port": %s, "allow_cidrs": %s, "allow_plain_http": true}\n' \
    "$2" "$4" "$3" > "$1"
}
expect_no_start() { # NAME CFG [ARGS...]
  local name=$1 cfg=$2 safe
  shift 2
  safe=$(printf '%s' "$name" | tr -c 'A-Za-z0-9._-' '_')
  timeout 3 env PYTHONDONTWRITEBYTECODE=1 python3 "$GW" --config "$cfg" "$@" > "$WORK/ns-$safe.log" 2>&1
  local rc=$?
  if [ "$rc" -ne 0 ] && [ "$rc" -ne 124 ]; then
    ok "$name: gateway refused to start (exit $rc)"
  else
    bad "$name: gateway still started (exit $rc)"
  fi
}

start_cfg "$WORK/ns-empty.json" '"127.0.0.1"' '[]' 17600
expect_no_start "G16 empty allow_cidrs" "$WORK/ns-empty.json"
start_cfg "$WORK/ns-any.json" '"127.0.0.1"' '["0.0.0.0/0"]' 17601
expect_no_start "G16 0.0.0.0/0 allow_cidrs" "$WORK/ns-any.json"

start_cfg "$WORK/ns-null.json" 'null' '["127.0.0.1/32"]' 17602
expect_no_start "G17 bind_ip null" "$WORK/ns-null.json"
start_cfg "$WORK/ns-v6.json" '"::"' '["127.0.0.1/32"]' 17603
expect_no_start "G17 bind_ip ::" "$WORK/ns-v6.json"
start_cfg "$WORK/ns-host.json" '"localhost"' '["127.0.0.1/32"]' 17604
expect_no_start "G17 bind_ip localhost" "$WORK/ns-host.json"

printf '{"bind_ip": "127.0.0.1", "portal_port": 17605, "allow_cidrs": ["127.0.0.1/32"], "allow_plain_http": true, "targets": [{"name": "token-foreign", "listen_port": 17606, "upstream_host": "10.144.144.200", "upstream_port": 80, "windows_token": "x"}]}\n' \
  > "$WORK/ns-token.json"
expect_no_start "G18a token target with foreign upstream" "$WORK/ns-token.json"
start_cfg "$WORK/ns-tls-one.json" '"127.0.0.1"' '["127.0.0.1/32"]' 17607
if [ -f "$WORK/cert.pem" ]; then
  expect_no_start "G18b cert without key" "$WORK/ns-tls-one.json" --cert "$WORK/cert.pem"
else
  skip "G18b cert without key: no test certificate"
fi
printf '{"bind_ip": "127.0.0.1", "portal_port": 17608, "allow_cidrs": ["127.0.0.1/32"]}\n' \
  > "$WORK/ns-plain.json"
expect_no_start "G18c plain HTTP without allow_plain_http" "$WORK/ns-plain.json"

# ---------------------------------------------------------------- G19-G23 raw-request hardening
raw_first_line() { # REQ-FILE -> status line of the answer
  python3 - "$GW_TARGET" "$1" <<'PY'
import socket
import sys
port = int(sys.argv[1])
req = open(sys.argv[2], "rb").read()
s = socket.create_connection(("127.0.0.1", port), timeout=8)
s.sendall(req)
data = s.recv(600).decode("latin1")
print(data.split("\r\n", 1)[0])
PY
}
HOSTH="127.0.0.1:${GW_TARGET}"
# written to files: a command substitution would eat the blank line that ends
# the head, and the gateway would wait for it until the read timeout.
printf 'GET / HTTP/1.1\r\nHost: %s\r\nHost: %s\r\nConnection: close\r\n\r\n' "$HOSTH" "$HOSTH" > "$WORK/g19.req"
DUP=$(raw_first_line "$WORK/g19.req")
if echo "$DUP" | grep -q " 403 "; then
  ok "G19 two Host headers are refused ($DUP)"
else
  bad "G19 two Host headers ($DUP)"
fi
# The 400 alone does not discriminate: the stub answers 400 to a well-formed
# POST as well.  The request must never reach the upstream.
n_before=$(wc -l < "$REC")
printf 'POST /api/offer HTTP/1.1\r\nHost: %s\r\nContent-Length: 0005\r\nConnection: close\r\n\r\nhello' "$HOSTH" > "$WORK/g20.req"
CLZ=$(raw_first_line "$WORK/g20.req")
n_after=$(wc -l < "$REC")
if echo "$CLZ" | grep -q " 400 " && [ "$n_after" = "$n_before" ]; then
  ok "G20 Content-Length with leading zeros is refused before forwarding ($CLZ)"
else
  bad "G20 Content-Length with leading zeros ($CLZ, upstream records $n_before->$n_after)"
fi
n_before=$(wc -l < "$REC")
printf 'POST /api/offer HTTP/1.1\r\nHost: %s\r\nTransfer-Encoding: gzip, chunked\r\nConnection: close\r\n\r\n0\r\n\r\n' "$HOSTH" > "$WORK/g21.req"
TEZ=$(raw_first_line "$WORK/g21.req")
n_after=$(wc -l < "$REC")
if echo "$TEZ" | grep -q " 400 " && [ "$n_after" = "$n_before" ]; then
  ok "G21 Transfer-Encoding beyond plain chunked is refused before forwarding ($TEZ)"
else
  bad "G21 Transfer-Encoding gzip, chunked ($TEZ, upstream records $n_before->$n_after)"
fi
# A Host without the port does not name the gateway on a non-default port:
# the check is exact after normalization, so this must be refused.
G22=$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: 127.0.0.1' "http://127.0.0.1:$GW_TARGET/")
if [ "$G22" = "403" ]; then
  ok "G22 Host without the port is refused on a non-default port (403)"
else
  bad "G22 Host without the port (got $G22, want 403)"
fi
curl -s -D "$WORK/g23.hdr" -o /dev/null "http://127.0.0.1:$GW_TARGET/setcookie"
if ! grep -q HIDDEN "$WORK/g23.hdr"; then
  ok "G23 a Set-Cookie hiding a token cookie behind a comma is stripped too"
else
  bad "G23 comma-combined Set-Cookie leaked: $(grep -i '^set-cookie' "$WORK/g23.hdr" | tr -d '\r' | tr '\n' ' ')"
fi

# ---------------------------------------------------------------- 11 win-host real pair
# Opt-in real-pair check against a deployed Windows host. Requires:
#   WIN_TOKEN_FILE    file holding that host's tr_direct token
#   GW_E2E_GW_HOST    an IPv4 address on this host for the gateway to bind
#   GW_E2E_WIN_HOST   the Windows host's IPv4 serving the TailRemote Windows Host on port 7444
#   GW_E2E_CIDR       the overlay CIDR those addresses live in
# Unset variables simply skip this item; every other item stays loopback-only.
if [ -z "${WIN_TOKEN_FILE:-}" ] || [ ! -f "${WIN_TOKEN_FILE:-}" ]; then
  skip "11 win-host pair: WIN_TOKEN_FILE unset or missing"
elif [ -z "${GW_E2E_GW_HOST:-}" ] || [ -z "${GW_E2E_WIN_HOST:-}" ] || [ -z "${GW_E2E_CIDR:-}" ]; then
  skip "11 win-host pair: GW_E2E_GW_HOST / GW_E2E_WIN_HOST / GW_E2E_CIDR unset"
elif ! curl -s -m 3 -o /dev/null "http://${GW_E2E_WIN_HOST}:7444/"; then
  skip "11 win-host pair: http://${GW_E2E_WIN_HOST}:7444 unreachable"
else
  python3 - "$WORK/gw-lw.json" "$WIN_TOKEN_FILE" "$LW_PORTAL" "$LW_TARGET" \
    "$GW_E2E_GW_HOST" "$GW_E2E_WIN_HOST" "$GW_E2E_CIDR" <<'PY'
import json
import sys

out, token_file, portal, target = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
gw_host, win_host, cidr = sys.argv[5], sys.argv[6], sys.argv[7]
token = open(token_file, encoding="utf-8").read().strip()
cfg = {
    "bind_ip": gw_host,
    "portal_port": portal,
    "allow_cidrs": [cidr, "127.0.0.1/32"],
    "allow_plain_http": True,
    "targets": [{
        "name": "win-host",
        "listen_port": target,
        "upstream_host": win_host,
        "upstream_port": 7444,
        "cookie_name": "tr_direct",
        "windows_token": token,
        "inject_helper": False,
    }],
}
with open(out, "w", encoding="utf-8") as fh:
    json.dump(cfg, fh, indent=2)
PY
  chmod 600 "$WORK/gw-lw.json"
  python3 "$GW" --config "$WORK/gw-lw.json" > "$WORK/gw-lw.log" 2>&1 &
  PIDS+=($!)
  if ! wait_url "http://${GW_E2E_GW_HOST}:${LW_PORTAL}/"; then
    skip "11 win-host pair: gateway could not bind ${GW_E2E_GW_HOST}:${LW_PORTAL} ($(tail -1 "$WORK/gw-lw.log"))"
  else
    TOKEN=$(cat "$WIN_TOKEN_FILE")
    printf 'Cookie: tr_direct=%s\n' "$TOKEN" > "$WORK/lw-cookie.hdr"
    chmod 600 "$WORK/lw-cookie.hdr"
    GW_CODE=$(curl -s -m 20 -o "$WORK/gw-body.json" -w '%{http_code}' -X POST \
      -H "Origin: http://${GW_E2E_GW_HOST}:${LW_TARGET}" \
      -H 'Content-Type: application/json' -d '{}' \
      "http://${GW_E2E_GW_HOST}:${LW_TARGET}/api/offer")
    GW_BODY=$(cat "$WORK/gw-body.json")
    CTRL_CODE=$(curl -s -m 10 -o "$WORK/lw-ctrl.json" -w '%{http_code}' -X POST \
      -H "Origin: https://${GW_E2E_GW_HOST}:${LW_TARGET}" -H @"$WORK/lw-cookie.hdr" \
      -H 'Content-Type: application/json' -d '{}' "http://${GW_E2E_WIN_HOST}:7444/api/offer")
    echo "  [11] via gateway: HTTP $GW_CODE ${GW_BODY:0:200}"
    echo "  [11] direct control: HTTP $CTRL_CODE $(head -c 200 "$WORK/lw-ctrl.json")"
    LW_OK=1
    # Positive assertions: the empty-offer probe relayed through the
    # gateway must reach the Windows host VALIDATION layer (HTTP 400
    # 'Unsupported frame rate' - proves Origin rewrite + tr_direct cookie
    # injection bypassed 401/403); the direct page-origin control request
    # must be refused 403 with the action page.
    [ "$GW_CODE" = 400 ] || LW_OK=0
    grep -q "Unsupported frame rate" "$WORK/gw-body.json" || LW_OK=0
    [ "$CTRL_CODE" = 403 ] || LW_OK=0
    grep -q "Open this action from TailRemote" "$WORK/lw-ctrl.json" || LW_OK=0
    if [ "$LW_OK" = 1 ]; then
      ok "11 win-host real-host pair: relayed probe hits host validation (400 fps), direct page-origin 403"
    else
      bad "11 win-host real-host pair"
    fi
  fi
fi

TOTAL=$((PASS + FAIL))
echo "GATEWAY-E2E: $PASS/$TOTAL$([ "$SKIP" -gt 0 ] && echo " (SKIP $SKIP)")"
[ "$FAIL" -eq 0 ]
