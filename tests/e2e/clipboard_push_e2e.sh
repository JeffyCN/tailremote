#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
set -euo pipefail

# CLIPPUSH-E2E: runtime tests for P5 clipboard push (host -> DC).
# Uses ime_dcpeer (built) with DCPEER_RECV_LOG to record received DC messages.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
LINUX_DIR="${ROOT_DIR}/linux"
BUILD_DIR="${LINUX_DIR}/build"
TRLINUX="${BUILD_DIR}/trlinux"
PEER="${BUILD_DIR}/ime_dcpeer"
XSEL="${BUILD_DIR}/xsel_probe"
OWN_NONTEXT_SRC="${SCRIPT_DIR}/own_nontext.c"
OWN_NONTEXT="${BUILD_DIR}/own_nontext"

PORT=19070
DISPLAY_NUM=":120"
STATE="/tmp/trlinux-clippush-e2e-$$.json"
WORK="/tmp/trlinux-clippush-e2e-$$.work"

pass=0
fail=0
total=10

cleanup() {
  "${TRLINUX}" stop --json --state "${STATE}" >/dev/null 2>&1 || true
  if [ -n "${XVFB_PID:-}" ]; then kill "${XVFB_PID}" >/dev/null 2>&1 || true; fi
  if [ -n "${PEER_PID:-}" ]; then kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; fi
  if [ -n "${PEER_PID2:-}" ]; then kill "${PEER_PID2}" >/dev/null 2>&1 || true; wait "${PEER_PID2}" 2>/dev/null || true; fi
  if [ -n "${OWN_PID:-}" ]; then kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; fi
  rm -rf "${WORK}" "${STATE}" "${STATE}.log"
}
trap cleanup EXIT

step_ok() { pass=$((pass + 1)); echo "PASS: $1"; }
step_fail() { fail=$((fail + 1)); echo "FAIL: $1"; }

need_bin() {
  if [ ! -x "$1" ]; then echo "SKIP: missing $1"; echo "CLIPPUSH-E2E: ${pass}/${total} (skip=1)"; exit 0; fi
}
need_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then echo "SKIP: missing command $1"; echo "CLIPPUSH-E2E: ${pass}/${total} (skip=1)"; exit 0; fi
}

need_bin "${TRLINUX}"; need_bin "${PEER}"; need_bin "${XSEL}"
need_cmd Xvfb; need_cmd curl; need_cmd python3; need_cmd cc

# wait until the host itself reports this text on its clipboard (its reader may
# need a moment after the owner changes; connecting a viewer before that point
# makes the push race the read)
wait_host_text() {
  python3 - "$1" "$PORT" <<'PY'
import json, sys, time, urllib.request
want, port = sys.argv[1], int(sys.argv[2])
deadline = time.time() + 6
while time.time() < deadline:
    try:
        doc = json.loads(urllib.request.urlopen(
            "http://127.0.0.1:%d/api/clipboard" % port, timeout=2).read())
        if doc.get("text") == want:
            sys.exit(0)
    except Exception:
        pass
    time.sleep(0.1)
sys.exit(1)
PY
}

