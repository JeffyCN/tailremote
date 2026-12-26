#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# ACL-E2E: verify --allow-cidr, --no-token safety guard, /api/auth, and clean shutdown.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${ROOT_DIR}/linux/build"
TRLINUX="${BUILD_DIR}/trlinux"

PORT=18994
DISPLAY_NUM=":88"
STATE="/tmp/trlinux-acl-e2e-$$.json"
WORK="/tmp/acl-e2e-$$"
mkdir -p "${WORK}"

pass=0
total=26

step_ok()   { echo "PASS: $1"; pass=$((pass+1)); }
step_fail() { echo "FAIL: $1"; }

cleanup() {
  "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-a" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-b" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-tok" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-cidr" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-p3" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-p4" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-lf" >/dev/null 2>&1 || true
  "${TRLINUX}" stop --json --state "${STATE}-pers" >/dev/null 2>&1 || true
  rm -rf "${WORK}" "${STATE}" "${STATE}.log" "${STATE}.token" "${STATE}-a" "${STATE}-a.log" "${STATE}-b" "${STATE}-b.log" "${STATE}-tok" "${STATE}-tok.log" "${STATE}-cidr" "${STATE}-cidr.log" "${STATE}-p3" "${STATE}-p3.log" "${STATE}-p4" "${STATE}-p4.log" "${STATE}-lf" "${STATE}-lf.log" "${STATE}-pers" "${STATE}-pers.log" "${STATE}-pers.token"
}
trap cleanup EXIT

# 1) Safety guard: --no-token with --bind 0.0.0.0 and no --allow-cidr MUST fail
"${TRLINUX}" start --json --port "${PORT}" --bind 0.0.0.0 --no-token --display "${DISPLAY_NUM}" --state "${STATE}" > "${WORK}/guard.json" 2>&1
GUARD_RC=$?
if [ "${GUARD_RC}" -ne 0 ] && grep -q "requires --allow-cidr" "${WORK}/guard.json"; then
  step_ok "1) safety guard rejects --no-token on 0.0.0.0 without --allow-cidr"
else
  step_fail "1) safety guard failed (rc=${GUARD_RC}, out=$(cat "${WORK}/guard.json"))"
fi

# 2) CIDR deny: allow only 10.144.144.0/24 while probing from 127.0.0.1 -> HTTP 403
"${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --allow-cidr "10.144.144.0/24" --no-token --display "${DISPLAY_NUM}" --state "${STATE}" > "${WORK}/deny_start.json" 2>&1
sleep 0.4
DENY_CODE=$(curl -s -o "${WORK}/deny_body.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PORT}/api/status" 2>/dev/null)
"${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
sleep 0.3
if [ "${DENY_CODE}" = "403" ] && grep -q "cidr_denied" "${WORK}/deny_body.json"; then
  step_ok "2) CIDR allowlist blocks non-matching client IP with 403"
else
  step_fail "2) CIDR deny failed (http=${DENY_CODE}, body=$(cat "${WORK}/deny_body.json" 2>/dev/null))"
fi

# 3) CIDR allow + --no-token: 127.0.0.1/32 allowed without token
"${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --allow-cidr "10.144.144.0/24,127.0.0.1/32" --no-token --display "${DISPLAY_NUM}" --state "${STATE}" > "${WORK}/allow_start.json" 2>&1
ALLOW_CODE=$(curl -s -o "${WORK}/allow_status.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PORT}/api/status" 2>/dev/null)
if [ "${ALLOW_CODE}" = "200" ] && grep -q '"ok":true' "${WORK}/allow_status.json"; then
  step_ok "3) CIDR allowlist permits 127.0.0.1 in --no-token mode (GET /api/status 200)"
else
  step_fail "3) CIDR allow failed (http=${ALLOW_CODE})"
fi

# 4) Clipboard GET/POST works without token in --no-token mode
CLIP_POST=$(curl -s -o "${WORK}/clip_post.json" -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -d '{"text":"acl-lan-ok"}' "http://127.0.0.1:${PORT}/api/clipboard" 2>/dev/null)
CLIP_GET=$(curl -s -o "${WORK}/clip_get.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PORT}/api/clipboard" 2>/dev/null)
if [ "${CLIP_POST}" = "200" ] && [ "${CLIP_GET}" = "200" ] && grep -q "acl-lan-ok" "${WORK}/clip_get.json"; then
  step_ok "4) /api/clipboard GET+POST succeeds without token in --no-token mode"
