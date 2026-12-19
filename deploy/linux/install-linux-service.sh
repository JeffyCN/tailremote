#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# Install tailremote-linux.service on a Debian/Ubuntu EasyTier host.
#
# Usage:
#   sudo bash install-linux-service.sh [--dry-run] --cidr CIDR EASYTIER_IP [INSTALL_DIR]
#   sudo bash install-linux-service.sh --uninstall [--remove-user]
#   bash install-linux-service.sh --help
#
#   EASYTIER_IP  this host's EasyTier IP, e.g. 10.144.144.10 (required); it must
#                already be configured on a local interface
#   --cidr CIDR  the EasyTier CIDR to allow, e.g. 10.144.144.0/24 (required);
#                EASYTIER_IP must lie inside it
#   INSTALL_DIR  the built tree (default /opt/tailremote; needs
#                linux/build/trlinux and deploy/linux/session-default.sh)
#
#   --dry-run     run every check, verify the rendered unit and print it to
#                 stdout; no account is created, nothing persistent is
#                 written, nothing is started (only a self-deleted temp
#                 copy of the unit is made for systemd-analyze verify)
#   --uninstall   stop, disable and remove the unit; data under INSTALL_DIR
#                 and /etc/tailremote is left untouched (a hint is printed)
#   --remove-user with --uninstall: also delete the system account
#                 tailremote and its home /var/lib/tailremote (userdel -r);
#                 without it the account is kept
#   --help        show this help and exit
set -euo pipefail

UNIT_NAME="tailremote-linux.service"
UNIT_PATH="/etc/systemd/system/${UNIT_NAME}"
SERVICE_USER="tailremote"
MODE="install"
REMOVE_USER=0
EASYTIER_IP=""
EASYTIER_CIDR=""
INSTALL_DIR=""

print_help() {
  cat <<'EOF'
Install tailremote-linux.service on a Debian/Ubuntu EasyTier host.

Usage:
  sudo bash install-linux-service.sh [--dry-run] --cidr CIDR EASYTIER_IP [INSTALL_DIR]
  sudo bash install-linux-service.sh --uninstall [--remove-user]
  bash install-linux-service.sh --help

  EASYTIER_IP  this host's EasyTier IP, e.g. 10.144.144.10 (required); it must
               already be configured on a local interface
  --cidr CIDR  the EasyTier CIDR to allow, e.g. 10.144.144.0/24 (required);
               EASYTIER_IP must lie inside it
  INSTALL_DIR  the built tree (default /opt/tailremote; needs
               linux/build/trlinux and deploy/linux/session-default.sh)

  --dry-run     run every check, verify the rendered unit and print it to
                stdout; no account is created, nothing persistent is
                written, nothing is started (only a self-deleted temp copy
                of the unit is made for systemd-analyze verify)
  --uninstall   stop, disable and remove the unit; data under INSTALL_DIR
                and /etc/tailremote is left untouched (a hint is printed)
  --remove-user with --uninstall: also delete the system account
                tailremote and its home /var/lib/tailremote (userdel -r);
                without it the account is kept
  --help        show this help and exit
EOF
}

for arg in "$@"; do
  if [ -n "${MODE_CIDR_NEXT:-}" ]; then
    case "${arg}" in
      -*)
        echo "ERROR: --cidr requires a value (got ${arg})" >&2
        exit 2
        ;;
    esac
    EASYTIER_CIDR="${arg}"
    unset MODE_CIDR_NEXT
    continue
  fi
  case "${arg}" in
    --dry-run)     MODE="dry-run" ;;
    --uninstall)   MODE="uninstall" ;;
    --remove-user) REMOVE_USER=1 ;;
    --help|-h)     MODE="help" ;;
    --cidr)        MODE_CIDR_NEXT=1 ;;
    --cidr=*)      EASYTIER_CIDR="${arg#--cidr=}" ;;
    -*)
      echo "ERROR: unknown option: ${arg} (try --help)" >&2
      exit 2
      ;;
    *)
      if [ -n "${MODE_CIDR_NEXT:-}" ]; then
        EASYTIER_CIDR="${arg}"
        unset MODE_CIDR_NEXT
      elif [ -z "${EASYTIER_IP}" ]; then
        EASYTIER_IP="${arg}"
      elif [ -z "${INSTALL_DIR}" ]; then
        INSTALL_DIR="${arg}"
      else
        echo "ERROR: unexpected argument: ${arg} (try --help)" >&2
        exit 2
      fi
      ;;
  esac