mkdir -p "${WORK}"
cc -O2 -Wall -Wextra -o "${OWN_NONTEXT}" "${OWN_NONTEXT_SRC}" -lX11
cat > "${WORK}/own_text.c" << 'C2'
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc,char**argv){
  const char *dname=argc>1?argv[1]:":0"; const char *path=argc>2?argv[2]:""; int hold=argc>3?atoi(argv[3]):10;
  FILE *f=fopen(path,"rb"); if(!f) return 2; fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  char *buf=(char*)malloc((size_t)n+1); if(!buf) return 3; fread(buf,1,(size_t)n,f); fclose(f); buf[n]='\0';
  Display *dpy=XOpenDisplay(dname); if(!dpy) return 4;
  Window win=XCreateSimpleWindow(dpy,DefaultRootWindow(dpy),0,0,1,1,0,0,0);
  Atom clipboard=XInternAtom(dpy,"CLIPBOARD",False);
  Atom utf8=XInternAtom(dpy,"UTF8_STRING",False);
  Atom targets=XInternAtom(dpy,"TARGETS",False);
  Atom plain=XInternAtom(dpy,"text/plain;charset=UTF-8",False);
  XSetSelectionOwner(dpy,clipboard,win,CurrentTime); XFlush(dpy);
  printf("OWN_TEXT_READY\n"); fflush(stdout);
  int elapsed=0; while(elapsed<hold*10){ while(XPending(dpy)>0){ XEvent ev; XNextEvent(dpy,&ev); if(ev.type==SelectionRequest){ XSelectionRequestEvent *req=&ev.xselectionrequest; XSelectionEvent reply; memset(&reply,0,sizeof(reply)); reply.type=SelectionNotify; reply.display=req->display; reply.requestor=req->requestor; reply.selection=req->selection; reply.target=req->target; reply.time=req->time; reply.property=(req->property==None)?req->target:req->property; if(req->target==targets){ Atom list[4]; list[0]=targets; list[1]=utf8; list[2]=plain; list[3]=XA_STRING; XChangeProperty(dpy,req->requestor,reply.property,XA_ATOM,32,PropModeReplace,(unsigned char*)list,4);} else if(req->target==utf8||req->target==plain){ XChangeProperty(dpy,req->requestor,reply.property,utf8,8,PropModeReplace,(unsigned char*)buf,(int)n);} else { reply.property=None;} XSendEvent(dpy,req->requestor,False,0,(XEvent*)&reply); XFlush(dpy);} } usleep(100000); elapsed++; }
  XSetSelectionOwner(dpy,clipboard,None,CurrentTime); XFlush(dpy);
  free(buf); XCloseDisplay(dpy); return 0; }
C2
cc -O2 -Wall -Wextra -o "${WORK}/own_text" "${WORK}/own_text.c" -lX11

Xvfb "${DISPLAY_NUM}" -screen 0 1280x720x24 -nolisten tcp >/dev/null 2>&1 &
XVFB_PID=$!
sleep 1
export DISPLAY="${DISPLAY_NUM}"

"${TRLINUX}" start --json --port "${PORT}" --bind 127.0.0.1 --allow-cidr 127.0.0.1/32 --no-token --display "${DISPLAY_NUM}" --state "${STATE}" > "${WORK}/start.json" 2>&1
sleep 0.5

wait_lines() { local file="$1" want="$2" timeout_ms="$3" elapsed=0; while [ $elapsed -lt $timeout_ms ]; do local n=0; [ -f "$file" ] && n=$(wc -l < "$file" 2>/dev/null | tr -d ' '); [ -z "$n" ] && n=0; if [ "$n" -ge "$want" ]; then return 0; fi; sleep 0.1; elapsed=$((elapsed+100)); done; return 1; }
count_lines() { local f="$1"; if [ -f "$f" ]; then wc -l < "$f" 2>/dev/null | tr -d ' '; else echo 0; fi; }

connect_peer() {
  local name="$1" recv="$2" offer="$3" answer="$4" log="$5" actions="$6"
  cat > "${actions}" <<'EOF'
WAIT 60000
EOF
  rm -f "${recv}" "${offer}" "${answer}"
  DCPEER_RECV_LOG="${recv}" "${PEER}" "${offer}" "${answer}" "${actions}" > "${log}" 2>&1 &
  local pid=$!
  echo "$pid"
  for i in $(seq 1 100); do [ -s "${offer}" ] && break; sleep 0.1; done
  if [ ! -s "${offer}" ]; then echo "NO_OFFER" >&2; return 1; fi
  python3 - "${offer}" "${WORK}/${name}_post.json" <<'PY'
import json,sys
sdp=open(sys.argv[1]).read()
open(sys.argv[2],'w').write(json.dumps({'type':'offer','sdp':sdp}))
PY
  curl -sS --max-time 10 -H 'Content-Type: application/json' --data-binary "@${WORK}/${name}_post.json" "http://127.0.0.1:${PORT}/api/offer" > "${WORK}/${name}_resp.json" 2>&1 || true
  python3 - "${answer}" "${WORK}/${name}_resp.json" <<'PY'
import json,sys
raw=open(sys.argv[2]).read()
try: sdp=json.loads(raw).get('sdp','')
except: sdp=''
open(sys.argv[1],'w').write(sdp)
PY
  for i in $(seq 1 100); do grep -q "CONNECTED" "${log}" 2>/dev/null && break; sleep 0.1; done
  sleep 0.5
}