else
  step_fail "4) clipboard no-token failed (post=${CLIP_POST}, get=${CLIP_GET})"
fi

"${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
sleep 0.3

# 5) Token mode + POST /api/auth sets tr_token cookie
"${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --token "secret-acl-tok" --display "${DISPLAY_NUM}" --state "${STATE}" > "${WORK}/tok_start.json" 2>&1
AUTH_BAD=$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -d '{"token":"wrong"}' "http://127.0.0.1:${PORT}/api/auth" 2>/dev/null)
AUTH_OK=$(curl -s -D "${WORK}/auth_hdrs.txt" -o /dev/null -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -d '{"token":"secret-acl-tok"}' "http://127.0.0.1:${PORT}/api/auth" 2>/dev/null)
if [ "${AUTH_BAD}" = "401" ] && [ "${AUTH_OK}" = "200" ] && grep -qi "Set-Cookie: tr_token=secret-acl-tok" "${WORK}/auth_hdrs.txt"; then
  step_ok "5) POST /api/auth rejects bad token (401) and sets tr_token cookie (200)"
else
  step_fail "5) POST /api/auth failed (bad=${AUTH_BAD}, ok=${AUTH_OK})"
fi

# 6) Clean stop, no residue
"${TRLINUX}" stop --json --state "${STATE}" > "${WORK}/stop.json" 2>&1 || true
sleep 0.4
DEAD_CODE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 1 "http://127.0.0.1:${PORT}/api/status" 2>/dev/null)
if [ "${DEAD_CODE}" = "000" ] && [ ! -f "${STATE}" ]; then
  step_ok "6) clean shutdown with zero residue"
else
  step_fail "6) stop residue (http=${DEAD_CODE}, state_exists=$(test -f "${STATE}" && echo yes || echo no))"
fi

# 7) Safety guard: --no-token with /0 allowlist entry MUST fail (exit 2) and leave no process
"${TRLINUX}" start --json --port "${PORT}" --bind 0.0.0.0 --no-token --allow-cidr "0.0.0.0/0" --display "${DISPLAY_NUM}" --state "${STATE}" > "${WORK}/guard0.json" 2>&1
GUARD0_RC=$?
sleep 0.2
# no process should be left behind; state file must not exist as a running instance
RESIDUE_PID=""
if [ -f "${STATE}" ]; then
  RESIDUE_PID=$(python3 -c "import json; print(json.load(open('${STATE}'))['pid'])" 2>/dev/null || true)
fi
STILL_ALIVE=no
if [ -n "${RESIDUE_PID}" ] && kill -0 "${RESIDUE_PID}" 2>/dev/null; then
  STILL_ALIVE=yes
  kill "${RESIDUE_PID}" 2>/dev/null || true
fi
if [ "${GUARD0_RC}" -eq 2 ] && grep -q "refuses a /0 allowlist entry" "${WORK}/guard0.json" && [ "${STILL_ALIVE}" = "no" ]; then
  step_ok "7) --no-token rejects /0 allowlist entry (exit 2, no residue)"
else
  step_fail "7) /0 guard failed (rc=${GUARD0_RC}, alive=${STILL_ALIVE}, out=$(cat "${WORK}/guard0.json"))"
fi

# 8) T1: invalid --bind literal is rejected (exit 2) and leaves no listener
BAD_PORT=19020
"${TRLINUX}" start --json --port "${BAD_PORT}" --bind "not-an-ip" --token "tok8" --display ":100" --state "${STATE}" > "${WORK}/badbind.json" 2>&1
BADBIND_RC=$?
sleep 0.2
BADBIND_LISTEN=$(ss -ltn 2>/dev/null | grep ":${BAD_PORT} " || true)
BADBIND_PID=""
if [ -f "${STATE}" ]; then BADBIND_PID=$(python3 -c "import json; print(json.load(open('${STATE}'))['pid'])" 2>/dev/null || true); fi
BADBIND_ALIVE=no
if [ -n "${BADBIND_PID}" ] && kill -0 "${BADBIND_PID}" 2>/dev/null; then BADBIND_ALIVE=yes; kill "${BADBIND_PID}" 2>/dev/null || true; fi
if [ "${BADBIND_RC}" -eq 2 ] && [ -z "${BADBIND_LISTEN}" ] && [ "${BADBIND_ALIVE}" = "no" ]; then
  step_ok "8) invalid --bind literal rejected (exit 2, no listener, no residue)"