done
if [ -n "${MODE_CIDR_NEXT:-}" ]; then
  echo "ERROR: --cidr requires a value (try --help)" >&2
  exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SESSION_SCRIPT="${SCRIPT_DIR}/session-default.sh"
[ -n "${INSTALL_DIR}" ] || INSTALL_DIR="/opt/tailremote"
BIN="${INSTALL_DIR}/linux/build/trlinux"

if [ "${MODE}" = "help" ]; then
  print_help
  exit 0
fi

if [ "${MODE}" = "uninstall" ]; then
  if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root (sudo)." >&2
    exit 1
  fi
  systemctl stop "${UNIT_NAME}" 2>/dev/null || true
  systemctl disable "${UNIT_NAME}" 2>/dev/null || true
  rm -f "${UNIT_PATH}"
  systemctl daemon-reload
  systemctl reset-failed "${UNIT_NAME}" 2>/dev/null || true
  echo "Uninstalled ${UNIT_NAME}."
  echo "Left in place (remove by hand only if you want a full wipe):"
  echo "  ${INSTALL_DIR}                          program tree"
  echo "  /etc/tailremote                         data: CA cert, autostart hook"
  if [ "${REMOVE_USER}" -eq 1 ]; then
    if id "${SERVICE_USER}" >/dev/null 2>&1; then
      userdel -r "${SERVICE_USER}"
      echo "Removed system account ${SERVICE_USER} and its home directory."
    else
      echo "System account ${SERVICE_USER} does not exist; nothing to remove."
    fi
  else
    echo "  user ${SERVICE_USER} + /var/lib/tailremote   service account + state home"
    echo "  (kept; add --remove-user to also delete the account and its home directory)"
  fi
  exit 0
fi

fail() {
  echo "ERROR: $1" >&2
  exit 1
}

# ---------- checks (always, --dry-run included) ----------
[ -n "${EASYTIER_IP}" ] || fail "EASYTIER_IP is required (try --help)"
[ -n "${EASYTIER_CIDR}" ] || fail "--cidr CIDR is required (try --help)"
[ -f "${SESSION_SCRIPT}" ] \
  || fail "session script missing: ${SESSION_SCRIPT}"

if [ ! -x "${BIN}" ]; then
  fail "built host binary not found or not executable: ${BIN} (build first with linux/build.sh)"
fi

if ! ip -4 -o addr show 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | grep -Fxq "${EASYTIER_IP}"; then
  echo "IPv4 addresses currently configured on this host:" >&2
  ip -4 -o addr show 2>/dev/null | awk '{print "  " $2 "  " $4}' >&2
  fail "EasyTier IP ${EASYTIER_IP} is not configured on any local interface"
fi

# EASYTIER_IP must be a valid address inside EASYTIER_CIDR.
python3 - "${EASYTIER_IP}" "${EASYTIER_CIDR}" <<'PYEOF'
import ipaddress
import sys

ip_arg, cidr_arg = sys.argv[1], sys.argv[2]
try:
    addr = ipaddress.ip_address(ip_arg)
    net = ipaddress.ip_network(cidr_arg, strict=False)
except ValueError as exc:
    print(f"ERROR: invalid IP or CIDR: {exc}", file=sys.stderr)
    sys.exit(2)
if addr not in net:
    print(f"ERROR: {ip_arg} is not inside {cidr_arg}", file=sys.stderr)
    sys.exit(2)
PYEOF

# ---------- render the unit ----------
# python str.replace is literal: safe for | and & (unlike sed replacement).
UNIT_TEXT="$(python3 - "${SCRIPT_DIR}/tailremote-linux.service" \
    "${EASYTIER_IP}" "${EASYTIER_CIDR}" "${INSTALL_DIR}" "${SESSION_SCRIPT}" <<'PYEOF'