# Connect peer A
PEER_PID=$(connect_peer A "${WORK}/recv_a.txt" "${WORK}/offer_a.sdp" "${WORK}/answer_a.sdp" "${WORK}/peer_a.log" "${WORK}/actions_a.txt")
sleep 0.5

# (1) external clipboard change -> clipboard-text byte-equal
TEXT1='hello-p5-stage3-plain'
"${XSEL}" own "${TEXT1}" 10 >/dev/null 2>&1 &
OWN_PID=$!
sleep 0.5
if wait_lines "${WORK}/recv_a.txt" 1 5000; then
  python3 - "${WORK}/recv_a.txt" "${TEXT1}" > "${WORK}/r1.txt" <<'PY'
import json,sys
d=json.loads(open(sys.argv[1]).readline())
t=sys.argv[2]
print('OK' if d.get('type')=='clipboard-text' and d.get('text')==t else 'BAD type=%s text=%r' % (d.get('type'), d.get('text')))
PY
  r1=$(cat "${WORK}/r1.txt")
  if [ "$r1" = "OK" ]; then step_ok "1) external clipboard change -> clipboard-text byte-equal"; else step_fail "1) external clipboard change ($r1)"; fi
else
  step_fail "1) external clipboard change (no message received)"
fi
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""

# (2) viewer POST /api/clipboard -> host X clipboard set, no echo message for 3s
BEFORE_N=$(count_lines "${WORK}/recv_a.txt")
POST_TEXT='from-viewer-no-echo'
curl -s -o "${WORK}/post2.json" -X POST -H 'Content-Type: application/json' -d "{\"text\":\"${POST_TEXT}\"}" "http://127.0.0.1:${PORT}/api/clipboard" >/dev/null 2>&1
sleep 0.5
HOST_GOT=$("${XSEL}" read 2>/dev/null || true)
sleep 3
AFTER_N=$(count_lines "${WORK}/recv_a.txt")
if [ "$HOST_GOT" = "$POST_TEXT" ] && [ "$AFTER_N" = "$BEFORE_N" ]; then
  step_ok "2) POST /api/clipboard sets host clipboard, no echo to DC (3s)"
else
  step_fail "2) POST no-echo (host_got=${HOST_GOT} before=${BEFORE_N} after=${AFTER_N})"
fi

# (3) disconnect during change -> reconnect gets push
# The host only learns that the viewer is gone when its transport times out
# (about 30 s for an abruptly killed peer).  A change made before that moment
# would be queued into the dead association and lost - the same behaviour the
# official host has - so the change here is made only after the host itself
# reports the old session as not connected.  That is the state the ruling
# means by "a change while no viewer is connected".
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""
settled3="BAD"
for i in $(seq 1 400); do
  curl -s --max-time 2 -o "${WORK}/st3.json" "http://127.0.0.1:${PORT}/api/status" 2>/dev/null || true
  st=$(python3 - "${WORK}/st3.json" <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1]))
except Exception:
    print("unknown"); raise SystemExit
s = d.get("sessions") or []
print("none" if not s else ("connected" if s[0].get("connected") else "gone"))
PY
)
  if [ "${st}" = "gone" ]; then settled3="OK"; break; fi
  sleep 0.1
done
if [ "${settled3}" != "OK" ]; then
  echo "NOTE: the host still shows the old session as connected after 40 s; the transport timeout is slower than this window"