else
  step_fail "8) invalid --bind (rc=${BADBIND_RC}, listen=${BADBIND_LISTEN}, alive=${BADBIND_ALIVE}, out=$(cat "${WORK}/badbind.json"))"
fi

# 9) T1: malformed --bind like 10.144.144.l19 is rejected (exit 2)
"${TRLINUX}" start --json --port "${BAD_PORT}" --bind "10.144.144.l19" --token "tok9" --display ":100" --state "${STATE}" > "${WORK}/badbind2.json" 2>&1
BADBIND2_RC=$?
sleep 0.2
BADBIND2_LISTEN=$(ss -ltn 2>/dev/null | grep ":${BAD_PORT} " || true)
if [ "${BADBIND2_RC}" -eq 2 ] && [ -z "${BADBIND2_LISTEN}" ]; then
  step_ok "9) malformed --bind 10.144.144.l19 rejected (exit 2, no listener)"
else
  step_fail "9) malformed --bind (rc=${BADBIND2_RC}, listen=${BADBIND2_LISTEN}, out=$(cat "${WORK}/badbind2.json"))"
fi

# 10) T2: token mode - /api/status,/status,/api/debug,/api/sessions/abc/stats require token
T10_PORT=19021
"${TRLINUX}" start --json --port "${T10_PORT}" --bind 127.0.0.1 --token "tok10" --display ":101" --state "${STATE}-tok" > "${WORK}/t10_start.json" 2>&1
sleep 0.4
ST1=$(curl -s -o "${WORK}/t10_s1.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${T10_PORT}/api/status" 2>/dev/null)
ST2=$(curl -s -o "${WORK}/t10_s2.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${T10_PORT}/status" 2>/dev/null)
ST3=$(curl -s -o "${WORK}/t10_s3.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${T10_PORT}/api/debug" 2>/dev/null)
ST4=$(curl -s -o "${WORK}/t10_s4.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${T10_PORT}/api/sessions/abc/stats" 2>/dev/null)
AUTHQ=$(python3 - <<'PY' "${WORK}/t10_s1.json" "${WORK}/t10_s2.json" "${WORK}/t10_s3.json" "${WORK}/t10_s4.json"
import json,sys
ok=True
for p in sys.argv[1:]:
    try:
        d=json.load(open(p))
        if not d.get('authRequired'): ok=False
    except Exception:
        ok=False
print('yes' if ok else 'no')
PY
)
if [ "${ST1}" = "401" ] && [ "${ST2}" = "401" ] && [ "${ST3}" = "401" ] && [ "${ST4}" = "401" ] && [ "${AUTHQ}" = "yes" ]; then
  step_ok "10) token mode: GET /api/status,/status,/api/debug,/api/sessions/abc/stats -> 401 authRequired without creds"
else
  step_fail "10) unauth GETs not 401 (s1=${ST1} s2=${ST2} s3=${ST3} s4=${ST4} authRequired=${AUTHQ})"
fi

# 11) T2: with cookie/token these 200; ?token= sets cookie; unknown /api/nope unauth -> 401
C1=$(curl -s -o "${WORK}/t11_c1.json" -w '%{http_code}' --max-time 2 -H "X-Auth-Token: tok10" "http://127.0.0.1:${T10_PORT}/api/status" 2>/dev/null)
C2=$(curl -s -D "${WORK}/t11_qhdr.txt" -o "${WORK}/t11_q.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${T10_PORT}/api/status?token=tok10" 2>/dev/null)
C3=$(curl -s -o "${WORK}/t11_nope.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${T10_PORT}/api/nope" 2>/dev/null)
if [ "${C1}" = "200" ] && [ "${C2}" = "200" ] && grep -qi "Set-Cookie: tr_token=tok10" "${WORK}/t11_qhdr.txt" && [ "${C3}" = "401" ]; then
  step_ok "11) token mode: cookie/header ok (200), ?token sets cookie, unknown /api/nope unauth -> 401"
else
  step_fail "11) token auth details failed (c1=${C1} c2=${C2} c3=${C3} cookie=$(grep -ci 'Set-Cookie: tr_token=tok10' "${WORK}/t11_qhdr.txt" 2>/dev/null || echo 0))"