import sys
path, ip, cidr, install_dir, session = sys.argv[1:6]
text = open(path, encoding="utf-8").read()
text = text.replace("@BIND_IP@", ip)
text = text.replace("@ALLOW_CIDR@", cidr)
text = text.replace("@INSTALL_DIR@", install_dir)
text = text.replace("@SESSION_SCRIPT@", session)
sys.stdout.write(text)
PYEOF
)"
[ -n "${UNIT_TEXT}" ] || fail "rendered unit is empty"

# Every template marker must be gone from the rendered unit.
if grep -q '@[A-Z_]*@' <<<"${UNIT_TEXT}"; then
  fail "rendered unit still contains unreplaced @MARKER@ placeholders"
fi

# The rendered unit must actually carry the values that were passed in.
for expect in \
  "${BIN} start" \
  "--bind ${EASYTIER_IP}" \
  "--allow-cidr ${EASYTIER_CIDR}" \
  "--no-token" \
  "--state /run/tailremote/trlinux.json" \
  "--session ${SESSION_SCRIPT}" \
  "--web-root ${INSTALL_DIR}/web" \
  "User=${SERVICE_USER}"; do
  grep -Fq -- "${expect}" <<<"${UNIT_TEXT}" \
    || fail "rendered unit does not contain: ${expect}"
done
if grep -Fq -- "127.0.0.1/32" <<<"${UNIT_TEXT}"; then
  fail "rendered unit still contains 127.0.0.1/32 in --allow-cidr"
fi

# ---------- verify before enabling ----------
TMP_UNIT=""
cleanup_tmp() {
  [ -n "${TMP_UNIT}" ] && rm -f "${TMP_UNIT}"
  return 0
}
trap cleanup_tmp EXIT

if [ "${MODE}" = "dry-run" ]; then
  TMP_UNIT="$(mktemp /tmp/tailremote-unit-XXXXXX.service)"
  printf '%s\n' "${UNIT_TEXT}" > "${TMP_UNIT}"
  echo "# dry-run: all checks passed; systemd-analyze verify next"
  systemd-analyze verify "${TMP_UNIT}"
  echo "# dry-run: verify OK. Rendered unit (nothing installed, no account created):"
  echo "${UNIT_TEXT}"
  echo "# dry-run: done, nothing was installed or started"
  exit 0
fi

# ---------- install mode ----------
if [ "$(id -u)" -ne 0 ]; then
  echo "Please run as root (sudo)." >&2
  exit 1
fi

# Service account: system account, no login, home /var/lib/tailremote,
# member of group audio (idempotent).
if ! id "${SERVICE_USER}" >/dev/null 2>&1; then
  useradd_args=(--system --home-dir "/var/lib/${SERVICE_USER}" --create-home
                --shell /usr/sbin/nologin)
  if getent group audio >/dev/null 2>&1; then
    useradd_args+=(--groups audio)
  fi
  useradd "${useradd_args[@]}" "${SERVICE_USER}"
  echo "Created system account ${SERVICE_USER} (home /var/lib/${SERVICE_USER})."
elif getent group audio >/dev/null 2>&1 \
     && ! id -nG "${SERVICE_USER}" | tr ' ' '\n' | grep -Fxq audio; then
  usermod -aG audio "${SERVICE_USER}"
  echo "Added existing user ${SERVICE_USER} to group audio."
fi

# Verify the unit before it lands in /etc/systemd/system.
TMP_UNIT="$(mktemp /tmp/tailremote-unit-XXXXXX.service)"
printf '%s\n' "${UNIT_TEXT}" > "${TMP_UNIT}"
systemd-analyze verify "${TMP_UNIT}"

printf '%s\n' "${UNIT_TEXT}" > "${UNIT_PATH}"
chmod 644 "${UNIT_PATH}"
systemctl daemon-reload

# Verify the installed unit before enabling it.
systemd-analyze verify "${UNIT_PATH}"

echo "Final ExecStart:"
awk '/^ExecStart=/{p=1} p && /^[^ \t#]/ && !/^ExecStart=/{p=0} p {print "  " $0}' "${UNIT_PATH}"

systemctl enable --now "${UNIT_NAME}"
systemctl --no-pager --lines=8 status "${UNIT_NAME}" || true
echo "Ready: http://${EASYTIER_IP}:7444/ (EasyTier CIDR ${EASYTIER_CIDR} only)"