fi
TEXT3='offline-change-pushed'
"${XSEL}" own "${TEXT3}" 10 >/dev/null 2>&1 &
OWN_PID=$!
wait_host_text "${TEXT3}" || true   # the change must be readable by the host itself
PEER_PID=$(connect_peer B "${WORK}/recv_b.txt" "${WORK}/offer_b.sdp" "${WORK}/answer_b.sdp" "${WORK}/peer_b.log" "${WORK}/actions_b.txt")
sleep 1
if wait_lines "${WORK}/recv_b.txt" 1 8000; then
  python3 - "${WORK}/recv_b.txt" "${TEXT3}" > "${WORK}/r3.txt" <<'PY'
import json,sys
d=json.loads(open(sys.argv[1]).readline())
t=sys.argv[2]
print('OK' if d.get('type')=='clipboard-text' and d.get('text')==t else 'BAD type=%s text=%r' % (d.get('type'), d.get('text')))
PY
  r3=$(cat "${WORK}/r3.txt")
  if [ "${r3}" = "OK" ] && [ "${settled3}" = "OK" ]; then
    step_ok "3) offline change pushed after reconnect (new peer B)"
  else
    step_fail "3) reconnect push (${r3}, host-settled=${settled3})"
  fi
else
  step_fail "3) reconnect push (no message received by B, host-settled=${settled3})"
fi
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""
RECV_CUR="${WORK}/recv_b.txt"

# (4) non-text owner -> clipboard-rich
BEFORE_N=$(count_lines "${RECV_CUR}")
"${OWN_NONTEXT}" "${DISPLAY_NUM}" 5 >"${WORK}/own_nontext.log" 2>&1 &
OWN_PID=$!
sleep 0.8
if wait_lines "${RECV_CUR}" $((BEFORE_N + 1)) 5000; then
  line=$(tail -n 1 "${RECV_CUR}")
  got_type=$(python3 -c "import json,sys; d=json.loads(sys.argv[1]); print(d.get('type',''))" "$line")
  if [ "$got_type" = "clipboard-rich" ]; then step_ok "4) non-text owner -> clipboard-rich"; else step_fail "4) non-text owner (type=${got_type} line=${line})"; fi
else
  step_fail "4) non-text owner (no message)"
fi
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""
sleep 0.8

# (5) 100KB text -> fetch:true and GET /api/clipboard byte-equal
BEFORE_N=$(count_lines "${RECV_CUR}")
python3 - <<'PY' > "${WORK}/big100k.txt"
import sys
sys.stdout.write('A' * 100 * 1024)
PY
"${WORK}/own_text" "${DISPLAY_NUM}" "${WORK}/big100k.txt" 10 >"${WORK}/own100.log" 2>&1 &
OWN_PID=$!
sleep 0.8
if wait_lines "${RECV_CUR}" $((BEFORE_N + 1)) 8000; then
  line=$(tail -n 1 "${RECV_CUR}")
  curl -s -o "${WORK}/get5.json" "http://127.0.0.1:${PORT}/api/clipboard" >/dev/null 2>&1
  python3 - "${WORK}/get5.json" "${WORK}/big100k.txt" "$line" > "${WORK}/r5.txt" <<'PY'
import json,sys
get=json.load(open(sys.argv[1]))
want=open(sys.argv[2]).read()
msg=json.loads(sys.argv[3])
ok = (msg.get('type')=='clipboard-text' and msg.get('fetch') is True and get.get('text')==want and len(get.get('text',''))==len(want))
print('OK' if ok else 'BAD type=%s fetch=%s get_len=%d want=%d' % (msg.get('type'), msg.get('fetch'), len(get.get('text','')), len(want)))
PY
  r5=$(cat "${WORK}/r5.txt")
  if [ "$r5" = "OK" ]; then step_ok "5) 100KB text -> fetch:true and GET /api/clipboard byte-equal"; else step_fail "5) 100KB ($r5)"; fi
else
  step_fail "5) 100KB (no message)"
fi
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""
sleep 0.8