fi
"${TRLINUX}" stop --json --state "${STATE}-tok" >/dev/null 2>&1 || true
sleep 0.3

# 12) T6: same-port second instance must fail to start (A stays up)
T12_PORT=19022
"${TRLINUX}" start --json --port "${T12_PORT}" --bind 127.0.0.1 --token "tok12" --display ":102" --state "${STATE}-a" > "${WORK}/t12_a.json" 2>&1
sleep 0.4
A_OK=$(curl -s -o "${WORK}/t12_a_status.json" -w '%{http_code}' --max-time 2 -H "X-Auth-Token: tok12" "http://127.0.0.1:${T12_PORT}/api/status" 2>/dev/null)
"${TRLINUX}" start --json --port "${T12_PORT}" --bind 127.0.0.1 --token "tok12b" --display ":103" --state "${STATE}-b" > "${WORK}/t12_b.json" 2>&1
B_RC=$?
sleep 0.2
A_STILL=$(curl -s -o "${WORK}/t12_a_still.json" -w '%{http_code}' --max-time 2 -H "X-Auth-Token: tok12" "http://127.0.0.1:${T12_PORT}/api/status" 2>/dev/null)
B_LOG_OK=no
if grep -qi "bind" "${STATE}-b.log" 2>/dev/null || grep -qi "bind" "${WORK}/t12_b.json" 2>/dev/null; then B_LOG_OK=yes; fi
if [ "${A_OK}" = "200" ] && [ "${B_RC}" -ne 0 ] && [ "${B_LOG_OK}" = "yes" ] && [ "${A_STILL}" = "200" ]; then
  step_ok "12) same-port second instance fails to start (bind error logged), A still serves"
else
  step_fail "12) same-port conflict (A=${A_OK} Brc=${B_RC} Blog=${B_LOG_OK} A2=${A_STILL})"
fi
"${TRLINUX}" stop --json --state "${STATE}-a" >/dev/null 2>&1 || true
"${TRLINUX}" stop --json --state "${STATE}-b" >/dev/null 2>&1 || true
sleep 0.2

# 13/14) T7: real non-loopback source CIDR deny/allow using this host's EasyTier address
ET_IP=$(ip -4 -o addr show 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | grep -v '^127\.' | grep -v '^169\.254\.' | head -1)
skip=0
if [ -z "${ET_IP}" ]; then
  echo "SKIP: 13) no non-loopback local address (cannot test real non-loopback CIDR deny)"
  echo "SKIP: 14) no non-loopback local address (cannot test real non-loopback CIDR allow)"
  skip=2
else
  ET24=$(echo "${ET_IP}" | awk -F. '{print $1"."$2"."$3".0/24"}')
  # 13) bind ET_IP, allow only 127.0.0.1/32 -> request via ET_IP gets 403
  "${TRLINUX}" start --json --port 19023 --bind "${ET_IP}" --allow-cidr "127.0.0.1/32" --no-token --display ":104" --state "${STATE}-cidr" > "${WORK}/t13_start.json" 2>&1
  sleep 0.4
  T13_CODE=$(curl -s -o "${WORK}/t13_body.json" -w '%{http_code}' --max-time 2 "http://${ET_IP}:19023/api/status" 2>/dev/null)
  "${TRLINUX}" stop --json --state "${STATE}-cidr" >/dev/null 2>&1 || true
  sleep 0.2
  if [ "${T13_CODE}" = "403" ] && grep -q "cidr_denied" "${WORK}/t13_body.json"; then
    step_ok "13) real non-loopback source ${ET_IP} denied by 127.0.0.1/32 allowlist (403 cidr_denied)"
  else
    step_fail "13) real-source CIDR deny failed (ip=${ET_IP} http=${T13_CODE} body=$(cat "${WORK}/t13_body.json" 2>/dev/null))"
  fi

  # 14) allow the /24 containing ET_IP -> request via ET_IP gets 200
  "${TRLINUX}" start --json --port 19024 --bind "${ET_IP}" --allow-cidr "${ET24}" --no-token --display ":105" --state "${STATE}-cidr" > "${WORK}/t14_start.json" 2>&1
  sleep 0.4
  T14_CODE=$(curl -s -o "${WORK}/t14_body.json" -w '%{http_code}' --max-time 2 "http://${ET_IP}:19024/api/status" 2>/dev/null)
  "${TRLINUX}" stop --json --state "${STATE}-cidr" >/dev/null 2>&1 || true
  sleep 0.2
  if [ "${T14_CODE}" = "200" ] && grep -q '"ok":true' "${WORK}/t14_body.json"; then
    step_ok "14) real non-loopback source ${ET_IP} allowed by ${ET24} (200)"
  else
    step_fail "14) real-source CIDR allow failed (ip=${ET_IP} cidr=${ET24} http=${T14_CODE})"
  fi
fi


# 15-19) P3: Host/Origin/Sec-Fetch-Site validation
P3_PORT=19040
"${TRLINUX}" start --json --port "${P3_PORT}" --bind 127.0.0.1 --allow-cidr "127.0.0.1/32" --no-token --display ":107" --state "${STATE}-p3" > "${WORK}/p3_start.json" 2>&1
sleep 0.4
# 15) POST + evil Origin -> 403 bad_origin
P15=$(curl -s -o "${WORK}/p15.json" -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -H 'Origin: https://evil.example' -d '{"type":"offer","sdp":"v=0\r\n"}' "http://127.0.0.1:${P3_PORT}/api/offer" 2>/dev/null)
if [ "${P15}" = "403" ] && grep -q '"bad_origin"' "${WORK}/p15.json"; then step_ok "15) P3 POST evil Origin -> 403 bad_origin"; else step_fail "15) P3 evil Origin (http=${P15} body=$(cat ${WORK}/p15.json))"; fi
# 16) POST + Sec-Fetch-Site: cross-site -> 403 bad_origin
P16=$(curl -s -o "${WORK}/p16.json" -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -H 'Sec-Fetch-Site: cross-site' -d '{"text":"x"}' "http://127.0.0.1:${P3_PORT}/api/clipboard" 2>/dev/null)
if [ "${P16}" = "403" ] && grep -q '"bad_origin"' "${WORK}/p16.json"; then step_ok "16) P3 Sec-Fetch-Site cross-site -> 403 bad_origin"; else step_fail "16) P3 cross-site (http=${P16} body=$(cat ${WORK}/p16.json))"; fi
# 17) GET + bad Host -> 403 bad_host
P17=$(curl -s -o "${WORK}/p17.json" -w '%{http_code}' --max-time 2 -H 'Host: evil.example' "http://127.0.0.1:${P3_PORT}/api/status" 2>/dev/null)
if [ "${P17}" = "403" ] && grep -q '"bad_host"' "${WORK}/p17.json"; then step_ok "17) P3 bad Host -> 403 bad_host"; else step_fail "17) P3 bad host (http=${P17} body=$(cat ${WORK}/p17.json))"; fi
# 18) same-origin POST (Origin == http://127.0.0.1:<port>) passes origin check
P18=$(curl -s -o "${WORK}/p18.json" -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -H "Origin: http://127.0.0.1:${P3_PORT}" -d '{"text":"p3ok"}' "http://127.0.0.1:${P3_PORT}/api/clipboard" 2>/dev/null)
if [ "${P18}" = "200" ]; then step_ok "18) P3 same-origin POST passes origin check (200)"; else step_fail "18) P3 same-origin (http=${P18} body=$(cat ${WORK}/p18.json))"; fi
# 19) no Origin/Sec-Fetch POST (curl/non-browser) passes
P19=$(curl -s -o "${WORK}/p19.json" -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -d '{"text":"p3curl"}' "http://127.0.0.1:${P3_PORT}/api/clipboard" 2>/dev/null)
if [ "${P19}" = "200" ]; then step_ok "19) P3 POST without Origin/Sec-Fetch passes (non-browser)"; else step_fail "19) P3 no-origin (http=${P19} body=$(cat ${WORK}/p19.json))"; fi
"${TRLINUX}" stop --json --state "${STATE}-p3" >/dev/null 2>&1 || true
sleep 0.2