# (6) 3KB Chinese -> inline byte-equal
BEFORE_N=$(count_lines "${RECV_CUR}")
python3 - <<'PY' > "${WORK}/cn3k.txt"
import sys
sys.stdout.write(('\u4e2d\u6587\u6d4b\u8bd5') * 400)
PY
"${WORK}/own_text" "${DISPLAY_NUM}" "${WORK}/cn3k.txt" 10 >"${WORK}/owncn.log" 2>&1 &
OWN_PID=$!
sleep 0.8
if wait_lines "${RECV_CUR}" $((BEFORE_N + 1)) 8000; then
  line=$(tail -n 1 "${RECV_CUR}")
  python3 - "${WORK}/cn3k.txt" "$line" > "${WORK}/r6.txt" <<'PY'
import json,sys
want=open(sys.argv[1]).read()
d=json.loads(sys.argv[2])
ok = (d.get('type')=='clipboard-text' and d.get('text')==want and 'fetch' not in d)
print('OK' if ok else 'BAD type=%s fetch=%s len=%d want=%d' % (d.get('type'), d.get('fetch'), len(d.get('text','')), len(want)))
PY
  r6=$(cat "${WORK}/r6.txt")
  if [ "$r6" = "OK" ]; then step_ok "6) 3KB Chinese inline byte-equal"; else step_fail "6) 3KB Chinese ($r6)"; fi
else
  step_fail "6) 3KB Chinese (no message)"
fi
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""
sleep 0.8

# (7) clipboard cleared (owner disappears) -> no message
# baseline: ensure known text seen
BASE_N=$(count_lines "${RECV_CUR}")
TEXT7='before-clear'
"${XSEL}" own "${TEXT7}" 10 >/dev/null 2>&1 &
OWN_PID=$!
sleep 0.8
wait_lines "${RECV_CUR}" $((BASE_N + 1)) 5000 || true
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""
N1=$(count_lines "${RECV_CUR}")
# clear owner
cat > "${WORK}/clear_owner.c" << 'C3'
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <unistd.h>
int main(int argc,char**argv){
  const char *dname=argc>1?argv[1]:":0";
  Display *dpy=XOpenDisplay(dname); if(!dpy) return 2;
  Window win=XCreateSimpleWindow(dpy,DefaultRootWindow(dpy),0,0,1,1,0,0,0);
  Atom cb=XInternAtom(dpy,"CLIPBOARD",False);
  XSetSelectionOwner(dpy,cb,win,CurrentTime); XFlush(dpy);
  usleep(200000);
  XSetSelectionOwner(dpy,cb,None,CurrentTime); XFlush(dpy);
  usleep(200000);
  XCloseDisplay(dpy); return 0;
}
C3
cc -O2 -Wall -Wextra -o "${WORK}/clear_owner" "${WORK}/clear_owner.c" -lX11
"${WORK}/clear_owner" "${DISPLAY_NUM}" >/dev/null 2>&1 || true
sleep 2
N2=$(count_lines "${RECV_CUR}")
EXTRA=$((N2 - N1))
if [ "$EXTRA" = "0" ]; then
  step_ok "7) clipboard cleared -> no message"
elif [ "$EXTRA" = "1" ]; then
  last=$(tail -n 1 "${RECV_CUR}")
  ltype=$(python3 -c "import json,sys; d=json.loads(sys.argv[1]); print(d.get('type',''))" "$last")
  if [ "$ltype" = "clipboard-rich" ]; then
    step_ok "7) clipboard cleared -> no message (brief owner gave rich, clear gave none)"
  else
    step_fail "7) cleared (extra=1 type=$ltype)"
  fi
else
  step_fail "7) cleared (extra messages=$EXTRA)"
fi

kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""