# 20) P4: cookie check scans all same-name items (WRONG first, real second) -> 200
P4_PORT=19041
"${TRLINUX}" start --json --port "${P4_PORT}" --bind 127.0.0.1 --token "tokp4" --display ":108" --state "${STATE}-p4" > "${WORK}/p4_start.json" 2>&1
sleep 0.4
P20=$(curl -s -o "${WORK}/p20.json" -w '%{http_code}' --max-time 2 -H 'Cookie: tr_token=WRONG; tr_token=tokp4' "http://127.0.0.1:${P4_PORT}/api/status" 2>/dev/null)
if [ "${P20}" = "200" ] && grep -q '"ok":true' "${WORK}/p20.json"; then step_ok "20) P4 cookie scans all same-name items (WRONG then real) -> 200"; else step_fail "20) P4 cookie (http=${P20} body=$(cat ${WORK}/p20.json | head -c 120))"; fi
"${TRLINUX}" stop --json --state "${STATE}-p4" >/dev/null 2>&1 || true
sleep 0.2

# 21) LAN --no-token + CIDR: authMode=="none" and GET / inlines __trInitialStatus
LF_PORT=19042
"${TRLINUX}" start --json --port "${LF_PORT}" --bind 127.0.0.1 --allow-cidr "127.0.0.1/32" --no-token --web-root "${ROOT_DIR}/web" --display ":109" --state "${STATE}-lf" > "${WORK}/p21_start.json" 2>&1
sleep 0.4
P21_ST=$(curl -s -o "${WORK}/p21_st.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${LF_PORT}/api/status" 2>/dev/null)
P21_HTML=$(curl -s -o "${WORK}/p21_idx.html" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${LF_PORT}/" 2>/dev/null)
if [ "${P21_ST}" = "200" ] && grep -q '"authMode":"none"' "${WORK}/p21_st.json" && [ "${P21_HTML}" = "200" ] && grep -q 'window.__trInitialStatus=' "${WORK}/p21_idx.html"; then
  step_ok "21) LAN --no-token+CIDR exposes authMode=none and inlines __trInitialStatus"
else
  step_fail "21) LAN inline/authMode failed (st=${P21_ST} html=${P21_HTML})"
fi
"${TRLINUX}" stop --json --state "${STATE}-lf" >/dev/null 2>&1 || true
sleep 0.2

# 22-26) Token mode: no unauth inline leak, Max-Age + sliding renewal, persisted token, one-time ?key=
PERS_PORT=19043
rm -f "${STATE}-pers" "${STATE}-pers.token"
"${TRLINUX}" start --json --port "${PERS_PORT}" --bind 127.0.0.1 --web-root "${ROOT_DIR}/web" --display ":110" --state "${STATE}-pers" > "${WORK}/p22_start1.json" 2>&1
sleep 0.4
TOK_PERS1=$(python3 -c "import json; print(json.load(open('${STATE}-pers'))['token'])" 2>/dev/null || true)

# 22) Must-fail: unauthenticated GET / in token mode MUST NOT inline __trInitialStatus
P22_HTML=$(curl -s -o "${WORK}/p22_idx.html" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PERS_PORT}/" 2>/dev/null)
P22_ST=$(curl -s -o "${WORK}/p22_st.json" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PERS_PORT}/api/status" 2>/dev/null)
if [ "${P22_HTML}" = "200" ] && ! grep -q 'window.__trInitialStatus=' "${WORK}/p22_idx.html" && [ "${P22_ST}" = "401" ] && grep -q '"authRequired":true' "${WORK}/p22_st.json"; then
  step_ok "22) token mode: unauth GET / omits __trInitialStatus and /api/status returns 401 authRequired"
else
  step_fail "22) unauth inline/401 check failed (html=${P22_HTML} st=${P22_ST})"
fi

# 23) POST /api/auth sets Max-Age=2592000 cookie; GET /api/status with cookie renews Max-Age
P23_AUTH=$(curl -s -D "${WORK}/p23_ahdr.txt" -o /dev/null -w '%{http_code}' --max-time 2 -X POST -H 'Content-Type: application/json' -d "{\"token\":\"${TOK_PERS1}\"}" "http://127.0.0.1:${PERS_PORT}/api/auth" 2>/dev/null)
P23_REN=$(curl -s -D "${WORK}/p23_rhdr.txt" -o "${WORK}/p23_st.json" -w '%{http_code}' --max-time 2 -H "Cookie: tr_token=${TOK_PERS1}" "http://127.0.0.1:${PERS_PORT}/api/status" 2>/dev/null)
if [ "${P23_AUTH}" = "200" ] && grep -qi "Max-Age=2592000" "${WORK}/p23_ahdr.txt" && [ "${P23_REN}" = "200" ] && grep -qi "Max-Age=2592000" "${WORK}/p23_rhdr.txt" && grep -q '"authMode":"token"' "${WORK}/p23_st.json"; then
  step_ok "23) token mode: Set-Cookie carries Max-Age=2592000 and renews on /api/status"
else
  step_fail "23) Max-Age/renewal failed (auth=${P23_AUTH} ren=${P23_REN})"
fi

# 24) Persisted auto-token survives stop + restart with mode 0600
"${TRLINUX}" stop --json --state "${STATE}-pers" >/dev/null 2>&1 || true
sleep 0.3
"${TRLINUX}" start --json --port "${PERS_PORT}" --bind 127.0.0.1 --web-root "${ROOT_DIR}/web" --display ":110" --state "${STATE}-pers" > "${WORK}/p24_start2.json" 2>&1
sleep 0.4
TOK_PERS2=$(python3 -c "import json; print(json.load(open('${STATE}-pers'))['token'])" 2>/dev/null || true)
TOK_MODE=$(stat -c '%a' "${STATE}-pers.token" 2>/dev/null || true)
P24_ST=$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 -H "Cookie: tr_token=${TOK_PERS1}" "http://127.0.0.1:${PERS_PORT}/api/status" 2>/dev/null)
if [ -n "${TOK_PERS1}" ] && [ "${TOK_PERS1}" = "${TOK_PERS2}" ] && [ "${TOK_MODE}" = "600" ] && [ "${P24_ST}" = "200" ]; then
  step_ok "24) auto-generated token persists (0600) across restart and preserves cookies"
else
  step_fail "24) token persistence failed (same=$(test "${TOK_PERS1}" = "${TOK_PERS2}" && echo yes || echo no) mode=${TOK_MODE} st=${P24_ST})"
fi

# 25) One-time ?key= ticket works once (sets cookie + inlines status) and fails on replay
P25_MINT=$(curl -s -o "${WORK}/p25_mint.json" -w '%{http_code}' --max-time 2 -X POST -H "X-Auth-Token: ${TOK_PERS2}" "http://127.0.0.1:${PERS_PORT}/api/auth/ticket" 2>/dev/null)
OTK=$(python3 -c "import json; print(json.load(open('${WORK}/p25_mint.json')).get('key',''))" 2>/dev/null || true)
P25_USE1=$(curl -s -D "${WORK}/p25_h1.txt" -o "${WORK}/p25_b1.html" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PERS_PORT}/?key=${OTK}" 2>/dev/null)
P25_USE2=$(curl -s -D "${WORK}/p25_h2.txt" -o "${WORK}/p25_b2.html" -w '%{http_code}' --max-time 2 "http://127.0.0.1:${PERS_PORT}/?key=${OTK}" 2>/dev/null)
if [ "${P25_MINT}" = "200" ] && [ "${#OTK}" -eq 32 ] && [ "${P25_USE1}" = "200" ] && grep -qi "Set-Cookie: tr_token=${TOK_PERS2}" "${WORK}/p25_h1.txt" && grep -q 'window.__trInitialStatus=' "${WORK}/p25_b1.html" && [ "${P25_USE2}" = "200" ] && ! grep -qi "Set-Cookie: tr_token=" "${WORK}/p25_h2.txt" && ! grep -q 'window.__trInitialStatus=' "${WORK}/p25_b2.html"; then
  step_ok "25) one-time ?key= ticket exchanges once into cookie+inline status and rejects replay"
else
  step_fail "25) ticket flow failed (mint=${P25_MINT} len=${#OTK} u1=${P25_USE1} u2=${P25_USE2})"
fi

# 26) Must-fail: unauthenticated POST /api/auth/ticket returns 401
P26_CODE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 -X POST "http://127.0.0.1:${PERS_PORT}/api/auth/ticket" 2>/dev/null)
if [ "${P26_CODE}" = "401" ]; then
  step_ok "26) unauthenticated POST /api/auth/ticket rejected with 401"
else
  step_fail "26) unauthenticated ticket mint returned ${P26_CODE}"
fi
"${TRLINUX}" stop --json --state "${STATE}-pers" >/dev/null 2>&1 || true
rm -f "${STATE}-pers.token"
sleep 0.2

echo "ACL-E2E: ${pass}/${total} (skip=${skip})"
if [ "$((pass + skip))" -ne "${total}" ]; then exit 1; fi
exit 0