# (8) no clipboard change between sessions -> new viewer gets no message
# POST sets content (marks seen), then reconnect with no change.
PEER_PID=$(connect_peer C "${WORK}/recv_c.txt" "${WORK}/offer_c.sdp" "${WORK}/answer_c.sdp" "${WORK}/peer_c.log" "${WORK}/actions_c.txt")
TEXT8='no-change-between-sessions'
curl -s -o "${WORK}/post8.json" -X POST -H 'Content-Type: application/json' -d "{\"text\":\"${TEXT8}\"}" "http://127.0.0.1:${PORT}/api/clipboard" >/dev/null 2>&1
sleep 0.5
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""
sleep 0.3
# reconnect without changing clipboard
PEER_PID=$(connect_peer C2 "${WORK}/recv_c2.txt" "${WORK}/offer_c2.sdp" "${WORK}/answer_c2.sdp" "${WORK}/peer_c2.log" "${WORK}/actions_c2.txt")
sleep 3
N8=$(count_lines "${WORK}/recv_c2.txt")
if [ "$N8" = "0" ]; then
  step_ok "8) no clipboard change between sessions -> no push on new connect (3s)"
else
  step_fail "8) no-change reconnect got ${N8} messages"
fi
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""

# (9) viewer POST text then reconnect -> new viewer gets no echo
PEER_PID=$(connect_peer D "${WORK}/recv_d.txt" "${WORK}/offer_d.sdp" "${WORK}/answer_d.sdp" "${WORK}/peer_d.log" "${WORK}/actions_d.txt")
POST9='posted-then-reconnect-no-echo'
curl -s -o "${WORK}/post9.json" -X POST -H 'Content-Type: application/json' -d "{\"text\":\"${POST9}\"}" "http://127.0.0.1:${PORT}/api/clipboard" >/dev/null 2>&1
sleep 0.5
HOST_GOT9=$("${XSEL}" read 2>/dev/null || true)
sleep 1
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""
sleep 0.3
PEER_PID=$(connect_peer E "${WORK}/recv_e.txt" "${WORK}/offer_e.sdp" "${WORK}/answer_e.sdp" "${WORK}/peer_e.log" "${WORK}/actions_e.txt")
sleep 3
N9=$(count_lines "${WORK}/recv_e.txt")
if [ "$HOST_GOT9" = "$POST9" ] && [ "$N9" = "0" ]; then
  step_ok "9) POST then reconnect -> no echo push to new viewer (3s)"
else
  step_fail "9) POST then reconnect (host_got=${HOST_GOT9} msgs=${N9})"
fi
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""

# (10) content already pushed to one viewer is not pushed again to the next one
setup10="OK"
PEER_PID=$(connect_peer F "${WORK}/recv_f.txt" "${WORK}/offer_f.sdp" "${WORK}/answer_f.sdp" "${WORK}/peer_f.log" "${WORK}/actions_f.txt")
TEXT10='pushed-once-not-again'
"${XSEL}" own "${TEXT10}" 10 >/dev/null 2>&1 &
OWN_PID=$!
if ! wait_lines "${WORK}/recv_f.txt" 1 8000; then setup10="BAD"; fi
# the owner must outlive G's window: once it exits the clipboard is cleared
# and every viewer would see nothing, with or without the de-duplication
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""
sleep 0.3
PEER_PID=$(connect_peer G "${WORK}/recv_g.txt" "${WORK}/offer_g.sdp" "${WORK}/answer_g.sdp" "${WORK}/peer_g.log" "${WORK}/actions_g.txt")
sleep 3
N10=$(count_lines "${WORK}/recv_g.txt")
if [ "${setup10}" = "OK" ] && [ "${N10}" = "0" ]; then
  step_ok "10) already-pushed content is not pushed again to the next viewer (3s)"
else
  step_fail "10) re-push on reconnect (setup=${setup10} msgs=${N10})"
fi
kill "${PEER_PID}" >/dev/null 2>&1 || true; wait "${PEER_PID}" 2>/dev/null || true; PEER_PID=""
kill "${OWN_PID}" >/dev/null 2>&1 || true; wait "${OWN_PID}" 2>/dev/null || true; OWN_PID=""

echo "CLIPPUSH-E2E: ${pass}/${total}"
if [ "${pass}" -ne "${total}" ]; then exit 1; fi
exit 0
